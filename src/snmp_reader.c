#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "snmp_reader.h"
#include "time_utils.h"

/**
 * Somma secondi interi a un istante monotono.
 * @param base Istante di partenza.
 * @param seconds Secondi da sommare.
 * @return Nuovo istante con i secondi aggiunti.
 */
static struct timespec add_seconds(struct timespec base, unsigned int seconds)
{
	base.tv_sec += (time_t)seconds;
	return base;
}

/**
 * Esegue una lettura SNMP senza tenere il mutex, poi la pubblica sotto mutex.
 * Gli allarmi si leggono solo quando e trascorso alarm_interval.
 * Usa la sessione SNMP: va chiamata da un solo thread alla volta.
 * @return 0 se la lettura e stata pubblicata, -1 se l'orologio monotono non
 *         e disponibile (resta valido lo snapshot precedente).
 */
static int read_and_publish(snmp_reader_t *reader)
{
	// scratch snapshot usato per la lettura senza bloccare il mutex
	snmp_snapshot_t *local = &reader->scratch;

	// Inizializza lo snapshot locale a zero prima di leggere i dati SNMP
	memset(&local->metrics, 0, sizeof(local->metrics));

	// Interroga i sensori tramite SNMP e aggiorna lo snapshot locale
	local->metrics_status = snmp_client_read_metrics(&local->metrics);

	// Legge l'ora corrente del sistema monotono
	if (clock_gettime(CLOCK_MONOTONIC, &local->metrics_time) != 0)
	{
		// Senza orologio la lettura non ha senso
		return -1;
	}


	// Calcola la differenza in secondi 
	// Se l'ora corrente e maggiore o uguale a next_alarm_poll, è ora di leggere gli allarmi.
	int metrics_time_ge_next_alarm_poll = seconds_between(&local->metrics_time, &reader->next_alarm_poll) >= 0;

	// Se allarm_polled == 0 allora la lettura non è mai stata eseguita
	int alarm_due = !reader->alarm_polled || metrics_time_ge_next_alarm_poll; 
	if (alarm_due) 
	{
		// Inizializza lo stato degli allarmi prima della lettura
		local->alarm_count = 0;
		local->alarm_error[0] = '\0';

		// Legge gli allarmi tramite SNMP
		local->alarm_status = snmp_client_read_alarms(
			local->alarms, SNMP_MAX_ACTIVE_ALARMS, &local->alarm_count,
			local->alarm_error, sizeof(local->alarm_error));

		// Aggiorna il prossimo intervallo di polling degli allarmi anche se la lettura fallisce
		reader->next_alarm_poll = add_seconds(local->metrics_time, reader->alarm_interval);

		// Segna che gli allarmi sono stati interrogati almeno una volta
		reader->alarm_polled = 1;
	}

	// Blocca il mutex
	pthread_mutex_lock(&reader->lock);

	// Copia i dati dallo snapshot locale a quello condiviso
	snmp_snapshot_t *shared = &reader->shared;
	shared->metrics = local->metrics;
	shared->metrics_status = local->metrics_status;
	shared->metrics_time = local->metrics_time;
	shared->metrics_seq++;
	if (alarm_due) 
	{
		// Copia i dati degli allarmi solo se è il momento di leggerli
		memcpy(shared->alarms, local->alarms,
		       local->alarm_count * sizeof(local->alarms[0]));
		shared->alarm_count = local->alarm_count;
		shared->alarm_status = local->alarm_status;
		memcpy(shared->alarm_error, local->alarm_error, sizeof(shared->alarm_error));
		shared->alarm_seq++;
	}

	// Sblocca il mutex dopo aver aggiornato lo snapshot condiviso
	pthread_mutex_unlock(&reader->lock);
	return 0;
}

/**
 * Ciclo principale del thread lettore SNMP.
 * Attende l'intervallo specificato e legge i dati SNMP e gli allarmi.
 * Il thread termina quando reader->stop diventa 1.
 * @param arg Puntatore alla struttura snmp_reader_t del thread.
 * @return Sempre NULL.
 */
static void *reader_main(void *arg)
{
	snmp_reader_t *reader = arg;

	pthread_mutex_lock(&reader->lock);
	for (;;) // While true
	{
		// scheduled_wake indica il momento in cui il thread deve svegliarsi per leggere i dati SNMP successivi

		struct timespec scheduled_wake = {0};
		scheduled_wake = add_seconds(reader->shared.metrics_time, reader->interval);
		while (!reader->stop) 
		{
			// Rilascia il mutex mentre "dorme" in attesa del prossimo intervallo di polling
			int wait_status = pthread_cond_timedwait(&reader->wake, &reader->lock, &scheduled_wake);
			if (wait_status == ETIMEDOUT) // Se è ora di leggere
			{
				break;
			}
			if (wait_status != 0)
			{
				/* Condvar in errore: il thread termina senza nuove letture. */
				reader->stop = 1;
				break;
			}
		}
		if (reader->stop)
		{
			break; // Esci dal for
		}


		pthread_mutex_unlock(&reader->lock);
		int published = read_and_publish(reader);
		if (published != 0) {
			/* Evita di interrogare la rete in ciclo se l'orologio non funziona. */
			struct timespec pause = {.tv_sec = (time_t)reader->interval};
			nanosleep(&pause, NULL);
		}
		pthread_mutex_lock(&reader->lock);
	}
	pthread_mutex_unlock(&reader->lock);
	return NULL;
}

/**
 * Esegue la prima lettura nel thread chiamante, cosi lo snapshot contiene
 * sempre nomi e unita dei sensori, poi avvia il thread lettore.
 * SIGINT e SIGTERM restano al thread principale.
 * @return 0 se l'avvio riesce, -1 in caso di errore.
 */
int initialize_snmp_reader(snmp_reader_t *reader, unsigned int interval, unsigned int alarm_interval)
{
	// Inizializza la struttura reader a zero prima di impostare gli intervalli
	memset(reader, 0, sizeof(*reader));

	// Interval serve a determinare ogni quanto tempo leggere i dati SNMP
	reader->interval = interval > 0 ? interval : 1;
	reader->alarm_interval = alarm_interval > 0 ? alarm_interval : 1;

	// Inizializza mutex 
	if (pthread_mutex_init(&reader->lock, NULL) != 0) {
		return -1;
	}

	// Inizializza gli attributi della condvar per usare l'orologio monotono
	pthread_condattr_t cond_attr;
	if (pthread_condattr_init(&cond_attr) != 0)
	{
		pthread_mutex_destroy(&reader->lock);
		return -1;
	}

	// Imposta l'orologio monotono, altrimenti userebbe l'orologio di sistema che può essere modificato dall'esterno
	if (pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC) != 0)
	{
		pthread_condattr_destroy(&cond_attr);
		pthread_mutex_destroy(&reader->lock);
		errno = EINVAL;
		return -1;
	}

	// Inizializza la condvar con gli attributi impostati
	int cond_status = pthread_cond_init(&reader->wake, &cond_attr);
	pthread_condattr_destroy(&cond_attr); // Gli attributi non servono più dopo l'inizializzazione della condvar
	if (cond_status != 0) {
		pthread_mutex_destroy(&reader->lock);
		return -1;
	}

	// Controlla l'orologio monotono all'avvio per avere un riferimento temporale iniziale
	if (clock_gettime(CLOCK_MONOTONIC, &reader->start_time) != 0) 
	{
		int saved_errno = errno;
		pthread_cond_destroy(&reader->wake);
		pthread_mutex_destroy(&reader->lock);
		errno = saved_errno;
		return -1;
	}

	// Esegue la prima lettura dei dati SNMP e li pubblica nello snapshot condiviso
	if (read_and_publish(reader) != 0) 
	{
		int saved_errno = errno;
		pthread_cond_destroy(&reader->wake);
		pthread_mutex_destroy(&reader->lock);
		errno = saved_errno;
		return -1;
	}

	// Blocca i segnali SIGINT e SIGTERM nel thread principale prima di creare il thread di lettura
	// I segnali bloccati sono ereditati dal thread creato, quindi il thread di lettura non riceverà SIGINT e SIGTERM
	sigset_t blocked, previous;
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGINT);
	sigaddset(&blocked, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &blocked, &previous);

	// Crea thread e fagli eseguire la funzione reader_main
	int create_status = pthread_create(&reader->thread, NULL, reader_main, reader);

	pthread_sigmask(SIG_SETMASK, &previous, NULL); // Ripristina la maschera dei segnali originale nel thread principale

	// Gestisce eventuali errori nella creazione del thread
	if (create_status != 0) 
	{
		pthread_cond_destroy(&reader->wake);
		pthread_mutex_destroy(&reader->lock);
		errno = create_status;
		return -1;
	}
	reader->running = 1;
	return 0;
}

/**
 * Ferma il thread di lettura SNMP e attende la sua terminazione.
 */
void snmp_reader_stop(snmp_reader_t *reader)
{
	// Se il reader non è in esecuzione, non c'è nulla da fermare
	if (!reader->running)
	{
		return;
	}
	// Blocca il mutex
	pthread_mutex_lock(&reader->lock);
	// Imposta il flag di stop e sveglia il thread di lettura
	reader->stop = 1;
	pthread_cond_signal(&reader->wake);
	pthread_mutex_unlock(&reader->lock);

	// Attende la terminazione del thread di lettura
	pthread_join(reader->thread, NULL);

	// Distrugge le primitive di sincronizzazione 
	pthread_cond_destroy(&reader->wake);
	pthread_mutex_destroy(&reader->lock);

	// Aggiorna lo stato di esecuzione del reader
	reader->running = 0;
}


/*
* Copia i valori delle metriche condivise dal reader SNMP.
* Avviene tutto sotto mutex
* @param reader Il reader SNMP da cui copiare le metriche.
* @param metrics Puntatore alla struttura in cui copiare le metriche.
* @param status Puntatore alla variabile in cui copiare lo stato delle metriche.
* @param seq Puntatore alla variabile in cui copiare il numero di sequenza delle metriche.
* @param read_time Puntatore alla variabile in cui copiare il timestamp della lettura.
*/
void snmp_reader_copy_metrics(snmp_reader_t *reader, fusion_module_metrics_t *metrics,
			      int *status, unsigned long *seq, struct timespec *read_time)
{
	pthread_mutex_lock(&reader->lock);
	*metrics = reader->shared.metrics;
	*status = reader->shared.metrics_status;
	*seq = reader->shared.metrics_seq;
	*read_time = reader->shared.metrics_time;
	pthread_mutex_unlock(&reader->lock);
}

/*
 * Copia gli allarmi attivi dal reader SNMP se ci sono nuovi allarmi.
 * Avviene tutto sotto mutex.
 * @param reader Il reader SNMP da cui copiare gli allarmi.
 * @param seq Puntatore alla variabile contenente l'ultimo numero di sequenza letto; verrà aggiornato se ci sono nuovi allarmi.
 * @param alarms Array in cui copiare gli allarmi.
 * @param count Puntatore alla variabile in cui copiare il numero di allarmi copiati.
 * @param status Puntatore alla variabile in cui copiare lo stato degli allarmi.
 * @param error Buffer in cui copiare eventuali messaggi di errore.
 * @param error_size Dimensione del buffer degli errori.
 * @return 1 se sono stati copiati nuovi allarmi, 0 altrimenti.
*/
int snmp_reader_copy_alarms_if_new(snmp_reader_t *reader, unsigned long *seq,
				   active_alarm_t *alarms, size_t *count, int *status,
				   char *error, size_t error_size)
{
	int copied = 0;
	pthread_mutex_lock(&reader->lock);
	const snmp_snapshot_t *shared = &reader->shared;
	// Se ci sono nuovi allarmi rispetto all'ultimo numero di sequenza letto
	if (shared->alarm_seq != 0 && shared->alarm_seq != *seq)
	{
		// Copia gli allarmi attivi nell'array fornito
		memcpy(alarms, shared->alarms, shared->alarm_count * sizeof(shared->alarms[0]));
		*count = shared->alarm_count;
		*status = shared->alarm_status;
		if (error_size > 0) {
			snprintf(error, error_size, "%s", shared->alarm_error);
		}
		*seq = shared->alarm_seq;
		copied = 1;
	}
	pthread_mutex_unlock(&reader->lock);
	return copied;
}

/*
 * Calcola l'età delle metriche in secondi rispetto al timestamp fornito.
 * Avviene tutto sotto mutex.
 * @param reader Il reader SNMP da cui leggere il timestamp delle metriche.
 * @param now Puntatore al timestamp corrente.
 * @return L'età delle metriche in secondi.
 */

double snmp_reader_age_seconds(snmp_reader_t *reader, const struct timespec *now)
{
	pthread_mutex_lock(&reader->lock);
	struct timespec reference = reader->shared.metrics_seq != 0 ?
		reader->shared.metrics_time : reader->start_time;
	pthread_mutex_unlock(&reader->lock);
	return seconds_between(&reference, now);
}
