#include "ipc_helpers.hpp"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <sstream>
#include <sys/msg.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

// ============================================================================
// 1. Obsługa błędów (perror + errno + własny wyjątek)
// ============================================================================
void zglos_blad(const char* kontekst, bool rzuc_wyjatek) {
    int kod = errno;
    std::perror(kontekst);
    if (rzuc_wyjatek) {
        std::ostringstream oss;
        oss << kontekst << " (errno=" << kod << ": " << std::strerror(kod) << ")";
        throw BladSystemowy(oss.str());
    }
}

// ============================================================================
// 2. Bezpieczne operacje na semaforach System V (z obsługą EINTR)
// ============================================================================
bool sem_op_zmien(int semid, unsigned short nr, short zmiana) {
    // Formularz operacji na semaforze: numer szufladki, zmiana (-1 zajmij / +1 zwolnij), tryb blokujący (0)
    struct sembuf op{nr, zmiana, 0};
    while (semop(semid, &op, 1) == -1) {
        if (errno == EINTR) {
            continue; // Sygnał przerwał czekanie — wznawiamy operację
        }
        std::perror("semop");
        return false;
    }
    return true;
}

bool sem_zajmij(int semid, unsigned short nr) {
    // Operacja P (wait): zmniejsza semafor o 1 (usypia proces, jeśli wartość wynosi 0)
    return sem_op_zmien(semid, nr, -1);
}

bool sem_zwolnij(int semid, unsigned short nr) {
    // Operacja V (post): zwiększa semafor o 1 (budzi proces czekający na zasób)
    return sem_op_zmien(semid, nr, +1);
}

// ============================================================================
// 3. Łączenie z istniejącymi zasobami IPC (używane przez procesy potomne)
// ============================================================================
static key_t zrob_klucz(int proj_id) {
    key_t klucz = ftok(FTOK_PATH, proj_id);
    if (klucz == -1) {
        zglos_blad("ftok");
    }
    return klucz;
}

int polacz_shm() {
    key_t klucz = zrob_klucz(PROJ_SHM);
    int shmid = shmget(klucz, sizeof(SharedState), 0600);
    if (shmid == -1) {
        zglos_blad("shmget (polacz_shm)");
    }
    return shmid;
}

SharedState* dolacz_shm(int shmid) {
    void* ptr = shmat(shmid, nullptr, 0);
    if (ptr == reinterpret_cast<void*>(-1)) {
        zglos_blad("shmat");
    }
    return static_cast<SharedState*>(ptr);
}

void odlacz_shm(const SharedState* stan) {
    if (stan != nullptr && stan != reinterpret_cast<const SharedState*>(-1)) {
        if (shmdt(stan) == -1) {
            std::perror("shmdt");
        }
    }
}

int polacz_sem() {
    key_t klucz = zrob_klucz(PROJ_SEM);
    int semid = semget(klucz, SEM_COUNT, 0600);
    if (semid == -1) {
        zglos_blad("semget (polacz_sem)");
    }
    return semid;
}

int polacz_msg(int proj_id) {
    key_t klucz = zrob_klucz(proj_id);
    int msgid = msgget(klucz, 0600);
    if (msgid == -1) {
        zglos_blad("msgget (polacz_msg)");
    }
    return msgid;
}

// ============================================================================
// 4. Czas symulacji i usypianie bez busy waiting
// ============================================================================
long long aktualny_czas_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

int oblicz_minute_symulacji(const SharedState* stan) {
    if (stan == nullptr || stan->cfg.skala_czasu_ms <= 0) {
        return 0;
    }
    long long uplynelo_ms = aktualny_czas_ms() - stan->czas_startu_ms;
    if (uplynelo_ms < 0) {
        return 0;
    }
    return static_cast<int>(uplynelo_ms / stan->cfg.skala_czasu_ms);
}

void spij_ms_bez_busy(int ms) {
    if (ms <= 0) {
        return;
    }
    // nanosleep pozwala dokładnie wznowić sen o `pozostalo` w razie przerwania przez sygnał (EINTR)
    struct timespec req{};
    req.tv_sec = ms / 1000;
    req.tv_nsec = static_cast<long>(ms % 1000) * 1000000L;

    struct timespec rem{};
    while (nanosleep(&req, &rem) == -1) {
        if (errno == EINTR) {
            req = rem; // Dokończ pozostały czas snu po obsłudze sygnału
            continue;
        }
        std::perror("nanosleep");
        break;
    }
}

void spij_minuty_sym(int minuty, int skala_czasu_ms) {
    if (minuty > 0 && skala_czasu_ms > 0) {
        spij_ms_bez_busy(minuty * skala_czasu_ms);
    }
}

// ============================================================================
// 5. Atomowy zapis logów (open/write/close + SEM_LOG) i kolorowany terminal
// ============================================================================
static const char* kod_ansi_koloru(KolorLogu kolor) {
    switch (kolor) {
        case KOLOR_SUKCES:      return "\033[32m"; // Zielony
        case KOLOR_OSTRZEZENIE: return "\033[33m"; // Żółty
        case KOLOR_AWARIA:      return "\033[31m"; // Czerwony
        case KOLOR_SYGNAL:      return "\033[36m"; // Cyjan
        case KOLOR_INFO:
        default:                return "\033[0m";  // Domyślny
    }
}

void zapisz_log(int semid,
                const SharedState* stan,
                const std::string& zrodlo,
                const std::string& tresc,
                KolorLogu kolor) {
    // Formatujemy znacznik czasu symulacji jako [HH:MM] oraz PID procesu
    int min_sym = (stan != nullptr) ? oblicz_minute_symulacji(stan) : 0;
    int godz = (min_sym / 60) % 24;
    int min  = min_sym % 60;

    char czas_buf[16];
    std::snprintf(czas_buf, sizeof(czas_buf), "%02d:%02d", godz, min);

    std::ostringstream oss;
    oss << "[" << czas_buf << "] [" << zrodlo << " PID=" << getpid() << "] " << tresc;
    std::string linia = oss.str();
    std::string linia_plik = linia + "\n";

    // Sekcja krytyczna: tylko jeden proces naraz dopisuje do pliku i wypisuje na terminal
    if (!sem_zajmij(semid, SEM_LOG)) {
        return;
    }

    // Niskopoziomowe otwarcie pliku logów z minimalnymi prawami dostępu (0600) i dopisywaniem na końcu
    int fd = open(LOG_FILE_PATH, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd == -1) {
        std::perror("open log");
        sem_zwolnij(semid, SEM_LOG); // Zawsze zwalniamy semafor przed wyjściem z funkcji!
        return;
    }

    // Zapis czystego tekstu (bez kodów kolorów ANSI) do pliku raportu
    if (write(fd, linia_plik.c_str(), linia_plik.size()) == -1) {
        std::perror("write log");
    }

    if (close(fd) == -1) {
        std::perror("close log");
    }

    // Zsynchronizowane, kolorowane wyjście terminala (\033[0m przywraca kolor domyślny)
    std::cout << kod_ansi_koloru(kolor) << linia << "\033[0m\n" << std::flush;

    sem_zwolnij(semid, SEM_LOG);
}

const char* nazwa_lotniska_zapasowego(int zapasowe) {
    switch (zapasowe) {
        case ZAPASOWE_KTW: return "KTW (Katowice-Pyrzowice)";
        case ZAPASOWE_WAW: return "WAW (Warszawa-Okecie)";
        case ZAPASOWE_RZE: return "RZE (Rzeszow-Jasionka)";
        default:           return "BRAK";
    }
}

const char* nazwa_typu_samolotu(int typ) {
    return (typ == SZEROKOKADLUBOWY) ? "SZEROKOKADLUBOWY" : "WASKOKADLUBOWY";
}

const char* nazwa_strefy(int strefa) {
    return (strefa == DALEKODYSTANSOWY) ? "DALEKODYSTANSOWY" : "SCHENGEN";
}
