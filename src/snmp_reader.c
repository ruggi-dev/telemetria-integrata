#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

#include "snmp_reader.h"
#include "time_utils.h"

/**
 * Somma secondi interi a un istante monotono.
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
 */
static void read_and_publish(snmp_reader_t *reader)
{
	snmp_snapshot_t *local = &reader->scratch;

	memset(&local->metrics, 0, sizeof(local->metrics));
	local->metrics_status = snmp_client_read_metrics(&local->metrics);
	clock_gettime(CLOCK_MONOTONIC, &local->metrics_time);

	int alarm_due = !reader->alarm_polled ||
		seconds_between(&reader->next_alarm_poll, &local->metrics_time) >= 0;
	if (alarm_due) {
		local->alarm_count = 0;
		local->alarm_error[0] = '\0';
		local->alarm_status = snmp_client_read_alarms(
			local->alarms, SNMP_MAX_ACTIVE_ALARMS, &local->alarm_count,
			local->alarm_error, sizeof(local->alarm_error));
		reader->next_alarm_poll = add_seconds(local->metrics_time, reader->alarm_interval);
		reader->alarm_polled = 1;
	}

	pthread_mutex_lock(&reader->lock);
	snmp_snapshot_t *shared = &reader->shared;
	shared->metrics = local->metrics;
	shared->metrics_status = local->metrics_status;
	shared->metrics_time = local->metrics_time;
	shared->metrics_seq++;
	if (alarm_due) {
		memcpy(shared->alarms, local->alarms,
		       local->alarm_count * sizeof(local->alarms[0]));
		shared->alarm_count = local->alarm_count;
		shared->alarm_status = local->alarm_status;
		memcpy(shared->alarm_error, local->alarm_error, sizeof(shared->alarm_error));
		shared->alarm_seq++;
	}
	pthread_mutex_unlock(&reader->lock);
}

/**
 * Ciclo del thread: attende l'intervallo (o l'arresto) e poi legge.
 * Se una lettura dura piu dell'intervallo, la successiva parte subito.
 */
static void *reader_main(void *arg)
{
	snmp_reader_t *reader = arg;

	pthread_mutex_lock(&reader->lock);
	for (;;) {
		struct timespec wake_at = add_seconds(reader->shared.metrics_time, reader->interval);
		while (!reader->stop) {
			int wait_status = pthread_cond_timedwait(&reader->wake, &reader->lock, &wake_at);
			if (wait_status == ETIMEDOUT) {
				break;
			}
		}
		if (reader->stop) {
			break;
		}
		pthread_mutex_unlock(&reader->lock);
		read_and_publish(reader);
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
int snmp_reader_start(snmp_reader_t *reader, unsigned int interval, unsigned int alarm_interval)
{
	memset(reader, 0, sizeof(*reader));
	reader->interval = interval > 0 ? interval : 1;
	reader->alarm_interval = alarm_interval > 0 ? alarm_interval : 1;

	if (pthread_mutex_init(&reader->lock, NULL) != 0) {
		return -1;
	}
	pthread_condattr_t cond_attr;
	if (pthread_condattr_init(&cond_attr) != 0) {
		pthread_mutex_destroy(&reader->lock);
		return -1;
	}
	pthread_condattr_setclock(&cond_attr, CLOCK_MONOTONIC);
	int cond_status = pthread_cond_init(&reader->wake, &cond_attr);
	pthread_condattr_destroy(&cond_attr);
	if (cond_status != 0) {
		pthread_mutex_destroy(&reader->lock);
		return -1;
	}
	clock_gettime(CLOCK_MONOTONIC, &reader->start_time);

	read_and_publish(reader);

	sigset_t blocked, previous;
	sigemptyset(&blocked);
	sigaddset(&blocked, SIGINT);
	sigaddset(&blocked, SIGTERM);
	pthread_sigmask(SIG_BLOCK, &blocked, &previous);
	int create_status = pthread_create(&reader->thread, NULL, reader_main, reader);
	pthread_sigmask(SIG_SETMASK, &previous, NULL);
	if (create_status != 0) {
		pthread_cond_destroy(&reader->wake);
		pthread_mutex_destroy(&reader->lock);
		errno = create_status;
		return -1;
	}
	reader->running = 1;
	return 0;
}

/**
 * Ferma il thread e attende la fine della lettura in corso.
 * Va chiamata prima di snmp_client_close.
 */
void snmp_reader_stop(snmp_reader_t *reader)
{
	if (!reader->running) {
		return;
	}
	pthread_mutex_lock(&reader->lock);
	reader->stop = 1;
	pthread_cond_signal(&reader->wake);
	pthread_mutex_unlock(&reader->lock);
	pthread_join(reader->thread, NULL);
	pthread_cond_destroy(&reader->wake);
	pthread_mutex_destroy(&reader->lock);
	reader->running = 0;
}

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

int snmp_reader_copy_alarms_if_new(snmp_reader_t *reader, unsigned long *seq,
				   active_alarm_t *alarms, size_t *count, int *status,
				   char *error, size_t error_size)
{
	int copied = 0;
	pthread_mutex_lock(&reader->lock);
	const snmp_snapshot_t *shared = &reader->shared;
	if (shared->alarm_seq != 0 && shared->alarm_seq != *seq) {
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

double snmp_reader_age_seconds(snmp_reader_t *reader, const struct timespec *now)
{
	pthread_mutex_lock(&reader->lock);
	struct timespec reference = reader->shared.metrics_seq != 0 ?
		reader->shared.metrics_time : reader->start_time;
	pthread_mutex_unlock(&reader->lock);
	return seconds_between(&reference, now);
}
