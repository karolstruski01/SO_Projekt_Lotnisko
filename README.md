# Lotnisko

Projekt z przedmiotu Systemy Operacyjne (Temat 16) - symulacja funkcjonowania portu lotniczego Kraków-Balice w języku C++ z wykorzystaniem niezależnych procesów oraz mechanizmów komunikacji i synchronizacji systemu Linux (System V IPC).

## Założenia projektu

Symulacja odwzorowuje działanie lotniska z jednym pasem startowym pracującym w systemie mieszanym (naprzemienne starty i lądowania z zachowaniem minimalnego odstępu 2 minut czasu symulacyjnego) oraz ograniczoną liczbą stanowisk postojowych.

Ruch lotniczy obejmuje samoloty wąskokadłubowe (głównie strefa Schengen, 4-6 rotacji na dobę, obsługa naziemna 25-60 min) oraz szerokokadłubowe (trasy dalekodystansowe, 1 rotacja na dobę, obsługa naziemna 90-180 min). Wieża kontroli lotów (WKR) przydziela sloty i stanowiska z uwzględnieniem priorytetów (lądowania awaryjne, niski zapas paliwa), a w przypadku zamknięcia pasa lub braku miejsc przekierowuje maszyny na lotniska zapasowe (KTW, RZE, WAW).

## Środowisko

- Język C++ (C++17)
- Kompilator g++ (`-Wall -Wextra -std=c++17`)
- GNU Make
- macOS - środowisko deweloperskie
- Serwer `torus.uck.pk.edu.pl` (Linux) - docelowe środowisko uruchomieniowe

## Kompilacja

```bash
make
```

Usunięcie plików obiektowych, programów wykonywalnych i logu:

```bash
make clean
```

## Uruchomienie

Program uruchamiany jest z głównego katalogu projektu.

```bash
./lotnisko [opcje]
```

Parametry:

| Parametr | Opis | Dozwolony zakres | Domyślna wartość |
|----------|------|------------------|------------------|
| `-s <liczba>` | Liczba stanowisk postojowych na płycie | 1..50 | 12 |
| `-t <ms>` | Skala czasu (ile ms trwa 1 minuta symulacji) | 1..1000 | 30 |
| `-d <min>` | Czas trwania doby symulacji w minutach | 10..2880 | 1440 |
| `-p <liczba>` | Maksymalna liczba jednoczesnych procesów potomnych | 5..100 | 40 |
| `-n <liczba>` | Liczba samolotów do wygenerowania | 1..300 | 100 |
| `-h` | Wyświetlenie instrukcji użycia | - | - |

Wszystkie parametry są walidowane przed uruchomieniem symulacji (z użyciem `strtol` i sprawdzeniem zakresów). Podanie błędnych danych przerywa start programu z czytelnym komunikatem na `stderr`.

Przykładowe uruchomienie z domyślnymi parametrami (pełna doba):

```bash
./lotnisko
```

Przykładowe skrócone uruchomienie testowe (4 stanowiska, szybsza skala czasu, 8 samolotów):

```bash
./lotnisko -s 4 -t 10 -d 180 -p 12 -n 8
```

W celu kontrolowanego przerwania działania można użyć `Ctrl+C` (`SIGINT`) lub wysłać sygnał `SIGTERM` do procesu głównego. Następuje wówczas propagacja zakończenia do procesów potomnych, odebranie ich statusów przez `waitpid()` oraz usunięcie wszystkich struktur IPC.

## Aktualnie zaimplementowane funkcjonalności

- Podział projektu na moduły (`include/config.hpp`, `include/ipc_common.hpp`, `include/ipc_helpers.hpp`, `src/`).
- Walidacja parametrów startowych podawanych z linii poleceń.
- Obsługa błędów wywołań systemowych przez `perror()` i `errno` oraz własny wyjątek `BladSystemowy`.
- Tworzenie i gwarantowane czyszczenie zasobów System V IPC (pamięć dzielona, zbiór 5 semaforów, 4 kolejki komunikatów) z minimalnymi prawami dostępu `0600`.
- Uruchamianie niezależnych procesów potomnych (`kontroler`, `przyloty`, `samolot`) wyłącznie przez `fork()` i `execl()`.
- Współdzielenie stanu lotniska (`SharedState`) w pamięci dzielonej chronionej semaforem `SEM_SHM`.
- Zarządzanie jednym pasem startowym z wyłącznością przez semafor `SEM_PAS` i minimalnym odstępem 2 minut czasu symulacyjnego.
- Komunikacja `samolot` <-> `kontroler` przez dwie kolejki komunikatów System V z priorytetyzacją zgłoszeń (awaria, niskie paliwo, zwykłe lądowanie, start) oraz adresowaniem zwrotnym po `mtype = PID`.
- Asynchroniczna obsługa sygnałów (`SIGUSR1` - zamknięcie pasa, `SIGUSR2` - otwarcie pasa, `SIGTERM`/`SIGRTMIN` - zamknięcie lotniska) przez `sigaction()` z flagami `volatile sig_atomic_t` i obsługą `EINTR`.
- Przekierowywanie samolotów na lotniska zapasowe (KTW, RZE, WAW) zależnie od zapasu paliwa przy braku wolnych stanowisk lub zamknięciu pasa/lotniska.
- Obsługa lądowań awaryjnych (priorytet na podejściu, brak ponownego startu w tym samym dniu).
- Realizacja wielokrotnych rotacji dobowych (4-6 lotów) dla samolotów strefy Schengen oraz pojedynczej rotacji dla maszyn dalekodystansowych.
- Ochrona limitu jednoczesnych procesów semaforem zliczającym `SEM_LIMIT_PROC` (bez aktywnego oczekiwania) oraz bieżące zbieranie zakończonych procesów przez `waitpid(-1, &status, WNOHANG)`.
- Automatyczne zwalnianie zasobów procesu `samolot` przy wyjściu (wzorzec RAII).
- Zsynchronizowane logowanie zdarzeń do pliku tekstowego oraz kolorowanego wyjścia terminala.

## Logi

Zdarzenia z przebiegu symulacji zapisywane są w pliku `raport_lotnisko.log` w głównym katalogu projektu (z pominięciem kodów kolorów ANSI). Przed każdym uruchomieniem stary plik logu jest usuwany przez `unlink()`.

Zapis realizowany jest niskopoziomowo za pomocą `open(..., O_WRONLY | O_CREAT | O_APPEND, 0600)`, `write()` i `close()`, a współbieżny dostęp wielu procesów chroniony jest semaforem System V `SEM_LOG`.

## Status projektu

Projekt w trakcie implementacji. Kolejne komponenty (`obsluga_naziemna`, `pasazer`, `zarzadca`) oraz scenariusze testowe z opisu zadania są rozwijane i weryfikowane etapami.
