#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "daemon_log.h"
#include "metrics.h"
#include "snmp_metrics.h"
#include "telegram_control.h"
#include "fusion_thresholds.h"
#include "signals.h"
#include "time_utils.h"
#include "alarms.h"
#include "monitor.h"
#include "csv_writer.h"
#include "cpu_throttle.h"
#include "sampling.h"
#include "options.h"
#include "startup.h"
#include "telegram_launcher.h"

/* ------------------------------------------------------------------ */
/* Tempo                                                               */
/* ------------------------------------------------------------------ */

/**
 * Formatta la data e l'ora locali correnti con precisione al millisecondo.
 * @param buffer Destinazione della stringa.
 * @param size Dimensione disponibile in byte.
 * @return 0 se la formattazione riesce, -1 in caso di errore.
 */
int get_current_timestamp(char *buffer, size_t size)
{
	struct timespec now;
	struct tm local;
	char date[32];

	int clock_status = clock_gettime(CLOCK_REALTIME, &now);
	if (clock_status != 0) {
		return -1;
	}
	struct tm *local_result = localtime_r(&now.tv_sec, &local);
	if (local_result == NULL) {
		return -1;
	}
	size_t date_length = strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local);
	if (date_length == 0) {
		return -1;
	}

	int written = snprintf(buffer, size, "%s.%03ld", date, now.tv_nsec / 1000000L);
	if (written < 0 || (size_t)written >= size) {
		errno = ENOSPC;
		return -1;
	}

	return 0;
}

/**
 * Calcola l'intervallo in secondi tra due istanti dello stesso orologio.
 * @param start Istante iniziale.
 * @param end Istante finale.
 * @return Intervallo in secondi, comprese le frazioni.
 */
double seconds_between(const struct timespec *start,
			      const struct timespec *end)
{
	return (double)(end->tv_sec - start->tv_sec) +
		(double)(end->tv_nsec - start->tv_nsec) / 1000000000.0;
}

/**
 * Attende la scadenza del prossimo campione oppure una richiesta di arresto.
 * @param deadline Scadenza assoluta sull'orologio monotono.
 * @return 0 se l'attesa termina normalmente o per arresto, -1 per altri errori.
 */
int wait_for_deadline(const struct timespec *deadline)
{
	
	int wait_status;

	do
	{
		// aspetta fino alla scadenza o fino a quando non viene interrotto
		wait_status = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, deadline, NULL);
	} while (wait_status == EINTR && !stopping);

	if (wait_status == EINTR && stopping)
	{
		return 0;
	}
	if (wait_status != 0)
	{
		errno = wait_status;
		return -1;
	}
	return 0;
}

/**
 * Avanza la scadenza, saltando gli intervalli persi durante un ciclo lento.
 * @param deadline Scadenza da aggiornare sull'orologio monotono.
 * @param interval Intervallo nominale tra i campioni in secondi.
 * @param now Istante al termine del ciclo.
 * @param skipped Se non NULL, riceve il numero di scadenze saltate.
 * @return 0 se la scadenza e valida, -1 in caso di overflow.
 */
int advance_deadline(struct timespec *deadline, unsigned int interval,
			    const struct timespec *now, unsigned long *skipped)
{
	unsigned long skipped_count = 0;
	if (skipped != NULL) {
		*skipped = 0;
	}

	// Avanza la scadenza di un intervallo nominale.
	int overflow = __builtin_add_overflow(deadline->tv_sec, interval,
					      &deadline->tv_sec);
	if (overflow) {
		return -1;
	}

	// Calcola il ritardo rispetto all'istante corrente.
	double delay = seconds_between(deadline, now);
	while (delay >= interval) {
		overflow = __builtin_add_overflow(deadline->tv_sec, interval,
						  &deadline->tv_sec);
		if (overflow) {
			return -1;
		}
		skipped_count++;
		delay = seconds_between(deadline, now);
	}
	if (skipped != NULL) {
		*skipped = skipped_count;
	}
	return 0;
}

