#ifndef IPC_COMMON_HPP
#define IPC_COMMON_HPP

#include "config.hpp"

#include <sys/types.h>

// ============================================================================
// 1. Stałe dla kluczy IPC (ftok) oraz pliku raportu
// ============================================================================
// Wszystkie niezależne procesy uruchamiane przez fork()+execl() wywołują ftok()
// na tej samej ścieżce i tych samych znakach projektowych, dzięki czemu łączą
// się dokładnie z tymi samymi zasobami IPC utworzonymi przez proces `lotnisko`.
constexpr const char* FTOK_PATH = ".";
constexpr const char* LOG_FILE_PATH = "raport_lotnisko.log";

constexpr int PROJ_SHM          = 'S'; // Pamięć dzielona (SharedState)
constexpr int PROJ_SEM          = 'M'; // Zbiór semaforów System V
constexpr int PROJ_MSG_ZADANIA  = 'Q'; // Kolejka: Samolot -> Kontroler
constexpr int PROJ_MSG_ODP      = 'R'; // Kolejka: Kontroler -> Samolot
constexpr int PROJ_MSG_OBSLUGA  = 'G'; // Kolejka: Samolot <-> Obsługa naziemna
constexpr int PROJ_MSG_PASAZER  = 'P'; // Kolejka: Pasażer <-> Samolot

// ============================================================================
// 2. Stałe domenowe lotniska
// ============================================================================
constexpr int MAX_STANOWISK = 50;       // Maksymalny rozmiar tablicy w SharedState
constexpr int MIN_ODSTEP_PASA_MIN = 2;  // Min. odstęp między operacjami na pasie (min symulacji)

// Priorytety komunikatów (mtype > 0) w kolejce żądań do Kontrolera (niższa liczba = pilniejsze)
constexpr long PRIO_AWARYJNE        = 1;
constexpr long PRIO_NISKIE_PALIWO   = 2;
constexpr long PRIO_ZWYKLE_LADOWANIE = 3;
constexpr long PRIO_START           = 4;

// Wartość mtype dla zleceń wysyłanych do obsługi naziemnej / hali odlotów
// (odpowiedzi zwrotne używają mtype = pid_odbiorcy)
constexpr long MTYPE_ZLECENIE = 1;

// ============================================================================
// 3. Indeksy semaforów w zbiorze System V
// ============================================================================
// Wszystkie semafory trzymamy w jednym zbiorze utworzonym przez semget(..., SEM_COUNT, IPC_CREAT | 0600).
enum SemIndex : int {
    SEM_SHM        = 0, // Mutex (1) chroniący dostęp do pamięci dzielonej SharedState
    SEM_LOG        = 1, // Mutex (1) chroniący zapis do pliku logów i wyjścia terminala
    SEM_PAS        = 2, // Mutex (1) zapewniający wyłączność pasa startowego podczas operacji
    SEM_STANOWISKA = 3, // Semafor zliczający (= cfg.liczba_stanowisk): wolne stanowiska postojowe
    SEM_LIMIT_PROC = 4, // Semafor zliczający (= cfg.max_procesow): limit aktywnych procesów bez busy waiting
    SEM_COUNT      = 5  // Łączna liczba semaforów w zbiorze System V
};

// ============================================================================
// 4. Typy wyliczeniowe stanu samolotów i decyzji wieży (POD do IPC)
// ============================================================================
enum TypSamolotu : int {
    WASKOKADLUBOWY   = 0, // 150-200 pasażerów, turnaround 25-60 min
    SZEROKOKADLUBOWY = 1  // 300+ pasażerów, turnaround 90-180 min
};

enum StrefaLotu : int {
    SCHENGEN         = 0, // 4-6 rotacji na dobę
    DALEKODYSTANSOWY = 1  // 1 rotacja na dobę
};

enum LotniskoZapasowe : int {
    ZAPASOWE_BRAK = 0,
    ZAPASOWE_KTW  = 1,
    ZAPASOWE_WAW  = 2,
    ZAPASOWE_RZE  = 3
};

enum TypOperacji : int {
    OP_LADOWANIE = 1,
    OP_AWARYJNE  = 2,
    OP_START     = 3
};

enum DecyzjaWiezy : int {
    DEC_ZGODA          = 1,
    DEC_PRZEKIEROWANIE = 2,
    DEC_WSTRZYMANIE    = 3,
    DEC_ZAMKNIECIE     = 4
};

enum AkcjaPasazera : int {
    PAS_DEBOARDING = 1,
    PAS_BOARDING   = 2,
    PAS_ODWOLANY   = 3
};

// ============================================================================
// 5. Pamięć dzielona (SharedState) – UWAGA: tylko proste typy POD (bez std::string!)
// ============================================================================
struct SharedState {
    // Kopia zwalidowanej konfiguracji (każdy proces odczyta ją z SHM po starcie)
    Config cfg;

    // Czas startu symulacji (w ms od epoki) oraz aktualna minuta doby [0..czas_symulacji_min]
    long long czas_startu_ms;
    int aktualna_minuta;

    // PID-y głównych procesów (potrzebne m.in. Zarządcy do wysyłania sygnałów kill())
    pid_t pid_lotnisko;
    pid_t pid_kontroler;
    pid_t pid_przyloty;
    pid_t pid_obsluga;
    pid_t pid_zarzadca;

    // Flagi stanu lotniska (zmieniane m.in. przez sygnały Zarządcy)
    bool pas_zamkniety;       // SIGUSR1 -> true, SIGUSR2 -> false
    bool lotnisko_zamkniete;  // SIGTERM/SIGRTMIN -> true (koniec przyjmowania nowych lotów)
    bool symulacja_aktywna;   // false gdy cała symulacja kończy pracę

    // Stan pasa startowego i płyty postojowej
    int ostatnia_operacja_min;        // Minuta ostatniego startu lub lądowania (pilnowanie odstępu >= 2 min)
    pid_t stanowiska[MAX_STANOWISK];  // 0 = wolne, >0 = PID samolotu zajmującego dane stanowisko

    // Liczniki statystyczne do podsumowania symulacji
    int liczba_ladowan;
    int liczba_startow;
    int liczba_awaryjnych;
    int liczba_przekierowan;
    int aktywne_samoloty;
};

// ============================================================================
// 6. Struktury komunikatów System V (kolejki komunikatów)
// ============================================================================
// ZASADA: Pierwsze pole każdej struktury MUSI mieć typ `long mtype` (> 0).
// Do msgsnd() i msgrcv() przekazujemy rozmiar: sizeof(Struktura) - sizeof(long).

struct MsgZadanieWiezy {
    long mtype;           // Priorytet: PRIO_AWARYJNE / PRIO_NISKIE_PALIWO / PRIO_ZWYKLE_LADOWANIE / PRIO_START
    pid_t pid_samolotu;   // PID nadawcy (służy też do odesłania odpowiedzi)
    int typ_operacji;     // Wartość z enum TypOperacji
    int typ_samolotu;     // Wartość z enum TypSamolotu
    int strefa;           // Wartość z enum StrefaLotu
    int paliwo_min;       // Pozostały zapas paliwa na krążenie (w minutach symulacji)
    int nr_stanowiska;    // Dla startu: zajmowane stanowisko; dla lądowania: -1
    int nr_lotu;          // Numer kolejny rotacji samolotu w ciągu doby
};

struct MsgOdpowiedzWiezy {
    long mtype;           // Adresat: PID konkretnego samolotu (pid_samolotu)
    int decyzja;          // Wartość z enum DecyzjaWiezy
    int nr_stanowiska;    // Przydzielone stanowisko [0..S-1] lub -1
    int zapasowe;         // Wartość z enum LotniskoZapasowe (np. ZAPASOWE_KTW)
    int slot_min;         // Wyznaczona minuta operacji
    char opis[64];        // Krótki komunikat tekstowy do logów
};

struct MsgObsluga {
    long mtype;           // MTYPE_ZLECENIE (1) do obsługi, lub pid_samolotu przy potwierdzeniu gotowości
    pid_t pid_samolotu;
    int typ_samolotu;     // Wartość z enum TypSamolotu
    int nr_stanowiska;
    int liczba_pasazerow;
    int czas_turnaround_min;
};

struct MsgPasazer {
    long mtype;           // MTYPE_ZLECENIE (1) = pasażer w hali odlotów, lub pid_samolotu/pid_pasazera
    pid_t pid_pasazera;
    pid_t pid_samolotu;
    int strefa;           // Wartość z enum StrefaLotu
    int akcja;            // Wartość z enum AkcjaPasazera
};

#endif // IPC_COMMON_HPP
