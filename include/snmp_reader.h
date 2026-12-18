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
	fusion_module_metrics_t metrics; // Metriche SNMP lette dal thread lettore
	int metrics_status; // Stato della lettura delle metriche
	unsigned long metrics_seq; // Sequenza della lettura delle metriche
	struct timespec metrics_time; // Ora della lettura delle metriche

	active_alarm_t alarms[SNMP_MAX_ACTIVE_ALARMS]; // Allarmi attivi letti dal thread lettore
	size_t alarm_count; // Numero di allarmi attivi
	int alarm_status; // Stato della lettura degli allarmi
	char alarm_error[SNMP_METRIC_ERROR_SIZE]; // Messaggio di errore della lettura degli allarmi
	unsigned long alarm_seq; // Sequenza della lettura degli allarmi
} snmp_snapshot_t;

/*
 * Thread che possiede la sessione SNMP: legge metriche e allarmi con il proprio
 * ritmo e pubblica lo snapshot. La sessione non e thread-safe, quindi mentre il
 * lettore e attivo nessun altro thread deve chiamare snmp_client_*.
 */
typedef struct {
	pthread_t thread;// Thread che esegue la lettura SNMP in background
	pthread_mutex_t lock; // Mutex per proteggere l'accesso allo snapshot condiviso
	pthread_cond_t wake;  // Condvar per svegliare il thread lettore
	int running;          // Flag che indica se il thread e in esecuzione
	unsigned int interval;       // Intervallo di lettura delle metriche in secondi
	unsigned int alarm_interval; // Intervallo di lettura degli allarmi in secondi
	struct timespec start_time;  // Tempo di avvio del lettore
	snmp_snapshot_t shared;      // Snapshot condiviso tra thread
	int stop;             // Flag per richiedere l'arresto del thread

	/* Stato usato solo da chi legge (avvio, poi il thread): non protetto dal mutex. */
	struct timespec next_alarm_poll; // Prossimo momento in cui interrogare gli allarmi
	int alarm_polled;               // Flag che indica se gli allarmi sono stati interrogati almeno una volta
	snmp_snapshot_t scratch;       // Snapshot temporaneo usato per la lettura senza bloccare il mutex
} snmp_reader_t;

int initialize_snmp_reader(snmp_reader_t *reader, unsigned int interval, unsigned int alarm_interval);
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
