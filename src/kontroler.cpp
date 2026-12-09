/**
 * Proces: kontroler (Wieża Kontroli Lotów - WKR)
 *
 * Odpowiada za:
 *  1. Podłączenie do istniejących zasobów IPC (pamięć dzielona, semafory, kolejki).
 *  2. Asynchroniczną obsługę sygnałów Zarządcy przez sigaction():
 *     - SIGUSR1 (Sygnał 1): czasowe zamknięcie pasa startowego,
 *     - SIGUSR2 (Sygnał 2): ponowne otwarcie pasa startowego,
 *     - SIGTERM / SIGRTMIN (Sygnał 3): zamknięcie lotniska na koniec dnia.
 *  3. Odbieranie żądań startów/lądowań z kolejki z uwzględnieniem priorytetów
 *     (awaryjne -> niskie paliwo -> zwykłe lądowanie -> start).
 *  4. Przydzielanie slotów z zachowaniem min. odstępu 2 min na pasie, rezerwację
 *     stanowisk postojowych w SharedState oraz przekierowania na KTW / RZE / WAW.
 */

#include "ipc_common.hpp"
#include "ipc_helpers.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <iostream>
#include <sstream>
#include <sys/msg.h>
#include <unistd.h>

namespace {

// Flagi ustawiane wyłącznie w handlerze sygnałów (bezpieczne asynchronicznie!)
volatile sig_atomic_t g_zamknij_pas = 0;
volatile sig_atomic_t g_otworz_pas = 0;
volatile sig_atomic_t g_zamknij_lotnisko = 0;

// Handler sygnałów: wykonuje wyłącznie atomowy zapis flagi (bez logowania i bez semaforów,
// aby wykluczyć zakleszczenie w razie przerwania procesu w sekcji krytycznej).
void obsluga_sygnalu(int sig) {
    if (sig == SIGUSR1) {
        g_zamknij_pas = 1;
    } else if (sig == SIGUSR2) {
        g_otworz_pas = 1;
    } else if (sig == SIGTERM) {
        g_zamknij_lotnisko = 1;
    }
#ifdef SIGRTMIN
    else if (sig == SIGRTMIN) {
        g_zamknij_lotnisko = 1;
    }
#endif
}

// Wybór lotniska zapasowego zależnie od pozostałej rezerwy paliwa (w minutach symulacji)
int wybierz_lotnisko_zapasowe(int paliwo_min) {
    if (paliwo_min < 55) {
        return ZAPASOWE_KTW; // Najbliżej Krakowa (Katowice-Pyrzowice)
    }
    if (paliwo_min < 80) {
        return ZAPASOWE_RZE; // Rzeszów-Jasionka
    }
    return ZAPASOWE_WAW;     // Warszawa-Okęcie (gdy zapas paliwa jest duży)
}

// Przetwarza flagi sygnałów w bezpiecznym miejscu (w głównej pętli poza handlerem):
// aktualizuje stan lotniska w pamięci dzielonej pod SEM_SHM i dopisuje wpis do logu.
void przetworz_sygnaly(int semid, SharedState* stan) {
    if (g_zamknij_pas == 1) {
        g_zamknij_pas = 0;
        if (!sem_zajmij(semid, SEM_SHM)) {
            return;
        }
        stan->pas_zamkniety = true;
        sem_zwolnij(semid, SEM_SHM);
        zapisz_log(semid, stan, "KONTROLER",
                   "Otrzymano SIGUSR1: PAS STARTOWY ZAMKNIETY.",
                   KOLOR_OSTRZEZENIE);
    }

    if (g_otworz_pas == 1) {
        g_otworz_pas = 0;
        if (!sem_zajmij(semid, SEM_SHM)) {
            return;
        }
        stan->pas_zamkniety = false;
        sem_zwolnij(semid, SEM_SHM);
        zapisz_log(semid, stan, "KONTROLER",
                   "Otrzymano SIGUSR2: PAS STARTOWY OTWARTY.",
                   KOLOR_SUKCES);
    }

    if (g_zamknij_lotnisko == 1) {
        g_zamknij_lotnisko = 0;
        if (!sem_zajmij(semid, SEM_SHM)) {
            return;
        }
        stan->lotnisko_zamkniete = true;
        sem_zwolnij(semid, SEM_SHM);
        zapisz_log(semid, stan, "KONTROLER",
                   "Otrzymano Sygnal 3: LOTNISKO ZAMKNIETE.",
                   KOLOR_AWARIA);
    }
}

// Odbiera najpilniejsze zgłoszenie z kolejki (działa z priorytetem zarówno na Linuksie/torusie, jak i na macOS).
// Zwraca:
//   1  - odebrano zgłoszenie w `zad`,
//   0  - przerwano przez sygnał (EINTR) -> należy sprawdzić flagi sygnałów,
//  -1  - krytyczny błąd lub kolejka została usunięta (EIDRM / EINVAL).
int odbierz_zadanie_z_priorytetem(int msg_zadania, MsgZadanieWiezy& zad) {
    const size_t rozmiar = sizeof(MsgZadanieWiezy) - sizeof(long);

    // 1. Nieblokujące (IPC_NOWAIT) sprawdzenie od najwyższego do najniższego priorytetu
    const long priorytety[] = {
        PRIO_AWARYJNE, PRIO_NISKIE_PALIWO, PRIO_ZWYKLE_LADOWANIE, PRIO_START
    };
    for (long prio : priorytety) {
        if (msgrcv(msg_zadania, &zad, rozmiar, prio, IPC_NOWAIT) != -1) {
            return 1;
        }
        if (errno == EINTR) {
            return 0;
        }
        if (errno != ENOMSG) {
            if (errno != EIDRM && errno != EINVAL) {
                std::perror("msgrcv (IPC_NOWAIT)");
            }
            return -1;
        }
    }

    // 2. Gdy kolejka jest pusta, usypiamy proces blokująco (0% CPU, brak busy waiting)
    if (msgrcv(msg_zadania, &zad, rozmiar, -PRIO_START, 0) != -1) {
        return 1;
    }
    if (errno == EINTR) {
        return 0; // Obudził nas sygnał od Zarządcy
    }
    if (errno != EIDRM && errno != EINVAL) {
        std::perror("msgrcv (blokujacy)");
    }
    return -1;
}

// Wysyła decyzję wieży do kolejki odpowiedzi (mtype = PID samolotu), wznawiając wysyłkę po EINTR
void wyslij_odpowiedz(int msg_odp, const MsgOdpowiedzWiezy& odp) {
    const size_t rozmiar = sizeof(MsgOdpowiedzWiezy) - sizeof(long);
    while (msgsnd(msg_odp, &odp, rozmiar, 0) == -1) {
        if (errno == EINTR) {
            continue; // Sygnał przerwał wysyłanie — ponawiamy próbę
        }
        std::perror("msgsnd odpowiedz");
        break;
    }
}

// Podejmuje decyzję wieży dla jednego zgłoszenia samolotu i odsyła ją do kolejki odpowiedzi
void obsluz_zadanie(int semid, int msg_odp, SharedState* stan, const MsgZadanieWiezy& zad) {
    MsgOdpowiedzWiezy odp{};
    odp.mtype = zad.pid_samolotu; // Adresowanie zwrotne do konkretnego procesu samolotu
    odp.nr_stanowiska = -1;
    odp.zapasowe = ZAPASOWE_BRAK;

    if (!sem_zajmij(semid, SEM_SHM)) {
        return;
    }

    int teraz_min = oblicz_minute_symulacji(stan);
    stan->aktualna_minuta = teraz_min;

    if (zad.typ_operacji == OP_START) {
        // --- ZGŁOSZENIE STARTU ---
        if (stan->lotnisko_zamkniete) {
            odp.decyzja = DEC_ZAMKNIECIE;
            std::snprintf(odp.opis, sizeof(odp.opis), "Lotnisko zamkniete - start odwolany");
        } else if (stan->pas_zamkniety) {
            odp.decyzja = DEC_WSTRZYMANIE;
            std::snprintf(odp.opis, sizeof(odp.opis), "Pas czasowo zamkniety - oczekiwanie");
        } else {
            int najwczesniej = stan->ostatnia_operacja_min + MIN_ODSTEP_PASA_MIN;
            odp.slot_min = (teraz_min >= najwczesniej) ? teraz_min : najwczesniej;
            stan->ostatnia_operacja_min = odp.slot_min;
            stan->liczba_startow++;
            odp.decyzja = DEC_ZGODA;
            odp.nr_stanowiska = zad.nr_stanowiska;
            std::snprintf(odp.opis, sizeof(odp.opis), "Zgoda na start (slot min %d)", odp.slot_min);
        }
    } else {
        // --- ZGŁOSZENIE LĄDOWANIA (ZWYKŁE LUB AWARYJNE) ---
        bool zamkniete = stan->pas_zamkniety || stan->lotnisko_zamkniete;

        // Szukamy pierwszego wolnego stanowiska postojowego na płycie (0 = wolne)
        int wolne_stanowisko = -1;
        for (int i = 0; i < stan->cfg.liczba_stanowisk; ++i) {
            if (stan->stanowiska[i] == 0) {
                wolne_stanowisko = i;
                break;
            }
        }

        if (zamkniete || wolne_stanowisko == -1) {
            odp.decyzja = DEC_PRZEKIEROWANIE;
            odp.zapasowe = wybierz_lotnisko_zapasowe(zad.paliwo_min);
            stan->liczba_przekierowan++;
            std::snprintf(odp.opis, sizeof(odp.opis),
                          zamkniete ? "Pas/lotnisko zamkniete - przekierowanie"
                                    : "Brak wolnych stanowisk - przekierowanie");
        } else {
            int najwczesniej = stan->ostatnia_operacja_min + MIN_ODSTEP_PASA_MIN;
            odp.slot_min = (teraz_min >= najwczesniej) ? teraz_min : najwczesniej;
            stan->ostatnia_operacja_min = odp.slot_min;
            stan->stanowiska[wolne_stanowisko] = zad.pid_samolotu;
            stan->liczba_ladowan++;
            if (zad.typ_operacji == OP_AWARYJNE) {
                stan->liczba_awaryjnych++;
            }
            odp.decyzja = DEC_ZGODA;
            odp.nr_stanowiska = wolne_stanowisko;
            std::snprintf(odp.opis, sizeof(odp.opis),
                          (zad.typ_operacji == OP_AWARYJNE)
                              ? "AWARIA: Zgoda priorytetowa, stanowisko %d"
                              : "Zgoda na ladowanie, stanowisko %d",
                          wolne_stanowisko + 1);
        }
    }

    sem_zwolnij(semid, SEM_SHM);

    // Logowanie podjętej decyzji (po zwolnieniu SEM_SHM, aby nie trzymać dwóch semaforów naraz)
    std::ostringstream oss;
    oss << "Decyzja dla samolotu PID=" << zad.pid_samolotu << ": " << odp.opis;
    if (odp.decyzja == DEC_PRZEKIEROWANIE) {
        oss << " -> " << nazwa_lotniska_zapasowego(odp.zapasowe);
    }

    KolorLogu kolor = KOLOR_SYGNAL;
    if (zad.typ_operacji == OP_AWARYJNE && odp.decyzja == DEC_ZGODA) kolor = KOLOR_AWARIA;
    else if (odp.decyzja == DEC_PRZEKIEROWANIE) kolor = KOLOR_OSTRZEZENIE;
    else if (odp.decyzja == DEC_ZGODA) kolor = KOLOR_SUKCES;

    zapisz_log(semid, stan, "KONTROLER", oss.str(), kolor);
    wyslij_odpowiedz(msg_odp, odp);
}

} // namespace

int main() {
    // 1. Rejestracja obsługi sygnałów Zarządcy (SIGUSR1, SIGUSR2, SIGTERM i opcjonalnie SIGRTMIN)
    struct sigaction sa{};
    sa.sa_handler = obsluga_sygnalu;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;

    if (sigaction(SIGUSR1, &sa, nullptr) == -1) {
        std::perror("sigaction SIGUSR1");
        return 1;
    }
    if (sigaction(SIGUSR2, &sa, nullptr) == -1) {
        std::perror("sigaction SIGUSR2");
        return 1;
    }
    if (sigaction(SIGTERM, &sa, nullptr) == -1) {
        std::perror("sigaction SIGTERM");
        return 1;
    }
#ifdef SIGRTMIN
    if (sigaction(SIGRTMIN, &sa, nullptr) == -1) {
        std::perror("sigaction SIGRTMIN");
        return 1;
    }
#endif

    SharedState* stan = nullptr;
    try {
        // 2. Podłączenie do istniejących zasobów IPC utworzonych przez proces `lotnisko`
        int shmid = polacz_shm();
        stan = dolacz_shm(shmid);
        int semid = polacz_sem();
        int msg_zadania = polacz_msg(PROJ_MSG_ZADANIA);
        int msg_odp = polacz_msg(PROJ_MSG_ODP);

        zapisz_log(semid, stan, "KONTROLER",
                   "Wieza Kontroli Lotow (WKR) uruchomiona.",
                   KOLOR_SYGNAL);

        // 3. Główna pętla obsługi zgłoszeń i sygnałów Zarządcy
        while (true) {
            przetworz_sygnaly(semid, stan);

            // Sprawdzenie warunku zakończenia pracy pod ochroną semafora SEM_SHM
            bool zakoncz = false;
            if (!sem_zajmij(semid, SEM_SHM)) {
                break;
            }
            if (!stan->symulacja_aktywna ||
                (stan->lotnisko_zamkniete && stan->aktywne_samoloty <= 0)) {
                zakoncz = true;
            }
            sem_zwolnij(semid, SEM_SHM);

            if (zakoncz) {
                break;
            }

            // Oczekiwanie na kolejne zgłoszenie (blokujące z 0% CPU, przerywane przez sygnały)
            MsgZadanieWiezy zad{};
            int wynik = odbierz_zadanie_z_priorytetem(msg_zadania, zad);
            if (wynik == 1) {
                obsluz_zadanie(semid, msg_odp, stan, zad);
            } else if (wynik == 0) {
                continue; // Odebrano sygnał (EINTR) — wracamy na górę pętli do przetworz_sygnaly()
            } else {
                break;    // Kolejka usunięta lub błąd krytyczny
            }
        }

        zapisz_log(semid, stan, "KONTROLER",
                   "Wieza Kontroli Lotow konczy zmiane.",
                   KOLOR_SYGNAL);
    } catch (const BladSystemowy& e) {
        std::cerr << "[KONTROLER BLAD] " << e.what() << "\n";
        odlacz_shm(stan);
        return 1;
    }

    odlacz_shm(stan);
    return 0;
}
