#ifndef IPC_HELPERS_HPP
#define IPC_HELPERS_HPP

#include "ipc_common.hpp"

#include <stdexcept>
#include <string>
#include <sys/ipc.h>
#include <sys/sem.h>

// Na Linuksie (torus.uck.pk.edu.pl) unia semun musi być zdefiniowana przez programistę;
// na macOS jest już zdefiniowana w <sys/sem.h>.
#if defined(__linux__)
union semun {
    int val;
    struct semid_ds* buf;
    unsigned short* array;
};
#endif

// ============================================================================
// 1. Własna klasa wyjątku i obsługa błędów systemowych (perror + errno)
// ============================================================================
class BladSystemowy : public std::runtime_error {
public:
    explicit BladSystemowy(const std::string& komunikat)
        : std::runtime_error(komunikat) {}
};

// Wywołuje std::perror(kontekst), dopisuje kod errno i opcjonalnie rzuca wyjątek BladSystemowy
void zglos_blad(const char* kontekst, bool rzuc_wyjatek = true);

// ============================================================================
// 2. Bezpieczne wrappery na semafory System V (odporne na EINTR)
// ============================================================================
bool sem_op_zmien(int semid, unsigned short nr, short zmiana);
bool sem_zajmij(int semid, unsigned short nr);
bool sem_zwolnij(int semid, unsigned short nr);

// ============================================================================
// 3. Pomocniki do łączenia z istniejącymi zasobami IPC (dla procesów potomnych)
// ============================================================================
int polacz_shm();
SharedState* dolacz_shm(int shmid);
void odlacz_shm(const SharedState* stan);
int polacz_sem();
int polacz_msg(int proj_id);

// ============================================================================
// 4. Czas symulacji i usypianie bez busy waiting
// ============================================================================
long long aktualny_czas_ms();
int oblicz_minute_symulacji(const SharedState* stan);
void spij_ms_bez_busy(int ms);
void spij_minuty_sym(int minuty, int skala_czasu_ms);

// ============================================================================
// 5. Atomowy zapis logów (open/write/close + SEM_LOG) i kolorowany terminal
// ============================================================================
enum KolorLogu : int {
    KOLOR_INFO        = 0, // Biały / domyślny
    KOLOR_SUKCES      = 1, // Zielony (lądowanie, start, otwarcie pasa)
    KOLOR_OSTRZEZENIE = 2, // Żółty (opóźnienie, przekierowanie, zamknięcie pasa)
    KOLOR_AWARIA      = 3, // Czerwony (lądowanie awaryjne, błąd, zamknięcie lotniska)
    KOLOR_SYGNAL      = 4  // Cyjan (komunikaty Zarządcy i Wieży)
};

// Zapisuje zdarzenie do pliku LOG_FILE_PATH (niskopoziomowo: open/write/close z prawami 0600)
// oraz wypisuje je w kolorze na terminal — całość chroniona semaforem SEM_LOG.
void zapisz_log(int semid,
                const SharedState* stan,
                const std::string& zrodlo,
                const std::string& tresc,
                KolorLogu kolor = KOLOR_INFO);

// Pomocnicze konwersje enum -> czytelny tekst (do logów)
const char* nazwa_lotniska_zapasowego(int zapasowe);
const char* nazwa_typu_samolotu(int typ);
const char* nazwa_strefy(int strefa);

#endif // IPC_HELPERS_HPP
