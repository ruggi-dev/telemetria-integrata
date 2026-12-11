#ifndef ALARMS_H
#define ALARMS_H

#include <stdio.h>
#include <time.h>
#include "daemon_log.h"
#include "snmp_metrics.h"

#define ALARM_POLL_SECONDS 3
typedef struct {
	size_t critical;
	size_t major;
	size_t minor;
} alarm_counts_t;

/* Allarmi attivi all'ultima lettura e istante in cui sono stati letti. */
typedef struct {
	active_alarm_t alarms[SNMP_MAX_ACTIVE_ALARMS];
	size_t count;
	struct timespec last_poll;
	int polled_once;
	/* Letture allarmi fallite di seguito; oltre ALARM_STALE_POLLS l'elenco non e affidabile. */
	unsigned int failed_polls;
} alarm_tracker_t;

/* Letture allarmi fallite consecutive dopo le quali l'elenco e considerato scaduto. */
#define ALARM_STALE_POLLS 3

const char *alarm_level_name(int level);
const char *alarm_start_text(const active_alarm_t *alarm);
int write_alarm_event(FILE *file, const char *timestamp, const char *event, const active_alarm_t *alarm);
int write_alarm_history_row(FILE *csv, const char *timestamp, const char *event, const active_alarm_t *alarm);
int find_alarm_index(const active_alarm_t *alarms, size_t count, const active_alarm_t *wanted);
int record_alarm_event(FILE *csv, FILE *events, daemon_log_t *log, const char *timestamp, const char *event, const active_alarm_t *alarm);
int record_alarm_changes(FILE *csv, FILE *events, daemon_log_t *log, const char *timestamp, const active_alarm_t *previous, size_t previous_count, const active_alarm_t *current, size_t current_count);
alarm_counts_t count_alarm_levels(const active_alarm_t *alarms, size_t count);

#endif /* ALARMS_H */
