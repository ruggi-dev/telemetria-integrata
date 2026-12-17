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
	FILE *csv;
	FILE *events;
	daemon_log_t *log;
	unsigned int interval;
	unsigned int duration;

	cpu_times_t previous_cpu;
	io_stats_t previous_io;
	struct timespec previous_time;

	struct timespec deadline;
	struct timespec finish;

	alarm_tracker_t alarm_tracker;

	cpu_limit_state_t cpu_state;
	/* Vero dopo il primo calcolo dello stato CPU della raccolta. */
	int cpu_state_reported;

	/* Campioni consecutivi saltati per errori locali; azzerato a ogni campione valido. */
	unsigned int consecutive_failures;

	/* Ultimo esito di temperature_alarm_is_active, per loggare solo i cambi. */
	int temperature_alarm_reported;

	/* Campioni consecutivi senza temperatura del sensore; azzerato quando torna valida. */
	unsigned int sensor_missing_samples;

	/* Letture SNMP fallite di fila; azzerato al primo successo. */
	unsigned int snmp_failed_samples;
	/* Vero dopo l'avviso di centralina non raggiungibile, fino al ritorno della risposta. */
	int snmp_alert_reported;

	/* Thread lettore SNMP; NULL per leggere in modo sincrono nel ciclo. */
	snmp_reader_t *reader;
	/* Ultime sequenze dello snapshot gia elaborate. */
	unsigned long reader_metrics_seq;
	unsigned long reader_alarm_seq;
	/* Vero dopo l'avviso di dati SNMP non aggiornati, fino al ritorno di dati recenti. */
	int snmp_stale_reported;

	/* Whitelist per la classificazione dei processi; NULL se disattivata. */
	const process_whitelist_t *whitelist;
	/* Radice di /proc (NULL = "/proc"), configurabile per i test. */
	const char *proc_root;
	unsigned int samples_since_process_scan;
	int process_scan_done;

	/* Radice dei cgroup se la limitazione CPU e attiva, NULL altrimenti (anche in dry-run). */
	const char *cgroup_root;
	/* Ultima percentuale scritta con successo in user.slice/cpu.max; -1 se nessuna. */
	int applied_limit_pct;

	/* Sensore per lo stato CPU; NULL usa il predefinito delle soglie termiche. */
	const char *cpu_sensor_oid;
} monitor_t;

/* Numero di campioni SNMP falliti di fila oltre il quale si registra l'avviso. */
#define SNMP_FAILURE_ALERT_SAMPLES 5

/* Numero di campioni saltati di seguito oltre il quale il daemon si arresta. */
#define MAX_CONSECUTIVE_SAMPLE_FAILURES 10

/* Campioni consecutivi senza temperatura oltre i quali lo stato CPU e portato almeno a medio. */
#define SENSOR_MISSING_LIMIT_SAMPLES 30


#endif /* MONITOR_H */
