#ifndef MONITOR_H
#define MONITOR_H

#include <stdio.h>
#include <time.h>
#include "alarms.h"
#include "daemon_log.h"
#include "metrics.h"
#include "fusion_thresholds.h"
#include "snmp_reader.h"
#include "process_scan.h"
#include "cgroup_limit.h"

/* Tutto lo stato necessario al ciclo di campionamento. */
typedef struct {
	FILE *csv; // File CSV per la registrazione dei campioni.
	FILE *events; // File per la registrazione degli eventi di monitoraggio.
	daemon_log_t *log; // Gestore del log del daemon.
	unsigned int interval; // Intervallo di campionamento in secondi.
	unsigned int duration; // Durata totale della raccolta in secondi.

	cpu_times_t previous_cpu; // Ultimi contatori CPU letti.
	io_stats_t previous_io; // Ultimi contatori I/O letti.
	struct timespec previous_time; // Istante dell'ultimo campione valido.	

	struct timespec deadline; // Scadenza del prossimo campione.
	struct timespec finish; // Istante di fine raccolta.

	alarm_tracker_t alarm_tracker; // Tracker degli allarmi.

	cpu_limit_state_t cpu_state; // Stato corrente della limitazione CPU.
	/* Vero dopo il primo calcolo dello stato CPU della raccolta. */
	int cpu_state_reported; // Flag per indicare se lo stato CPU e stato riportato.

	/* Campioni consecutivi saltati per errori locali; azzerato a ogni campione valido. */
	unsigned int consecutive_failures; // Contatore dei campioni saltati consecutivi.

	/* Ultimo esito di temperature_alarm_is_active, per loggare solo i cambi. */
	int temperature_alarm_reported; // Flag per indicare se l'allarme temperatura e stato riportato.

	/* Campioni consecutivi senza temperatura del sensore; azzerato quando torna valida. */
	unsigned int sensor_missing_samples; // Contatore dei campioni senza temperatura.
	/* Vero dopo aver segnalato nel log il sensore CPU non disponibile. */
	int sensor_missing_reported; // Flag per indicare se il sensore mancante e stato riportato.

	/* Letture SNMP fallite di fila; azzerato al primo successo. */
	unsigned int snmp_failed_samples; // Contatore delle letture SNMP fallite di fila.
	/* Vero dopo l'avviso di centralina non raggiungibile, fino al ritorno della risposta. */
	int snmp_alert_reported; // Flag per indicare se l'avviso di centralina non raggiungibile e stato riportato.

	/* Thread lettore SNMP; NULL per leggere in modo sincrono nel ciclo. */
	snmp_reader_t *reader; // Thread lettore SNMP; NULL per leggere in modo sincrono nel ciclo.
	/* Ultime sequenze dello snapshot gia elaborate. */
	unsigned long reader_metrics_seq; // Ultime sequenze dello snapshot gia elaborate.
	unsigned long reader_alarm_seq; // Ultime sequenze dello snapshot gia elaborate.
	/* Vero dopo l'avviso di dati SNMP non aggiornati, fino al ritorno di dati recenti. */
	int snmp_stale_reported; // Flag per indicare se l'avviso di dati SNMP non aggiornati e stato riportato.

	/* Whitelist per la classificazione dei processi; NULL se disattivata. */
	const process_whitelist_t *whitelist; // Whitelist per la classificazione dei processi; NULL se disattivata.
	/* Radice di /proc (NULL = "/proc"), configurabile per i test. */
	const char *proc_root; // Radice di /proc (NULL = "/proc"), configurabile per i test.
	unsigned int samples_since_process_scan; // Campioni dall'ultima scansione dei processi.
	int process_scan_done; // Flag per indicare se la scansione dei processi e stata completata.

	/* Radice dei cgroup se la limitazione CPU e attiva, NULL altrimenti (anche in dry-run). */
	const char *cgroup_root; // Radice dei cgroup se la limitazione CPU e attiva, NULL altrimenti (anche in dry-run).
	/* Ultima percentuale scritta con successo in user.slice/cpu.max; -1 se nessuna. */
	int applied_limit_pct; // Ultima percentuale scritta con successo in user.slice/cpu.max; -1 se nessuna.	

	/* Sensore per lo stato CPU; NULL usa il predefinito delle soglie termiche. */
	const char *cpu_sensor_oid; // Sensore per lo stato CPU; NULL usa il predefinito delle soglie termiche.

	/* Stato gia segnalato nel log: evita righe ripetute a ogni campione. */
	int snmp_request_error_reported; // Flag per indicare se l'errore di richiesta SNMP e stato riportato.
	unsigned char snmp_sensor_error_reported[FUSION_SENSOR_COUNT]; // Flag per indicare se l'errore del sensore SNMP e stato riportato.
} monitor_t;

/* Numero di campioni SNMP falliti di fila oltre il quale si registra l'avviso. */
#define SNMP_FAILURE_ALERT_SAMPLES 5

/* Numero di campioni saltati di seguito oltre il quale il daemon si arresta. */
#define MAX_CONSECUTIVE_SAMPLE_FAILURES 10

/* Campioni consecutivi senza temperatura oltre i quali lo stato CPU e portato almeno a medio. */
#define SENSOR_MISSING_LIMIT_SAMPLES 30


#endif /* MONITOR_H */
