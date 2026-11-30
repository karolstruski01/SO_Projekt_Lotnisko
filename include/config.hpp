#ifndef CONFIG_HPP
#define CONFIG_HPP

// Struktura przechowująca zwalidowane parametry uruchomieniowe symulacji
struct Config {
    int liczba_stanowisk = 12;
    int skala_czasu_ms = 30;
    int czas_symulacji_min = 1440;
    int max_procesow=40;
    int liczba_samolotow=100;

};

// Parsuje argumenty linii poleceń (np. ./lotnisko -s 12 -t 30 -d 1440 -p 40 -n 100)
// i sprawdza, czy mieszczą się w dozwolonych zakresach.
// Zwraca true, jeśli wszystko jest poprawne, albo false (i wypisuje błąd), jeśli dane są błędne.
bool wczytaj_konfiguracje(int argc, char* argv[], Config& cfg);

// Wypisuje instrukcję użycia programu (jakie flagi przyjmuje).
void wypisz_uzycie(const char* nazwa_programu);

// Wypisuje aktywną konfigurację na start symulacji.
void wypisz_konfiguracje(const Config& cfg);

#endif // CONFIG_HPP