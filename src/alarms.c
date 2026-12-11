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
/* Eventi degli allarmi                                                */
/* ------------------------------------------------------------------ */

const char *alarm_level_name(int level)
{
	switch (level) {
	case 1:
		return "Critical";
	case 2:
		return "Major";
	case 3:
		return "Minor";
	default:
		return "Warning";
	}
}

/** Ora di inizio dell'allarme, oppure un testo se l'ECC800 non l'ha fornita. */
const char *alarm_start_text(const active_alarm_t *alarm)
{
	return alarm->time[0] != '\0' ? alarm->time : "non disponibile";
}

/**
 * Aggiunge una riga leggibile al log eventi degli allarmi.
 * @param event "NUOVO" oppure "RIENTRATO".
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_alarm_event(FILE *file, const char *timestamp, const char *event,
			     const active_alarm_t *alarm)
{
	int written;
	int is_return = strcmp(event, "RIENTRATO") == 0;

	if (is_return) {
		written = fprintf(file,
				  "Inizio ECC800: %s | %s | %s | #%lu | %s | posizione %lu | Rientro rilevato: %s\n",
				  alarm_start_text(alarm), event, alarm_level_name(alarm->level),
				  alarm->index, alarm->text, alarm->position, timestamp);
	} else {
		written = fprintf(file,
				  "Inizio ECC800: %s | %s | %s | #%lu | %s | posizione %lu\n",
				  alarm_start_text(alarm), event, alarm_level_name(alarm->level),
				  alarm->index, alarm->text, alarm->position);
	}

	if (written < 0) {
		return -1;
	}
	int flush_status = fflush(file);
	if (flush_status != 0) {
		return -1;
	}
	return 0;
}

/**
 * Aggiunge al CSV la riga di un evento allarme.
 * Il timestamp e sempre l'ora in cui il daemon ha rilevato l'evento; l'ora di
 * inizio comunicata dall'ECC800 resta nella descrizione.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int write_alarm_history_row(FILE *csv, const char *timestamp,
				   const char *event, const active_alarm_t *alarm)
{
	char description[SNMP_ALARM_TEXT_SIZE + SNMP_ALARM_TIME_SIZE + 128];
	int length = snprintf(description, sizeof(description),
			      "#%lu | %s | %s | posizione %lu | ora ECC800: %s",
			      alarm->index, alarm_level_name(alarm->level), alarm->text,
			      alarm->position, alarm_start_text(alarm));
	int description_too_long = length < 0 || (size_t)length >= sizeof(description);
	if (description_too_long) {
		return -1;
	}

	/* Ora del rilevamento, per mantenere il CSV in ordine cronologico. */
	return write_csv_row(csv, timestamp, "alarm", event, description, "", "");
}

/**
 * Cerca lo stesso allarme: indice, testo e ora di inizio devono coincidere,
 * cosi un indice riutilizzato da un altro allarme viene visto come cambio.
 * @return Posizione nell'array, oppure -1 se non presente.
 */
int find_alarm_index(const active_alarm_t *alarms, size_t count,
			    const active_alarm_t *wanted)
{
	for (size_t i = 0; i < count; i++) {
		int same = alarms[i].index == wanted->index &&
			strcmp(alarms[i].text, wanted->text) == 0 &&
			strcmp(alarms[i].time, wanted->time) == 0;
		if (same) {
			return (int)i;
		}
	}
	return -1;
}

/**
 * Registra un singolo evento allarme nel CSV, nel log eventi (se presente) e
 * nel log del daemon.
 * @param event "NUOVO" oppure "RIENTRATO".
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int record_alarm_event(FILE *csv, FILE *events, daemon_log_t *log,
			      const char *timestamp, const char *event,
			      const active_alarm_t *alarm)
{
	int history_status = write_alarm_history_row(csv, timestamp, event, alarm);
	if (history_status != 0) {
		return -1;
	}
	if (events != NULL) {
		int event_status = write_alarm_event(events, timestamp, event, alarm);
		if (event_status != 0) {
			return -1;
		}
	}

	int is_new = strcmp(event, "NUOVO") == 0;
	if (is_new) {
		return daemon_log_write(log, "NUOVO ALLARME #%lu: %s (livello %d)",
					alarm->index, alarm->text, alarm->level);
	}
	return daemon_log_write(log, "ALLARME RIENTRATO #%lu: %s",
				alarm->index, alarm->text);
}

/**
 * Confronta gli allarmi precedenti con quelli correnti e registra le differenze.
 * Un allarme presente solo ora e NUOVO; uno presente solo prima e RIENTRATO.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
int record_alarm_changes(FILE *csv, FILE *events, daemon_log_t *log,
				const char *timestamp,
				const active_alarm_t *previous, size_t previous_count,
				const active_alarm_t *current, size_t current_count)
{
	for (size_t i = 0; i < current_count; i++) {
		int was_active = find_alarm_index(previous, previous_count,
						  &current[i]) >= 0;
		if (was_active) {
			continue;
		}
		int event_status = record_alarm_event(csv, events, log, timestamp, "NUOVO",
						      &current[i]);
		if (event_status != 0) {
			return -1;
		}
	}

	for (size_t i = 0; i < previous_count; i++) {
		int still_active = find_alarm_index(current, current_count,
						    &previous[i]) >= 0;
		if (still_active) {
			continue;
		}
		int event_status = record_alarm_event(csv, events, log, timestamp,
						      "RIENTRATO", &previous[i]);
		if (event_status != 0) {
			return -1;
		}
	}
	return 0;
}

/** Conta gli allarmi attivi per gravita; i Warning non sono conteggiati. */
alarm_counts_t count_alarm_levels(const active_alarm_t *alarms, size_t count)
{
	alarm_counts_t counts = {0};
	for (size_t i = 0; i < count; i++) {
		if (alarms[i].level == 1) {
			counts.critical++;
		} else if (alarms[i].level == 2) {
			counts.major++;
		} else if (alarms[i].level == 3) {
			counts.minor++;
		}
	}
	return counts;
}

