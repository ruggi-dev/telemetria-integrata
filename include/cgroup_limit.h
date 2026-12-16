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
/*
 * Percorso della slice protetta rispetto alla radice dei cgroup. systemd annida
 * ogni slice nella slice del prefisso del nome: a-b.slice sta in
 * a.slice/a-b.slice, quindi telemetria-protected.slice non sta alla radice.
 */
#define CGROUP_PROTECTED_SLICE_DIR "telemetria.slice/" CGROUP_PROTECTED_SLICE
/*
 * Cgroup foglia, dentro la slice protetta, che ospita i processi spostati dal
 * daemon. Non si puo' scrivere nel cgroup della slice: quando systemd tiene
 * attivi dei controller per i suoi figli (memory, pids, ...) il kernel rifiuta
 * i processi direttamente nella slice ("no internal processes"). Il daemon lo
 * crea al bisogno.
 */
#define CGROUP_PROTECTED_CGROUP CGROUP_PROTECTED_SLICE_DIR "/protected-processes"
#define CGROUP_CPU_PERIOD_US     100000L // Periodo CPU per cgroup in microsecondi (100ms)

/* Percentuale della capacita totale concessa a user.slice per ogni stato. */
#define CGROUP_LIMIT_PCT_NORMAL  100
#define CGROUP_LIMIT_PCT_LIGHT   95
#define CGROUP_LIMIT_PCT_MEDIUM  90
#define CGROUP_LIMIT_PCT_HIGH    85

/* Percentuale per lo stato; sconosciuto o non valido = 100 (nessun limite). */
int get_cpu_limit_percentage(cpu_limit_state_t state);

/* Testo per cpu.max: "max 100000" oppure "<quota> 100000". 0 ok, -1 errore. */
int cgroup_limit_format(int pct, long ncpu, char *buffer, size_t size);

/* Scrive text in <root>/<relative>. Il file deve esistere. 0 ok, -1 errore (errno). */
int cgroup_write(const char *root, const char *relative, const char *text);

/* Applica la percentuale a user.slice/cpu.max. 0 ok, -1 errore. */
int cgroup_limit_apply(const char *root, int pct, daemon_log_t *log);

/* Sposta il PID nel cgroup foglia della slice protetta. 0 spostato, 1 scomparso, -1 errore. */
int cgroup_protect_pid(const char *root, pid_t pid, daemon_log_t *log);

/* Verifica che cpu.max di user.slice sia scrivibile e crea il cgroup foglia della slice protetta. */
int cgroup_check(const char *root, daemon_log_t *log);

/* Vero se il percorso cgroup v2 si trova sotto /user.slice/. */
int cgroup_in_limited_slice(const char *cgroup);

/* Se il daemon e in user.slice si sposta nella slice protetta. 0 ok, -1 errore. */
int cgroup_protect_self(const char *proc_root, const char *root, daemon_log_t *log);

/*
 * Controlli di avvio di --process-limit: whitelist caricata, cgroup v2
 * scrivibile, daemon protetto, limite iniziale "max".
 * @return root se la limitazione puo partire, NULL se resta disattivata.
 */
const char *cgroup_limit_setup(const char *proc_root, const char *root,
			       int whitelist_loaded, daemon_log_t *log);

/* Vero se user.slice/cpu.max contiene gia il valore atteso per pct. */
int cgroup_limit_is_applied(const char *root, int pct);

#endif /* CGROUP_LIMIT_H */
