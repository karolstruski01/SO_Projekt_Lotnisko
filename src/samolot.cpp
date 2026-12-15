/**
 * Proces: samolot
 *
 * Uruchamiany przez proces `przyloty` za pomocą fork() + execl() z argumentami:
 *   ./samolot <typ> <strefa> <awaryjny> <paliwo_min> <pasazerowie> <max_rotacji>
 *
 * Realizuje pełny cykl operacyjny samolotu:
 *  1. Zgłoszenie podejścia do lądowania do `kontrolera` (kolejka żądań z priorytetem).
 *  2. Odbiór decyzji z kolejki odpowiedzi (adresowanie zwrotne mtype = getpid()):
 *     - DEC_PRZEKIEROWANIE -> lot na lotnisko zapasowe (KTW / RZE / WAW) i zakończenie,
 *     - DEC_ZGODA -> zajęcie pasa (SEM_PAS), lądowanie i kołowanie na stanowisko.
 *  3. Jeśli lądowanie było awaryjne -> rozładunek, odholowanie i koniec lotów w tym dniu.
 *  4. Obsługa naziemna (turnaround: deboarding -> serwis/tankowanie -> boarding/pushback).
 *  5. Zgłoszenie startu do `kontrolera`:
 *     - DEC_ZAMKNIECIE -> odlot odwołany (Sygnał 3),
 *     - DEC_WSTRZYMANIE -> oczekiwanie na ponowne otwarcie pasa (Sygnał 1 -> Sygnał 2),
 *     - DEC_ZGODA -> zajęcie pasa (SEM_PAS), start i zwolnienie stanowiska w SharedState.
 *  6. Dla lotów strefy Schengen: wykonanie 4–6 rotacji w ciągu doby (dla dalekodystansowych: 1).
 */

#include "ipc_common.hpp"
#include "ipc_helpers.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
#include <sstream>
#include <sys/msg.h>
#include <unistd.h>

namespace {

// Pomocnicza konwersja argumentu argv[] na liczbę całkowitą
bool parsuj_arg_int(const char* tekst, int& wynik) {
    if (tekst == nullptr || tekst[0] == '\0') {
        return false;
    }
    errno = 0;
    char* koniec = nullptr;
    long v = std::strtol(tekst, &koniec, 10);
    if (errno != 0 || koniec == tekst || *koniec != '\0') {
        return false;
    }
    wynik = static_cast<int>(v);
    return true;
}

// Wysyła zgłoszenie do kolejki wieży (wznawiając w razie EINTR)
bool wyslij_zadanie(int msg_zadania, const MsgZadanieWiezy& zad) {
    const size_t rozmiar = sizeof(MsgZadanieWiezy) - sizeof(long);
    while (msgsnd(msg_zadania, &zad, rozmiar, 0) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno != EIDRM && errno != EINVAL) {
            std::perror("samolot msgsnd");
        }
        return false;
    }
    return true;
}

// Odbiera odpowiedź z kolejki odpowiedzi zaadresowaną wyłącznie do tego procesu (mtype = getpid())
bool odbierz_odpowiedz(int msg_odp, MsgOdpowiedzWiezy& odp) {
    const size_t rozmiar = sizeof(MsgOdpowiedzWiezy) - sizeof(long);
    const long moj_typ = static_cast<long>(getpid());
    while (msgrcv(msg_odp, &odp, rozmiar, moj_typ, 0) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno != EIDRM && errno != EINVAL) {
            std::perror("samolot msgrcv");
        }
        return false;
    }
    return true;
}

// Zwalnia zajmowane stanowisko postojowe w SharedState pod ochroną SEM_SHM
void zwolnij_stanowisko(int semid, SharedState* stan, int& nr_stanowiska) {
    if (nr_stanowiska < 0 || nr_stanowiska >= MAX_STANOWISK) {
        return;
    }
    if (sem_zajmij(semid, SEM_SHM)) {
        if (stan->stanowiska[nr_stanowiska] == getpid()) {
            stan->stanowiska[nr_stanowiska] = 0;
        }
        sem_zwolnij(semid, SEM_SHM);
    }
    nr_stanowiska = -1;
}

// Obiekt RAII gwarantujący, że przy KAŻDYM wyjściu z procesu samolot:
//  1. zwolni ewentualne zajmowane stanowisko postojowe,
//  2. zmniejszy licznik `stan->aktywne_samoloty` w SharedState,
//  3. zwolni miejsce w semaforze `SEM_LIMIT_PROC` (żeby `przyloty` mogło tworzyć kolejne procesy),
//  4. odłączy pamięć dzieloną (shmdt).
struct StraznikSamolotu {
    int semid = -1;
    SharedState* stan = nullptr;
    int* nr_stanowiska = nullptr;
    bool aktywny = false;

    ~StraznikSamolotu() {
        if (stan != nullptr && semid != -1) {
            if (nr_stanowiska != nullptr && *nr_stanowiska >= 0) {
                zwolnij_stanowisko(semid, stan, *nr_stanowiska);
            }
            if (aktywny) {
                if (sem_zajmij(semid, SEM_SHM)) {
                    if (stan->aktywne_samoloty > 0) {
                        stan->aktywne_samoloty--;
                    }
                    sem_zwolnij(semid, SEM_SHM);
                }
                sem_zwolnij(semid, SEM_LIMIT_PROC);
            }
        }
        odlacz_shm(stan);
    }
};

// Zleca 3-fazową obsługę naziemną (turnaround) procesowi `obsluga_naziemna` przez kolejkę
// PROJ_MSG_OBSLUGA (mtype = MTYPE_ZLECENIE) i czeka na potwierdzenie zwrotne (mtype = getpid()).
bool wykonaj_turnaround(int semid,
                        int msg_obsluga,
                        SharedState* stan,
                        int typ_samolotu,
                        int nr_stanowiska,
                        int liczba_pasazerow) {
    MsgObsluga zlec{};
    zlec.mtype = MTYPE_ZLECENIE;
    zlec.pid_samolotu = getpid();
    zlec.typ_samolotu = typ_samolotu;
    zlec.nr_stanowiska = nr_stanowiska;
    zlec.liczba_pasazerow = liczba_pasazerow;
    zlec.czas_turnaround_min = 0;

    {
        std::ostringstream oss;
        oss << "Stanowisko " << (nr_stanowiska + 1)
            << ": zlecam obsluge naziemna (" << nazwa_typu_samolotu(typ_samolotu)
            << ", pasazerowie=" << liczba_pasazerow << ").";
        zapisz_log(semid, stan, "SAMOLOT", oss.str(), KOLOR_INFO);
    }

    const size_t rozmiar = sizeof(MsgObsluga) - sizeof(long);
    while (msgsnd(msg_obsluga, &zlec, rozmiar, 0) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno != EIDRM && errno != EINVAL) {
            std::perror("samolot msgsnd obsluga");
        }
        return false;
    }

    // Odbieramy potwierdzenie zaadresowane wyłącznie do tego samolotu (mtype = getpid() > 1)
    MsgObsluga odp{};
    const long moj_typ = static_cast<long>(getpid());
    while (msgrcv(msg_obsluga, &odp, rozmiar, moj_typ, 0) == -1) {
        if (errno == EINTR) {
            continue;
        }
        if (errno != EIDRM && errno != EINVAL) {
            std::perror("samolot msgrcv obsluga");
        }
        return false;
    }

    zapisz_log(semid, stan, "SAMOLOT",
               "Stanowisko " + std::to_string(nr_stanowiska + 1) +
                   ": odebrano potwierdzenie obslugi (" +
                   std::to_string(odp.czas_turnaround_min) +
                   " min), gotowy do pushbacku i startu.",
               KOLOR_INFO);
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 7) {
        std::cerr << "Uzycie: " << argv[0]
                  << " <typ> <strefa> <awaryjny> <paliwo_min> <pasazerowie> <max_rotacji>\n";
        return 1;
    }

    int typ_samolotu = WASKOKADLUBOWY;
    int strefa = SCHENGEN;
    int awaryjny = 0;
    int paliwo_min = 60;
    int liczba_pasazerow = 180;
    int max_rotacji = 1;

    if (!parsuj_arg_int(argv[1], typ_samolotu) ||
        !parsuj_arg_int(argv[2], strefa) ||
        !parsuj_arg_int(argv[3], awaryjny) ||
        !parsuj_arg_int(argv[4], paliwo_min) ||
        !parsuj_arg_int(argv[5], liczba_pasazerow) ||
        !parsuj_arg_int(argv[6], max_rotacji)) {
        std::cerr << "[SAMOLOT BLAD] Niepoprawne argumenty startowe.\n";
        return 1;
    }

    // Lokalny generator losowy (ziarno zależne od PID-u, żeby każdy samolot miał inne czasy)
    std::mt19937 rng(static_cast<unsigned int>(getpid()) ^
                     static_cast<unsigned int>(aktualny_czas_ms()));

    int nr_stanowiska = -1;
    StraznikSamolotu straznik;
    straznik.nr_stanowiska = &nr_stanowiska;

    try {
        // 1. Podłączenie do zasobów IPC utworzonych przez proces `lotnisko`
        int shmid = polacz_shm();
        SharedState* stan = dolacz_shm(shmid);
        int semid = polacz_sem();
        int msg_zadania = polacz_msg(PROJ_MSG_ZADANIA);
        int msg_odp = polacz_msg(PROJ_MSG_ODP);
        int msg_obsluga = polacz_msg(PROJ_MSG_OBSLUGA);

        straznik.semid = semid;
        straznik.stan = stan;
        straznik.aktywny = true; // Proces `przyloty` zajął SEM_LIMIT_PROC i zwiększył aktywne_samoloty

        int skala = stan->cfg.skala_czasu_ms;

        // 2. Pętla rotacji dobowych (Schengen: 4–6 rotacji, dalekodystansowe: 1 rotacja)
        for (int rotacja = 1; rotacja <= max_rotacji; ++rotacja) {
            // --- FAZA 1: Zgłoszenie podejścia do lądowania ---
            MsgZadanieWiezy zad_lad{};
            zad_lad.pid_samolotu = getpid();
            zad_lad.typ_samolotu = typ_samolotu;
            zad_lad.strefa = strefa;
            zad_lad.paliwo_min = paliwo_min;
            zad_lad.nr_stanowiska = -1;
            zad_lad.nr_lotu = rotacja;

            if (awaryjny == 1) {
                zad_lad.mtype = PRIO_AWARYJNE;
                zad_lad.typ_operacji = OP_AWARYJNE;
            } else if (paliwo_min < 45) {
                zad_lad.mtype = PRIO_NISKIE_PALIWO;
                zad_lad.typ_operacji = OP_LADOWANIE;
            } else {
                zad_lad.mtype = PRIO_ZWYKLE_LADOWANIE;
                zad_lad.typ_operacji = OP_LADOWANIE;
            }

            {
                std::ostringstream oss;
                oss << "Zglaszam podejscie (lot " << rotacja << "/" << max_rotacji << ", "
                    << nazwa_typu_samolotu(typ_samolotu) << ", " << nazwa_strefy(strefa)
                    << ", paliwo=" << paliwo_min << " min"
                    << (awaryjny ? ", AWARIA!" : "") << ").";
                zapisz_log(semid, stan, "SAMOLOT", oss.str(),
                           awaryjny ? KOLOR_AWARIA : KOLOR_INFO);
            }

            if (!wyslij_zadanie(msg_zadania, zad_lad)) {
                break;
            }

            MsgOdpowiedzWiezy odp_lad{};
            if (!odbierz_odpowiedz(msg_odp, odp_lad)) {
                break;
            }

            // Jeśli wieża przekierowała samolot (zamknięty pas/lotnisko lub brak stanowisk) -> koniec
            if (odp_lad.decyzja != DEC_ZGODA) {
                std::ostringstream oss;
                oss << "Przekierowanie na lotnisko zapasowe: "
                    << nazwa_lotniska_zapasowego(odp_lad.zapasowe)
                    << " (" << odp_lad.opis << ").";
                zapisz_log(semid, stan, "SAMOLOT", oss.str(), KOLOR_OSTRZEZENIE);
                break;
            }

            nr_stanowiska = odp_lad.nr_stanowiska;

            // --- FAZA 2: Lądowanie na pasie (wyłączność przez SEM_PAS + odstęp 2 min) ---
            int teraz_min = oblicz_minute_symulacji(stan);
            if (odp_lad.slot_min > teraz_min) {
                spij_minuty_sym(odp_lad.slot_min - teraz_min, skala);
            }

            if (!sem_zajmij(semid, SEM_PAS)) {
                break;
            }
            zapisz_log(semid, stan, "SAMOLOT",
                       "Wyladowalem na pasie -> koluje na stanowisko " +
                           std::to_string(nr_stanowiska + 1) + ".",
                       awaryjny ? KOLOR_AWARIA : KOLOR_SUKCES);
            spij_minuty_sym(MIN_ODSTEP_PASA_MIN, skala); // Zajęcie pasa i bezpieczny odstęp
            sem_zwolnij(semid, SEM_PAS);

            // Samoloty po lądowaniu awaryjnym NIE odlatują w tym samym dniu (zasada z opisu)
            if (awaryjny == 1) {
                spij_minuty_sym(10, skala); // Rozładunek awaryjny i odholowanie do strefy technicznej
                zwolnij_stanowisko(semid, stan, nr_stanowiska);
                zapisz_log(semid, stan, "SAMOLOT",
                           "Po ladowaniu awaryjnym odholowany do hangaru - nie odlatuje dzis.",
                           KOLOR_AWARIA);
                break;
            }

            // --- FAZA 3: Obsługa naziemna (zlecenie do procesu `obsluga_naziemna`) ---
            if (!wykonaj_turnaround(semid, msg_obsluga, stan, typ_samolotu, nr_stanowiska,
                                    liczba_pasazerow)) {
                break;
            }

            // --- FAZA 4: Zgłoszenie startu i odlot ---
            bool wystartowal = false;
            while (true) {
                MsgZadanieWiezy zad_start{};
                zad_start.mtype = PRIO_START;
                zad_start.pid_samolotu = getpid();
                zad_start.typ_operacji = OP_START;
                zad_start.typ_samolotu = typ_samolotu;
                zad_start.strefa = strefa;
                zad_start.paliwo_min = 90;
                zad_start.nr_stanowiska = nr_stanowiska;
                zad_start.nr_lotu = rotacja;

                if (!wyslij_zadanie(msg_zadania, zad_start)) {
                    break;
                }

                MsgOdpowiedzWiezy odp_start{};
                if (!odbierz_odpowiedz(msg_odp, odp_start)) {
                    break;
                }

                if (odp_start.decyzja == DEC_ZAMKNIECIE) {
                    // Sygnał 3: samoloty na ziemi kończą obsługę, ale już nie startują
                    zapisz_log(semid, stan, "SAMOLOT",
                               "Odlot odwolany z powodu zamkniecia lotniska (Sygnal 3).",
                               KOLOR_OSTRZEZENIE);
                    zwolnij_stanowisko(semid, stan, nr_stanowiska);
                    break;
                }

                if (odp_start.decyzja == DEC_WSTRZYMANIE) {
                    // Sygnał 1: pas czasowo zamknięty — czekamy bez busy waiting na otwarcie (SIGUSR2)
                    spij_minuty_sym(5, skala);
                    continue;
                }

                if (odp_start.decyzja == DEC_ZGODA) {
                    int teraz = oblicz_minute_symulacji(stan);
                    if (odp_start.slot_min > teraz) {
                        spij_minuty_sym(odp_start.slot_min - teraz, skala);
                    }

                    if (!sem_zajmij(semid, SEM_PAS)) {
                        break;
                    }
                    // Zwalniamy stanowisko w momencie wyjazdu na pas startowy
                    zwolnij_stanowisko(semid, stan, nr_stanowiska);
                    zapisz_log(semid, stan, "SAMOLOT",
                               "Startuje z pasa (lot " + std::to_string(rotacja) + "/" +
                                   std::to_string(max_rotacji) + ").",
                               KOLOR_SUKCES);
                    spij_minuty_sym(MIN_ODSTEP_PASA_MIN, skala);
                    sem_zwolnij(semid, SEM_PAS);

                    wystartowal = true;
                    break;
                }
            }

            if (!wystartowal) {
                break;
            }

            // --- FAZA 5: Jeśli to lot Schengen i zostały kolejne rotacje, symulujemy trasę i powrót ---
            if (strefa == SCHENGEN && rotacja < max_rotacji) {
                bool koniec_dnia = false;
                if (sem_zajmij(semid, SEM_SHM)) {
                    int teraz = oblicz_minute_symulacji(stan);
                    koniec_dnia = stan->lotnisko_zamkniete || !stan->symulacja_aktywna ||
                                  (teraz + 90 >= stan->cfg.czas_symulacji_min);
                    sem_zwolnij(semid, SEM_SHM);
                }
                if (koniec_dnia) {
                    break;
                }

                int czas_przelotu_min = std::uniform_int_distribution<int>(60, 110)(rng);
                spij_minuty_sym(czas_przelotu_min, skala);

                // Uzupełnione paliwo na kolejne podejście do Krakowa
                paliwo_min = std::uniform_int_distribution<int>(45, 100)(rng);
            }
        }
    } catch (const BladSystemowy& e) {
        std::cerr << "[SAMOLOT BLAD] " << e.what() << "\n";
        return 1;
    }

    return 0;
}
