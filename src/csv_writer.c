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
/* Scrittura del CSV                                                   */
/* ------------------------------------------------------------------ */

/**
 * Scrive un campo CSV tra virgolette, raddoppiando quelle presenti nel testo.
 * @param file File CSV aperto in scrittura.
 * @param text Testo del campo.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_csv_field(FILE *file, const char *text)
{
	int put_result = fputc('"', file);
	if (put_result == EOF) {
		return -1;
	}

	for (const char *p = text; *p != '\0'; p++) {
		if (*p == '"') {
			put_result = fputc('"', file);
			if (put_result == EOF) {
				return -1;
			}
		}
		put_result = fputc(*p, file);
		if (put_result == EOF) {
			return -1;
		}
	}

	put_result = fputc('"', file);
	return put_result == EOF ? -1 : 0;
}

/**
 * Scrive una riga CSV con data, origine, metrica, valore, unita ed errore.
 * @param file File CSV aperto in scrittura.
 * @param timestamp Data e ora del campione.
 * @param source Origine della metrica: sistema o SNMP.
 * @param metric Nome della metrica o OID del sensore.
 * @param value Valore formattato, oppure stringa vuota se non disponibile.
 * @param unit Unita di misura.
 * @param error Descrizione dell'errore, oppure stringa vuota.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_csv_row(FILE *file, const char *timestamp, const char *source,
			 const char *metric, const char *value, const char *unit,
			 const char *error)
{
	const char *fields[] = {timestamp, source, metric, value, unit, error};
	size_t field_count = sizeof(fields) / sizeof(fields[0]);

	for (size_t i = 0; i < field_count; i++) {
		if (i != 0) {
			int comma_result = fputc(',', file);
			if (comma_result == EOF) {
				return -1;
			}
		}
		int field_status = write_csv_field(file, fields[i]);
		if (field_status != 0) {
			return -1;
		}
	}

	int newline_result = fputc('\n', file);
	return newline_result == EOF ? -1 : 0;
}

/** Scrive una riga CSV il cui valore e un numero decimale. */
int write_decimal_row(FILE *csv, const char *timestamp, const char *source,
			     const char *metric, double value, const char *unit)
{
	char text[64];
	snprintf(text, sizeof(text), "%.6f", value);
	return write_csv_row(csv, timestamp, source, metric, text, unit, "");
}

/** Scrive una riga CSV il cui valore e un contatore intero. */
int write_count_row(FILE *csv, const char *timestamp, const char *metric,
			   size_t value)
{
	char text[64];
	snprintf(text, sizeof(text), "%zu", value);
	return write_csv_row(csv, timestamp, "system", metric, text, "count", "");
}

/**
 * Scrive nel CSV le due metriche locali: CPU e throughput I/O.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_system_rows(FILE *csv, const char *timestamp,
			     double cpu_percent, double io_mbps)
{
	int cpu_status = write_decimal_row(csv, timestamp, "system", "cpu_usage",
					   cpu_percent, "%");
	if (cpu_status != 0) {
		return -1;
	}
	return write_decimal_row(csv, timestamp, "system", "io_throughput", io_mbps, "MB/s");
}

/**
 * Scrive nel CSV una riga per ogni sensore SNMP e registra gli errori nel log.
 * Se l'intera richiesta SNMP e fallita, l'errore comune viene registrato una
 * sola volta invece che una volta per sensore.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_snmp_rows(FILE *csv, daemon_log_t *log, const char *timestamp,
			   const fusion_module_metrics_t *metrics, int snmp_status)
{
	if (snmp_status != 0) {
		int log_status = daemon_log_write(log, "ERRORE SNMP: %s",
						  metrics->sensors[0].error);
		if (log_status != 0) {
			return -1;
		}
	}

	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		const snmp_metric_t *metric = &metrics->sensors[i];
		int sensor_failed = metric->error[0] != '\0';

		if (sensor_failed && snmp_status == 0) {
			int log_status = daemon_log_write(log, "ERRORE SNMP %s: %s",
							  metric->oid, metric->error);
			if (log_status != 0) {
				return -1;
			}
		}

		char value_text[64] = "";
		if (!sensor_failed) {
			snprintf(value_text, sizeof(value_text), "%.6f", metric->value);
		}

		int row_status = write_csv_row(csv, timestamp, "snmp", metric->oid,
					       value_text, metric->unit, metric->error);
		if (row_status != 0) {
			return -1;
		}
	}
	return 0;
}

/**
 * Scrive nel CSV il numero di allarmi attivi per ogni gravita.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_alarm_count_rows(FILE *csv, const char *timestamp,
				  const alarm_counts_t *alarms)
{
	int critical_status = write_count_row(csv, timestamp, "alarms_critical",
					      alarms->critical);
	if (critical_status != 0) {
		return -1;
	}
	int major_status = write_count_row(csv, timestamp, "alarms_major", alarms->major);
	if (major_status != 0) {
		return -1;
	}
	return write_count_row(csv, timestamp, "alarms_minor", alarms->minor);
}

/**
 * Salva nel CSV le metriche di un ciclo e registra gli eventuali errori SNMP.
 * @param csv File CSV aperto in scrittura.
 * @param log Log in cui registrare gli errori.
 * @param timestamp Data e ora associate al ciclo.
 * @param cpu_percent Utilizzo della CPU in percentuale.
 * @param io_mbps Velocita di lettura e scrittura dei dischi in MB/s.
 * @param metrics Letture ed eventuali errori dei sensori SNMP.
 * @param alarms Numero di allarmi attivi per gravita.
 * @param snmp_status Esito della richiesta SNMP; 0 indica successo.
 * @return 0 se il salvataggio riesce, -1 in caso di errore di scrittura.
 */
int write_cycle_results(FILE *csv, daemon_log_t *log, const char *timestamp,
			       double cpu_percent, double io_mbps,
			       const fusion_module_metrics_t *metrics,
			       const alarm_counts_t *alarms,
			       int snmp_status)
{
	int system_status = write_system_rows(csv, timestamp, cpu_percent, io_mbps);
	if (system_status != 0) {
		return -1;
	}
	int snmp_rows_status = write_snmp_rows(csv, log, timestamp, metrics, snmp_status);
	if (snmp_rows_status != 0) {
		return -1;
	}
	int count_status = write_alarm_count_rows(csv, timestamp, alarms);
	if (count_status != 0) {
		return -1;
	}
	int flush_status = fflush(csv);
	return flush_status == 0 ? 0 : -1;
}

/**
 * Crea o tronca un file di output con gli stessi permessi del log (0600) e
 * FD_CLOEXEC, cosi non viene ereditato dai processi avviati con exec.
 * @return Stream aperto in scrittura, oppure NULL con errno impostato.
 */
FILE *open_output_file(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		return NULL;
	}
	FILE *file = fdopen(fd, "w");
	if (file == NULL) {
		int saved_errno = errno;
		close(fd);
		errno = saved_errno;
	}
	return file;
}

/**
 * Scrive l'intestazione del CSV e la rende subito visibile su disco.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver stampato l'errore.
 */
int write_csv_header(FILE *csv)
{
	int header_result = fputs(CSV_HEADER, csv);
	int header_flush = header_result == EOF ? EOF : fflush(csv);
	if (header_result == EOF || header_flush != 0) {
		perror("Scrittura intestazione CSV");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

