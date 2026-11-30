#include "config.hpp"

#include <cerrno>
#include <climits>
#include <cstdlib>
#include <iostream>
#include <string>


// Funkcja pomocnicza (widoczna tylko w tym pliku):
// Zamienia napis `tekst` na liczbę całkowitą i sprawdza, czy mieści się w [min_val, max_val].
// Zwraca true, jeśli konwersja i walidacja się powiodły; w przeciwnym razie wypisuje błąd i zwraca false.
static bool parsuj_int_w_zakresie(const char* tekst,
                                  int min_val,
                                  int max_val,
                                  int& wynik,
                                  const char* nazwa_parametru) {
    // Sprawdzamy, czy napis nie jest pusty
    if (tekst == nullptr || tekst[0] == '\0') {
        std::cerr << "[BLAD] Parametr '" << nazwa_parametru << "' nie moze byc pusty.\n";
        return false;
    }

    // strtol zamienia napis na long i ustawia wskaźnik `koniec` na pierwszy nieprzeczytany znak.
    // Przed wywołaniem zerujemy errno, żeby wykryć ewentualne przepełnienie (ERANGE).
    errno = 0;
    char* koniec = nullptr;
    long wartosc = std::strtol(tekst, &koniec, 10);

    // Weryfikacja poprawności konwersji (odrzucamy puste cyfry, śmieci typu "12abc" oraz przepełnienie int)
    if (koniec == tekst || *koniec != '\0') {
        std::cerr << "[BLAD] Niepoprawna wartosc dla '" << nazwa_parametru << "': " << tekst << "\n";
        return false;
    }
    if (errno == ERANGE || wartosc < INT_MIN || wartosc > INT_MAX) {
        std::cerr << "[BLAD] Liczba dla '" << nazwa_parametru << "' wykracza poza zakres typu int.\n";
        return false;
    }

    // Sprawdzenie dopuszczalnego zakresu logicznego parametru [min_val..max_val]
    if (wartosc < min_val || wartosc > max_val) {
        std::cerr << "[BLAD] Parametr '" << nazwa_parametru
                  << "' poza zakresem [" << min_val << ", " << max_val << "].\n";
        return false;
    }

    // Zapisanie zwalidowanej wartości do pola struktury Config (przez referencję)
    wynik = static_cast<int>(wartosc);
    return true;
}

void wypisz_uzycie(const char* nazwa_programu) {
    std::cout << "Uzycie programu: " << nazwa_programu << " [opcje]\n"
              << "  -s <liczba>  liczba stanowisk postojowych (1..50, domyslnie 12)\n"
              << "  -t <ms>      skala czasu: ile ms trwa 1 min symulacji (1..1000, domyslnie 30)\n"
              << "  -d <min>     czas trwania symulacji w minutach (10..2880, domyslnie 1440)\n"
              << "  -p <liczba>  maksymalna liczba jednoczesnych procesow (5..100, domyslnie 40)\n"
              << "  -n <liczba>  liczba samolotow do wygenerowania (1..300, domyslnie 100)\n"
              << "  -h           wyswietl pomoc\n";
}

void wypisz_konfiguracje(const Config& cfg) {
    // Wyświetlenie aktywnych parametrów przed uruchomieniem procesów potomnych
    std::cout << "=== Konfiguracja symulacji lotniska ===\n"
              << "  Liczba stanowisk:   " << cfg.liczba_stanowisk << "\n"
              << "  Skala czasu (ms):   " << cfg.skala_czasu_ms << "\n"
              << "  Czas symulacji min: " << cfg.czas_symulacji_min << "\n"
              << "  Max procesow:       " << cfg.max_procesow << "\n"
              << "  Liczba samolotow:   " << cfg.liczba_samolotow << "\n"
              << "=======================================\n";
}

bool wczytaj_konfiguracje(int argc, char* argv[], Config& cfg) {
    for (int i = 1; i < argc; ++i) {
        std::string flaga = argv[i];

        if (flaga == "-h" || flaga == "--help") {
            wypisz_uzycie(argv[0]);
            return false; // Zatrzymujemy start symulacji po wyświetleniu pomocy
        }

        // Tablica obsługiwanych flag – zamiast powtarzać ten sam blok if/else 5 razy
        struct Opcja {
            const char* flaga;
            int min_val;
            int max_val;
            int* pole;
            const char* nazwa;
        };
        const Opcja opcje[] = {
            {"-s", 1,  50,   &cfg.liczba_stanowisk,   "liczba_stanowisk (-s)"},
            {"-t", 1,  1000, &cfg.skala_czasu_ms,     "skala_czasu_ms (-t)"},
            {"-d", 10, 2880, &cfg.czas_symulacji_min, "czas_symulacji_min (-d)"},
            {"-p", 5,  100,  &cfg.max_procesow,       "max_procesow (-p)"},
            {"-n", 1,  300,  &cfg.liczba_samolotow,   "liczba_samolotow (-n)"},
        };

        bool dopasowano = false;
        for (const auto& op : opcje) {
            if (flaga == op.flaga) {
                if (i + 1 >= argc) {
                    std::cerr << "[BLAD] Brak wartosci po fladze " << op.flaga << ".\n";
                    return false;
                }
                if (!parsuj_int_w_zakresie(argv[++i], op.min_val, op.max_val, *op.pole, op.nazwa)) {
                    return false;
                }
                dopasowano = true;
                break;
            }
        }

        if (!dopasowano) {
            std::cerr << "[BLAD] Nieznany argument: " << flaga << "\n";
            wypisz_uzycie(argv[0]);
            return false;
        }
    }

    return true;
}
