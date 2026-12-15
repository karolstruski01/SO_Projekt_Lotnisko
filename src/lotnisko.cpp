/**
 * Proces główny: lotnisko
 *
 * Odpowiada za:
 *  1. Wczytanie i walidację parametrów uruchomieniowych symulacji (Config).
 *  2. Utworzenie i inicjalizację zasobów IPC System V z minimalnymi prawami
 * 0600:
 *     - segment pamięci dzielonej (SharedState),
 *     - zbiór 5 semaforów (SEM_SHM, SEM_LOG, SEM_PAS, SEM_STANOWISKA,
 * SEM_LIMIT_PROC),
 *     - 4 kolejki komunikatów (żądania do wieży, odpowiedzi wieży, obsługa
 * naziemna, pasażerowie).
 *  3. (Kolejny etap) Uruchomienie procesów potomnych przez fork() + execl() i
 * nadzór przez waitpid().
 *  4. Gwarantowane posprzątanie wszystkich zasobów IPC po zakończeniu lub
 * przerwaniu (SIGINT/SIGTERM).
 */

#include "config.hpp"
#include "ipc_common.hpp"
#include "ipc_helpers.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {

// Globalne uchwyty zasobów IPC (-1 / nullptr oznacza, że zasób nie jest
// aktywny)
int g_shmid = -1;
int g_semid = -1;
int g_msg_zadania = -1;
int g_msg_odp = -1;
int g_msg_obsluga = -1;
int g_msg_pasazer = -1;
SharedState *g_stan = nullptr;

// Flaga ustawiana asynchronicznie w handlerze SIGINT / SIGTERM
volatile sig_atomic_t g_przerwano = 0;

void obsluga_sygnalu_zakonczenia(int /*sig*/) { g_przerwano = 1; }

// Tworzy kolejkę komunikatów System V dla podanego znaku projektowego z prawami
// 0600
int utworz_kolejke(int proj_id, const char *nazwa) {
  key_t klucz = ftok(FTOK_PATH, proj_id);
  if (klucz == -1) {
    zglos_blad("ftok (kolejka)");
  }
  int msgid = msgget(klucz, IPC_CREAT | 0600);
  if (msgid == -1) {
    zglos_blad(nazwa);
  }
  return msgid;
}

// Uruchamia osobny program potomny przez obowiązkowy schemat fork() + execl()
// (opcjonalny `arg1` przekazuje np. numer ekipy do `./obsluga_naziemna`)
pid_t uruchom_proces(const char *sciezka, const char *nazwa,
                     const char *arg1 = nullptr) {
  pid_t pid = fork();
  if (pid == -1) {
    zglos_blad("fork");
  }
  if (pid == 0) {
    if (arg1 != nullptr) {
      execl(sciezka, nazwa, arg1, static_cast<char *>(nullptr));
    } else {
      execl(sciezka, nazwa, static_cast<char *>(nullptr));
    }
    std::perror("execl");
    _exit(1);
  }
  return pid;
}

// Bezpiecznie odłącza pamięć dzieloną i usuwa z jądra wszystkie utworzone
// struktury IPC (IPC_RMID). Wielokrotne wywołanie jest bezpieczne dzięki
// zerowaniu identyfikatorów na -1.
void posprzataj_ipc() {
  if (g_stan != nullptr) {
    odlacz_shm(g_stan);
    g_stan = nullptr;
  }

  if (g_shmid != -1) {
    if (shmctl(g_shmid, IPC_RMID, nullptr) == -1) {
      std::perror("shmctl IPC_RMID");
    }
    g_shmid = -1;
  }

  if (g_semid != -1) {
    if (semctl(g_semid, 0, IPC_RMID) == -1) {
      std::perror("semctl IPC_RMID");
    }
    g_semid = -1;
  }

  int *kolejki[] = {&g_msg_zadania, &g_msg_odp, &g_msg_obsluga, &g_msg_pasazer};
  for (int *q : kolejki) {
    if (*q != -1) {
      if (msgctl(*q, IPC_RMID, nullptr) == -1) {
        std::perror("msgctl IPC_RMID");
      }
      *q = -1;
    }
  }
}

} // namespace

int main(int argc, char *argv[]) {
  // 1. Wczytanie i walidacja parametrów startowych podanych przez użytkownika
  Config cfg;
  if (!wczytaj_konfiguracje(argc, argv, cfg)) {
    return 1;
  }
  wypisz_konfiguracje(cfg);

  // 2. Rejestracja obsługi SIGINT (Ctrl+C) oraz SIGTERM przez sigaction(),
  //    aby w razie przerwania symulacji bezpiecznie posprzątać zasoby IPC
  struct sigaction sa{};
  sa.sa_handler = obsluga_sygnalu_zakonczenia;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;

  if (sigaction(SIGINT, &sa, nullptr) == -1) {
    std::perror("sigaction SIGINT");
    return 1;
  }
  if (sigaction(SIGTERM, &sa, nullptr) == -1) {
    std::perror("sigaction SIGTERM");
    return 1;
  }

  try {
    // 3. Utworzenie i dołączenie segmentu pamięci dzielonej (SharedState, prawa
    // 0600)
    key_t klucz_shm = ftok(FTOK_PATH, PROJ_SHM);
    if (klucz_shm == -1) {
      zglos_blad("ftok shm");
    }
    g_shmid = shmget(klucz_shm, sizeof(SharedState), IPC_CREAT | 0600);
    if (g_shmid == -1) {
      zglos_blad("shmget");
    }
    g_stan = dolacz_shm(g_shmid);

    // 4. Utworzenie zbioru 5 semaforów System V i ustawienie ich wartości
    // początkowych
    key_t klucz_sem = ftok(FTOK_PATH, PROJ_SEM);
    if (klucz_sem == -1) {
      zglos_blad("ftok sem");
    }
    g_semid = semget(klucz_sem, SEM_COUNT, IPC_CREAT | 0600);
    if (g_semid == -1) {
      zglos_blad("semget");
    }

    const int wartosci_sem[SEM_COUNT] = {
        1, // SEM_SHM        (mutex pamięci dzielonej)
        1, // SEM_LOG        (mutex pliku logów i terminala)
        1, // SEM_PAS        (mutex wyłączności pasa startowego)
        cfg.liczba_stanowisk, // SEM_STANOWISKA (liczba wolnych stanowisk na
                              // płycie)
        cfg.max_procesow      // SEM_LIMIT_PROC (limit jednoczesnych procesów)
    };
    for (int i = 0; i < SEM_COUNT; ++i) {
      union semun arg{};
      arg.val = wartosci_sem[i];
      if (semctl(g_semid, i, SETVAL, arg) == -1) {
        zglos_blad("semctl SETVAL");
      }
    }

    // 5. Utworzenie 4 kolejek komunikatów System V (prawa 0600)
    g_msg_zadania = utworz_kolejke(PROJ_MSG_ZADANIA, "msgget zadania");
    g_msg_odp = utworz_kolejke(PROJ_MSG_ODP, "msgget odpowiedzi");
    g_msg_obsluga = utworz_kolejke(PROJ_MSG_OBSLUGA, "msgget obsluga");
    g_msg_pasazer = utworz_kolejke(PROJ_MSG_PASAZER, "msgget pasazer");

    // 6. Inicjalizacja początkowego stanu lotniska w pamięci dzielonej
    std::memset(g_stan, 0, sizeof(SharedState));
    g_stan->cfg = cfg;
    g_stan->czas_startu_ms = aktualny_czas_ms();
    g_stan->pid_lotnisko = getpid();
    g_stan->symulacja_aktywna = true;
    // Ustawienie czasu ostatniej operacji na -2 min pozwala pierwszemu
    // samolotowi wylądować od razu w minucie 0 bez sztucznego opóźnienia
    g_stan->ostatnia_operacja_min = -MIN_ODSTEP_PASA_MIN;

    // 7. Usunięcie starego pliku raportu z poprzedniego uruchomienia (brak
    // pliku ENOENT to nie błąd)
    if (unlink(LOG_FILE_PATH) == -1 && errno != ENOENT) {
      std::perror("unlink log");
    }

    int liczba_ekip = std::min(4, cfg.liczba_stanowisk);
    zapisz_log(g_semid, g_stan, "LOTNISKO",
               "Zasoby IPC utworzone poprawnie. Uruchamiam kontrolera, " +
                   std::to_string(liczba_ekip) +
                   " ekipy obslugi naziemnej oraz generator przylotow...",
               KOLOR_SUKCES);

    // 8. Uruchomienie procesów głównych przez fork() + execl()
    pid_t pid_kontroler = uruchom_proces("./kontroler", "kontroler");

    std::vector<pid_t> pidy_obslugi;
    pidy_obslugi.reserve(static_cast<size_t>(liczba_ekip));
    for (int i = 1; i <= liczba_ekip; ++i) {
      std::string nr = std::to_string(i);
      pidy_obslugi.push_back(
          uruchom_proces("./obsluga_naziemna", "obsluga_naziemna", nr.c_str()));
    }

    pid_t pid_przyloty = uruchom_proces("./przyloty", "przyloty");
    if (sem_zajmij(g_semid, SEM_SHM)) {
      g_stan->pid_kontroler = pid_kontroler;
      g_stan->pid_obsluga = pidy_obslugi.front();
      g_stan->pid_przyloty = pid_przyloty;
      sem_zwolnij(g_semid, SEM_SHM);
    }

    // 9. Oczekiwanie na zakończenie generatora przylotów (a tym samym wszystkich samolotów).
    //    Jeśli użytkownik naciśnie Ctrl+C (g_przerwano), propagujemy SIGTERM do procesów potomnych.
    int status = 0;
    while (waitpid(pid_przyloty, &status, 0) == -1) {
      if (errno == EINTR) {
        if (g_przerwano) {
          kill(pid_przyloty, SIGTERM);
          kill(pid_kontroler, SIGTERM);
          for (pid_t pid_ekipy : pidy_obslugi) {
            kill(pid_ekipy, SIGTERM);
          }
        }
        continue;
      }
      std::perror("waitpid przyloty");
      break;
    }

    // 10. Wszystkie samoloty zakończyły loty -> oznaczamy koniec symulacji i zamykamy
    //     ekipy obsługi naziemnej oraz wieżę kontroli lotów przez SIGTERM + waitpid()
    if (sem_zajmij(g_semid, SEM_SHM)) {
      g_stan->symulacja_aktywna = false;
      sem_zwolnij(g_semid, SEM_SHM);
    }

    for (pid_t pid_ekipy : pidy_obslugi) {
      if (kill(pid_ekipy, SIGTERM) == -1 && errno != ESRCH) {
        std::perror("kill SIGTERM obsluga_naziemna");
      }
    }
    for (pid_t pid_ekipy : pidy_obslugi) {
      while (waitpid(pid_ekipy, &status, 0) == -1) {
        if (errno == EINTR) {
          continue;
        }
        std::perror("waitpid obsluga_naziemna");
        break;
      }
    }

    if (kill(pid_kontroler, SIGTERM) == -1 && errno != ESRCH) {
      std::perror("kill SIGTERM kontroler");
    }
    while (waitpid(pid_kontroler, &status, 0) == -1) {
      if (errno == EINTR) {
        continue;
      }
      std::perror("waitpid kontroler");
      break;
    }

    // 11. Podsumowanie statystyk dobowych z pamięci dzielonej
    if (sem_zajmij(g_semid, SEM_SHM)) {
      std::string podsumowanie =
          "Podsumowanie doby: ladowan=" + std::to_string(g_stan->liczba_ladowan) +
          ", startow=" + std::to_string(g_stan->liczba_startow) +
          ", awaryjnych=" + std::to_string(g_stan->liczba_awaryjnych) +
          ", przekierowan=" + std::to_string(g_stan->liczba_przekierowan) + ".";
      sem_zwolnij(g_semid, SEM_SHM);
      zapisz_log(g_semid, g_stan, "LOTNISKO", podsumowanie, KOLOR_SYGNAL);
    }

    zapisz_log(g_semid, g_stan, "LOTNISKO",
               "Zamykanie symulacji i sprzatanie zasobow IPC.", KOLOR_INFO);
  } catch (const BladSystemowy &e) {
    std::cerr << "[BLAD KRYTYCZNY] " << e.what() << "\n";
    posprzataj_ipc();
    return 1;
  }

  posprzataj_ipc();
  return 0;
}
