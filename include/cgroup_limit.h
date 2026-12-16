#ifndef CGROUP_LIMIT_H
#define CGROUP_LIMIT_H

/*
 * Limitazione CPU dei processi utente tramite cgroup v2.
 * Il limite si applica a user.slice (cpu.max); i processi protetti finiti in
 * user.slice vengono spostati in telemetria-protected.slice.
 */

#include <stddef.h>
#include <sys/types.h>

#include "daemon_log.h"
#include "fusion_thresholds.h"

#define CGROUP_ROOT_DEFAULT      "/sys/fs/cgroup"
#define CGROUP_LIMITED_SLICE     "user.slice"
#define CGROUP_PROTECTED_SLICE   "telemetria-protected.slice"
#define CGROUP_CPU_PERIOD_US     100000L // Periodo CPU per cgroup in microsecondi (100ms)

/* Percentuale della capacita totale concessa a user.slice per ogni stato. */
#define CGROUP_LIMIT_PCT_NORMAL  100
#define CGROUP_LIMIT_PCT_LIGHT   90
#define CGROUP_LIMIT_PCT_MEDIUM  80
#define CGROUP_LIMIT_PCT_HIGH    70

/* Percentuale per lo stato; sconosciuto o non valido = 100 (nessun limite). */
int cgroup_limit_percent(cpu_limit_state_t state);

/* Testo per cpu.max: "max 100000" oppure "<quota> 100000". 0 ok, -1 errore. */
int cgroup_limit_format(int pct, long ncpu, char *buffer, size_t size);

/* Scrive text in <root>/<relative>. Il file deve esistere. 0 ok, -1 errore (errno). */
int cgroup_write(const char *root, const char *relative, const char *text);

/* Applica la percentuale a user.slice/cpu.max. 0 ok, -1 errore. */
int cgroup_limit_apply(const char *root, int pct, daemon_log_t *log);

/* Sposta il PID nella slice protetta. 0 spostato, 1 scomparso, -1 errore. */
int cgroup_protect_pid(const char *root, pid_t pid, daemon_log_t *log);

/* Verifica che cpu.max di user.slice e la slice protetta siano scrivibili. */
int cgroup_check(const char *root, daemon_log_t *log);

#endif /* CGROUP_LIMIT_H */
