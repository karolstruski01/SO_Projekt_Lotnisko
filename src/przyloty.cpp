/**
 * Proces: przyloty (generator ruchu lotniczego - procedura PRZYLOTY)
 *
 * Odpowiada za:
 *  1. Podłączenie do istniejących zasobów IPC (pamięć dzielona i semafory).
 *  2. Obsługę sygnału zamknięcia lotniska (SIGTERM / SIGRTMIN) przez sigaction().
 *  3. Losowanie parametrów kolejnych samolotów zgodnie z profilem Balic
 *     (80% Schengen 4-6 rotacji / 20% dalekodystansowe 1 rotacja, odchylenia
 *     rozkładowe oraz sporadyczne lądowania awaryjne).
 *  4. Nieblokujące zbieranie zakończonych procesów potomnych (waitpid + WNOHANG),
 *     aby nie powstawały procesy zombie.
 */

#include "ipc_common.hpp"
#include "ipc_helpers.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <random>
#include <sys/wait.h>
#include <unistd.h>

namespace {

volatile sig_atomic_t g_koniec_generowania = 0;

// Handler sygnału zamknięcia lotniska (Sygnał 3) — ustawia wyłącznie flagę
void obsluga_sygnalu(int sig) {
    if (sig == SIGTERM) {
        g_koniec_generowania = 1;
    }
#ifdef SIGRTMIN
    else if (sig == SIGRTMIN) {
        g_koniec_generowania = 1;
    }
#endif
}

// Parametry pojedynczego generowanego samolotu przekazywane później do ./samolot przez execl()
struct ParametryLotu {
    int typ_samolotu;
    int strefa;
    int awaryjny;
    int paliwo_min;
    int liczba_pasazerow;
    int max_rotacji;
    int odchylenie_min; // <0 przed czasem, >0 opóźnienie
};

// Losuje realistyczne parametry lotu zgodne z założeniami z opisu Tematu 16 (Balice)
ParametryLotu wylosuj_parametry_lotu(std::mt19937& rng) {
    ParametryLotu p{};

    // 80% lotów dotyczy strefy Schengen (wąskokadłubowe, 4-6 rotacji), 20% dalekodystansowe (1 rotacja)
    int los_strefy = std::uniform_int_distribution<int>(1, 100)(rng);
    if (los_strefy <= 80) {
        p.strefa = SCHENGEN;
        p.typ_samolotu = WASKOKADLUBOWY;
        p.liczba_pasazerow = std::uniform_int_distribution<int>(150, 200)(rng);
        p.max_rotacji = std::uniform_int_distribution<int>(4, 6)(rng);
    } else {
        p.strefa = DALEKODYSTANSOWY;
        p.typ_samolotu = SZEROKOKADLUBOWY;
        p.liczba_pasazerow = std::uniform_int_distribution<int>(300, 360)(rng);
        p.max_rotacji = 1;
    }

    // Sporadyczne lądowanie awaryjne (~5% lotów)
    int los_awarii = std::uniform_int_distribution<int>(1, 100)(rng);
    p.awaryjny = (los_awarii <= 5) ? 1 : 0;

    // Zapas paliwa na podejściu (poniżej 45 min samolot dostanie w kolejce PRIO_NISKIE_PALIWO)
    p.paliwo_min = std::uniform_int_distribution<int>(35, 110)(rng);

    // Kategoria punktualności z opisu: 70% on-time (-15..+15), 20% typowe (15..45), 10% duże (>45)
    int los_opozn = std::uniform_int_distribution<int>(1, 100)(rng);
    if (los_opozn <= 70) {
        p.odchylenie_min = std::uniform_int_distribution<int>(-15, 15)(rng);
    } else if (los_opozn <= 90) {
        p.odchylenie_min = std::uniform_int_distribution<int>(16, 45)(rng);
    } else {
        p.odchylenie_min = std::uniform_int_distribution<int>(46, 75)(rng);
    }

    return p;
}

// Nieblokująco zbiera wszystkie już zakończone procesy potomne (samoloty),
// zapobiegając gromadzeniu się procesów zombie w trakcie trwania symulacji.
int zbierz_zakonczone_dzieci() {
    int zebrane = 0;
    int status = 0;
    while (true) {
        pid_t zakonczony = waitpid(-1, &status, WNOHANG);
        if (zakonczony > 0) {
            zebrane++;
            continue;
        }
        if (zakonczony == 0) {
            break; // Brak kolejnych zakończonych dzieci w tej chwili — nie blokujemy
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == ECHILD) {
            break; // Ten proces nie ma obecnie żadnych dzieci
        }
        std::perror("przyloty waitpid WNOHANG");
        break;
    }
    return zebrane;
}

} // namespace

int main() {
    // 1. Rejestracja obsługi sygnału zamknięcia lotniska (Sygnał 3)
    struct sigaction sa{};
    sa.sa_handler = obsluga_sygnalu;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGTERM, &sa, nullptr) == -1) {
        std::perror("przyloty sigaction SIGTERM");
        return 1;
    }
#ifdef SIGRTMIN
    if (sigaction(SIGRTMIN, &sa, nullptr) == -1) {
        std::perror("przyloty sigaction SIGRTMIN");
        return 1;
    }
#endif

    SharedState* stan = nullptr;
    try {
        // 2. Podłączenie do pamięci dzielonej i semaforów utworzonych przez `lotnisko`
        int shmid = polacz_shm();
        stan = dolacz_shm(shmid);
        int semid = polacz_sem();

        zapisz_log(semid, stan, "PRZYLOTY",
                   "Generator przylotow uruchomiony.",
                   KOLOR_INFO);

        // (W kolejnej partii: główna pętla generowania i odpalania ./samolot przez fork+execl)
        std::mt19937 rng(static_cast<unsigned int>(getpid()) ^
                         static_cast<unsigned int>(aktualny_czas_ms()));
        ParametryLotu przyklad = wylosuj_parametry_lotu(rng);
        (void)przyklad;
        zbierz_zakonczone_dzieci();

        zapisz_log(semid, stan, "PRZYLOTY",
                   "Generator przylotow zakonczyl prace.",
                   KOLOR_INFO);
    } catch (const BladSystemowy& e) {
        std::cerr << "[PRZYLOTY BLAD] " << e.what() << "\n";
        odlacz_shm(stan);
        return 1;
    }

    odlacz_shm(stan);
    return 0;
}
