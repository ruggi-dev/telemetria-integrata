#ifndef PROCESS_SCAN_H
#define PROCESS_SCAN_H

#include <stddef.h>
#include <sys/types.h>
#include "daemon_log.h"

/*
 * Classificazione dei processi per la limitazione della CPU.
 * Primo passo: solo lettura di /proc e log (dry-run), nessun limite applicato.
 */

#define PROCESS_WHITELIST_DEFAULT_PATH "/etc/telemetria/whitelist.conf"
#define PROCESS_PROTECTED_SLICE "telemetria-protected.slice"
/* Campioni tra due scansioni; si scansiona anche a ogni cambio di stato CPU. */
#define PROCESS_SCAN_EVERY_SAMPLES 10 
#define PROCESS_VALUE_SIZE 512

typedef enum {
	WHITELIST_UNIT,
	WHITELIST_EXE
} whitelist_kind_t;

/* Regola: "unit <nome>" oppure "exe <percorso assoluto>", opzionale "inherit no". */
typedef struct {
	whitelist_kind_t kind;
	char value[PROCESS_VALUE_SIZE];
	/* 0: protegge solo il processo principale, non i figli con la stessa regola. */
	int inherit;
} whitelist_rule_t;

typedef struct {
	whitelist_rule_t *rules;
	size_t count;
	size_t invalid_lines;
} process_whitelist_t;

typedef enum {
	PROCESS_EXCLUDED,   /* PID 1 o thread del kernel: mai toccati */
	PROCESS_PROTECTED,  /* in whitelist */
	PROCESS_LIMITABLE   /* tutto il resto */
} process_class_t;

// Informazioni di un singolo processo lette da /proc
typedef struct {
	pid_t pid;
	pid_t ppid; // PID del processo padre
	int is_kthread; // 1 se il processo è un thread del kernel, 0 altrimenti
	char exe[PROCESS_VALUE_SIZE];    /* vuoto se non leggibile */
	char cgroup[PROCESS_VALUE_SIZE]; /* percorso cgroup v2 (riga "0::") */
	char unit[256];                  /* unit systemd ricavata dal cgroup */
} process_info_t;

typedef struct {
	size_t protected_count; // Numero di processi protetti
	size_t limitable_count; // Numero di processi limitabili
	size_t excluded_count; // Numero di processi esclusi
	size_t vanished_count; // Numero di processi scomparsi durante la scansione
	size_t misplaced_count; // Processi protetti trovati in user.slice (quindi limitati)
	size_t moved_count;     // Di questi, spostati in telemetria-protected.slice
} process_scan_summary_t;

/* @return 1 regola valida, 0 riga vuota o commento, -1 riga non valida. */
int whitelist_parse_line(const char *line, whitelist_rule_t *rule);
/* @return 0 se il file e stato letto (le righe errate sono ignorate e loggate), -1 altrimenti. */
int whitelist_load(const char *path, process_whitelist_t *whitelist, daemon_log_t *log);
void whitelist_free(process_whitelist_t *whitelist);

void process_unit_from_cgroup(const char *cgroup, char *unit, size_t size);
/* @return 0, oppure -1 se il processo non esiste piu o non e leggibile. */
int process_read_info(const char *proc_root, pid_t pid, process_info_t *info);
process_class_t process_classify(const process_whitelist_t *whitelist,
				 const process_info_t *info,
				 const process_info_t *parent_process_info_ptr);
/* Scansiona proc_root e scrive il riepilogo nel log; detailed: una riga per processo. */
//detailed indica se loggare una riga per ogni processo scansionato
/* cgroup_root: NULL = prova (solo log); altrimenti i protetti in user.slice vengono spostati. */
int process_scan(const char *proc_root, const process_whitelist_t *whitelist,
		 process_scan_summary_t *summary, daemon_log_t *log, int detailed,
		 const char *cgroup_root);

#endif /* PROCESS_SCAN_H */
