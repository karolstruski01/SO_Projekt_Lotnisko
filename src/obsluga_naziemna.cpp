/**
 * Proces: obsluga_naziemna (ekipa obsługi naziemnej - turnaround)
 *
 * Uruchamiany w puli kilku niezależnych procesów przez `lotnisko` (fork + execl):
 *   ./obsluga_naziemna [nr_ekipy]
 *
 * Odpowiada za:
 *  1. Podłączenie do istniejących zasobów IPC (SharedState, semafory, kolejka msg_obsluga).
 *  2. Obsługę Sygnału 3 (SIGTERM / SIGRTMIN) przez sigaction() — nie przerywa pracy
 *     przy SIGUSR1 (czasowe zamknięcie pasa nie wstrzymuje obsługi na płycie - Test 3).
 *  3. Odbieranie zleceń od samolotów (mtype = MTYPE_ZLECENIE = 1), realizację 3 faz
 *     turnaround (deboarding -> serwis/tankowanie -> boarding/pushback) oraz odesłanie
 *     potwierdzenia gotowości z mtype = pid_samolotu.
 */

#include "ipc_common.hpp"
#include "ipc_helpers.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <random>
#include <sstream>
#include <sys/msg.h>
#include <unistd.h>

namespace {

volatile sig_atomic_t g_koniec_pracy = 0;

// Handler Sygnału 3: ustawia wyłącznie flagę zakończenia zmiany
void obsluga_sygnalu(int sig) {
    if (sig == SIGTERM) {
        g_koniec_pracy = 1;
    }
#ifdef SIGRTMIN
    else if (sig == SIGRTMIN) {
        g_koniec_pracy = 1;
    }
#endif
}

// Wysyła potwierdzenie zakończenia obsługi naziemnej do konkretnego samolotu (mtype = pid_samolotu)
void wyslij_potwierdzenie(int msg_obsluga, const MsgObsluga& odp) {
    const size_t rozmiar = sizeof(MsgObsluga) - sizeof(long);
    while (msgsnd(msg_obsluga, &odp, rozmiar, 0) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno != EIDRM && errno != EINVAL) {
            std::perror("obsluga msgsnd potwierdzenie");
        }
        break;
    }
}

// Realizuje pełny 3-fazowy turnaround dla jednego samolotu na podstawie jego typu
void wykonaj_zlecenie(int semid,
                      int msg_obsluga,
                      SharedState* stan,
                      const std::string& etykieta,
                      const MsgObsluga& zlec,
                      std::mt19937& rng) {
    int skala = stan->cfg.skala_czasu_ms;

    // Czasy zgodne z opisem zadania: wąskokadłubowe 25-60 min, szerokokadłubowe 90-180 min
    int deboarding_min = 0;
    int serwis_min = 0;
    int boarding_min = 0;

    if (zlec.typ_samolotu == WASKOKADLUBOWY) {
        deboarding_min = 10;
        serwis_min = std::uniform_int_distribution<int>(10, 25)(rng);
        boarding_min = std::uniform_int_distribution<int>(10, 15)(rng);
    } else {
        deboarding_min = std::uniform_int_distribution<int>(20, 30)(rng);
        serwis_min = std::uniform_int_distribution<int>(45, 90)(rng);
        boarding_min = std::uniform_int_distribution<int>(25, 45)(rng);
    }

    int lacznie_min = deboarding_min + serwis_min + boarding_min;

    {
        std::ostringstream oss;
        oss << "Stanowisko " << (zlec.nr_stanowiska + 1)
            << " (samolot PID=" << zlec.pid_samolotu << ", "
            << nazwa_typu_samolotu(zlec.typ_samolotu)
            << "): start turnaround (deboarding=" << deboarding_min
            << "m, serwis/tankowanie=" << serwis_min
            << "m, boarding/pushback=" << boarding_min << "m).";
        zapisz_log(semid, stan, etykieta, oss.str(), KOLOR_INFO);
    }

    // Faza 1: Podłączenie zasilania, podstawienie schodów/rękawa, deboarding i rozładunek bagaży
    spij_minuty_sym(deboarding_min, skala);

    // Faza 2: Sprzątanie, katering, serwis sanitarny, tankowanie paliwa i przegląd walkaround
    spij_minuty_sym(serwis_min, skala);

    // Faza 3: Boarding pasażerów, zamknięcie drzwi, pushback i uruchomienie silników
    spij_minuty_sym(boarding_min, skala);

    zapisz_log(semid, stan, etykieta,
               "Stanowisko " + std::to_string(zlec.nr_stanowiska + 1) +
                   " (samolot PID=" + std::to_string(zlec.pid_samolotu) +
                   "): turnaround zakonczony (" + std::to_string(lacznie_min) +
                   " min), samolot gotowy do startu.",
               KOLOR_INFO);

    // Odesłanie potwierdzenia do konkretnego procesu `samolot` (mtype = pid_samolotu > 1)
    MsgObsluga odp = zlec;
    odp.mtype = static_cast<long>(zlec.pid_samolotu);
    odp.czas_turnaround_min = lacznie_min;
    wyslij_potwierdzenie(msg_obsluga, odp);
}

} // namespace

int main(int argc, char* argv[]) {
    std::string nr_ekipy = (argc >= 2) ? argv[1] : "1";
    std::string etykieta = "OBSLUGA-" + nr_ekipy;

    // 1. Rejestracja obsługi Sygnału 3 (SIGTERM / SIGRTMIN) przez sigaction()
    struct sigaction sa{};
    sa.sa_handler = obsluga_sygnalu;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGTERM, &sa, nullptr) == -1) {
        std::perror("obsluga sigaction SIGTERM");
        return 1;
    }
#ifdef SIGRTMIN
    if (sigaction(SIGRTMIN, &sa, nullptr) == -1) {
        std::perror("obsluga sigaction SIGRTMIN");
        return 1;
    }
#endif

    SharedState* stan = nullptr;
    try {
        // 2. Podłączenie do istniejących zasobów IPC utworzonych przez `lotnisko`
        int shmid = polacz_shm();
        stan = dolacz_shm(shmid);
        int semid = polacz_sem();
        int msg_obsluga = polacz_msg(PROJ_MSG_OBSLUGA);

        std::mt19937 rng(static_cast<unsigned int>(getpid()) ^
                         static_cast<unsigned int>(aktualny_czas_ms()));

        zapisz_log(semid, stan, etykieta, "Ekipa obslugi naziemnej gotowa.", KOLOR_INFO);

        // 3. Główna pętla: odbieramy wyłącznie zlecenia (mtype = MTYPE_ZLECENIE = 1)
        const size_t rozmiar = sizeof(MsgObsluga) - sizeof(long);
        while (true) {
            bool zakoncz = false;
            if (!sem_zajmij(semid, SEM_SHM)) {
                break;
            }
            if (!stan->symulacja_aktywna ||
                ((g_koniec_pracy || stan->lotnisko_zamkniete) && stan->aktywne_samoloty <= 0)) {
                zakoncz = true;
            }
            sem_zwolnij(semid, SEM_SHM);

            if (zakoncz) {
                break;
            }

            MsgObsluga zlec{};
            if (msgrcv(msg_obsluga, &zlec, rozmiar, MTYPE_ZLECENIE, 0) != -1) {
                wykonaj_zlecenie(semid, msg_obsluga, stan, etykieta, zlec, rng);
                continue;
            }
            if (errno == EINTR) {
                continue; // Przerwane sygnałem — wracamy sprawdzić warunek wyjścia
            }
            if (errno != EIDRM && errno != EINVAL) {
                std::perror("obsluga msgrcv");
            }
            break;
        }

        zapisz_log(semid, stan, etykieta, "Ekipa obslugi naziemnej konczy zmiane.", KOLOR_INFO);
    } catch (const BladSystemowy& e) {
        std::cerr << "[" << etykieta << " BLAD] " << e.what() << "\n";
        odlacz_shm(stan);
        return 1;
    }

    odlacz_shm(stan);
    return 0;
}
