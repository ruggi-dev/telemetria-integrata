#ifndef SNMP_READER_H
#define SNMP_READER_H

#include <pthread.h>
#include <stddef.h>
#include <time.h>

#include "snmp_metrics.h"

/* Eta oltre la quale i dati SNMP pubblicati sono considerati non aggiornati, in secondi. */
#define SNMP_READER_STALE_SECONDS 5.0

/* Ultimi dati letti dal thread lettore, protetti dal mutex del lettore. */
typedef struct {
	fusion_module_metrics_t metrics;
	int metrics_status;
	unsigned long metrics_seq;
	struct timespec metrics_time;

	active_alarm_t alarms[SNMP_MAX_ACTIVE_ALARMS];
	size_t alarm_count;
	int alarm_status;
	char alarm_error[SNMP_METRIC_ERROR_SIZE];
	unsigned long alarm_seq;
} snmp_snapshot_t;

/*
 * Thread che possiede la sessione SNMP: legge metriche e allarmi con il proprio
 * ritmo e pubblica lo snapshot. La sessione non e thread-safe, quindi mentre il
 * lettore e attivo nessun altro thread deve chiamare snmp_client_*.
 */
typedef struct {
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t wake;
	int running;
	int stop;
	unsigned int interval;
	unsigned int alarm_interval;
	struct timespec start_time;
	snmp_snapshot_t shared;

	/* Stato usato solo da chi legge (avvio, poi il thread): non protetto dal mutex. */
	struct timespec next_alarm_poll;
	int alarm_polled;
	snmp_snapshot_t scratch;
} snmp_reader_t;

int snmp_reader_start(snmp_reader_t *reader, unsigned int interval, unsigned int alarm_interval);
void snmp_reader_stop(snmp_reader_t *reader);

/* Copia le metriche; *seq resta 0 finche non c'e una lettura completata. */
void snmp_reader_copy_metrics(snmp_reader_t *reader, fusion_module_metrics_t *metrics,
			      int *status, unsigned long *seq, struct timespec *read_time);

/* Copia gli allarmi solo se la sequenza e diversa da *seq; restituisce 1 se ha copiato. */
int snmp_reader_copy_alarms_if_new(snmp_reader_t *reader, unsigned long *seq,
				   active_alarm_t *alarms, size_t *count, int *status,
				   char *error, size_t error_size);

/* Secondi trascorsi dall'ultima lettura metriche (o dall'avvio se non ce ne sono). */
double snmp_reader_age_seconds(snmp_reader_t *reader, const struct timespec *now);

#endif /* SNMP_READER_H */
