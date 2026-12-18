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

int metrics_get_sensor_value(const fusion_module_metrics_t *metrics,
                             const char *sensor_oid,
                             double *value)
{
    for (int i = 0; i < FUSION_SENSOR_COUNT; i++)
    {
        int confronto = strcmp(metrics->sensors[i].oid, sensor_oid);
        if (confronto == 0)
        {
            if (metrics->sensors[i].error[0] != '\0')
            {
                return -1;
            }

            *value = metrics->sensors[i].value;
            return 0;
        }
    }

    return -1;
}

/** Vero se sensor_oid e uno dei sensori configurati in FUSION_SENSORS. */
int cpu_limit_sensor_valid(const char *sensor_oid)
{
	if (sensor_oid == NULL || sensor_oid[0] == '\0')
	{
		return 0;
	}
#define SENSOR_IS(name, unit, divisor, type) \
	if (strcmp(name, sensor_oid) == 0) return 1;
	FUSION_SENSORS(SENSOR_IS)
#undef SENSOR_IS
	return 0;
}

/** Vero se needle compare in haystack senza distinguere maiuscole e minuscole. */
int contains_ignore_case(const char *haystack, const char *needle)
{
	size_t needle_length = strlen(needle);
	for (const char *start = haystack; *start != '\0'; start++) {
		size_t i = 0;
		while (i < needle_length && start[i] != '\0' &&
		       tolower((unsigned char)start[i]) == tolower((unsigned char)needle[i])) {
			i++;
		}
		if (i == needle_length) {
			return 1;
		}
	}
	return needle_length == 0;
}

/**
 * Restituisce 1 se e attivo almeno un allarme di temperatura, 0 altrimenti.
 * Un elenco scaduto (troppe letture fallite) non attiva il throttling: resta
 * valida la sola regolazione sulla temperatura del sensore.
 * Il log viene scritto solo quando l'esito cambia.
 */
int temperature_alarm_is_active(monitor_t *monitor)
{
	const alarm_tracker_t *tracker = &monitor->alarm_tracker;
	const char *found_text = NULL;

	if (tracker->failed_polls < ALARM_STALE_POLLS) {
		for (size_t i = 0; i < tracker->count; i++) {
			if (contains_ignore_case(tracker->alarms[i].text, "temperature")) {
				found_text = tracker->alarms[i].text;
				break;
			}
		}
	}

	int active = found_text != NULL;
	if (active != monitor->temperature_alarm_reported) {
		if (active) {
			daemon_log_write(monitor->log, "Allarme di temperatura attivo: %s", found_text);
		} else {
			daemon_log_write(monitor->log, "Nessun allarme di temperatura attivo.");
		}
		monitor->temperature_alarm_reported = active;
	}
	return active;
}

/**
 * Conta un campione senza temperatura. Oltre SENSOR_MISSING_LIMIT_SAMPLES lo
 * stato CPU viene portato almeno a medio (sotto medio: normale, leggera o
 * sconosciuta). Uno stato gia medio o alto non viene abbassato.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se il log non e scrivibile.
 */
int enforce_missing_sensor_policy(monitor_t *monitor)
{
	if (monitor->sensor_missing_samples < UINT_MAX)
	{
		monitor->sensor_missing_samples++;
	}
	if (monitor->sensor_missing_samples < SENSOR_MISSING_LIMIT_SAMPLES)
	{
		return EXIT_SUCCESS;
	}
	if (monitor->cpu_state >= CPU_LIMIT_MEDIUM)
	{
		return EXIT_SUCCESS;
	}

	monitor->cpu_state = CPU_LIMIT_MEDIUM;
	int log_status = daemon_log_write(monitor->log,
					  "Sensore temperatura assente da %u campioni: stato CPU portato a medio.",
					  monitor->sensor_missing_samples);
	if (log_status != 0)
	{
		fprintf(stderr, "Errore scrittura log sensore temperatura.\n");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

int choose_cpu_state (monitor_t *monitor,
							const fusion_module_metrics_t *metrics,
							const char *timestamp)
{
	const cpu_limit_thresholds_t thresholds = CPU_LIMIT_TEMPERATURE_THRESHOLDS_INITIALIZER;
	const char *sensor_oid = monitor->cpu_sensor_oid != NULL ?
		monitor->cpu_sensor_oid : thresholds.sensor_oid;
	int valid_state = monitor->cpu_state >= CPU_LIMIT_UNKNOWN && monitor->cpu_state <= CPU_LIMIT_HIGH;
	if (!valid_state)
	{
		return report_error(monitor->log, "Stato di limitazione CPU non valido.",
				    "ERRORE: stato di limitazione CPU non valido");
	}

	double sensor_value;
	int sensor_status = metrics_get_sensor_value(metrics, sensor_oid, &sensor_value);
		if (sensor_status == 0)
		{
			monitor->sensor_missing_samples = 0;
			if (monitor->sensor_missing_reported)
			{
				monitor->sensor_missing_reported = 0;
				if (daemon_log_write(monitor->log,
						     "Sensore %s di nuovo disponibile.",
						     sensor_oid) != 0)
				{
					fprintf(stderr, "Errore scrittura log sensore temperatura.\n");
					return EXIT_FAILURE;
				}
			}
		}
		else if (enforce_missing_sensor_policy(monitor) != EXIT_SUCCESS)
		{
			return EXIT_FAILURE;
		}
	if (sensor_status != 0)
	{
		if (!monitor->sensor_missing_reported)
		{
			monitor->sensor_missing_reported = 1;
			int log_status = daemon_log_write(monitor->log,
							  "Sensore %s non disponibile al campione %s; "
							  "stato CPU invariato.",
							  sensor_oid, timestamp);
			if (log_status != 0)
			{
				fprintf(stderr, "Errore scrittura log sensore temperatura.\n");
				return EXIT_FAILURE;
			}
		}
		return EXIT_SUCCESS;
	}

	if (monitor->cpu_state == CPU_LIMIT_UNKNOWN)
	{
		monitor->cpu_state = CPU_LIMIT_NORMAL;
	}

	cpu_limit_state_t initial_state = monitor->cpu_state;

	int cpu_state_has_changed = 1;
	while (cpu_state_has_changed)
	{
		cpu_limit_state_t previous_state = monitor->cpu_state;
		switch (monitor->cpu_state)
		{
		case CPU_LIMIT_NORMAL:
			if (sensor_value >= thresholds.light.enter)
			{
				monitor->cpu_state = CPU_LIMIT_LIGHT;
			}
			break;
		case CPU_LIMIT_LIGHT:
			if (sensor_value >= thresholds.medium.enter)
			{
				monitor->cpu_state = CPU_LIMIT_MEDIUM;
			}
			else if (sensor_value <= thresholds.light.exit)
			{
				monitor->cpu_state = CPU_LIMIT_NORMAL;
			}
			break;
		case CPU_LIMIT_MEDIUM:
			if (sensor_value >= thresholds.high.enter)
			{
				monitor->cpu_state = CPU_LIMIT_HIGH;
			}
			else if (sensor_value <= thresholds.medium.exit)
			{
				monitor->cpu_state = CPU_LIMIT_LIGHT;
			}
			break;
		case CPU_LIMIT_HIGH:
			if (sensor_value <= thresholds.high.exit)
			{
				monitor->cpu_state = CPU_LIMIT_MEDIUM;
			}
			break;
		default:
			return report_error(monitor->log, "Stato di limitazione CPU non valido.",
					    "ERRORE: stato di limitazione CPU non valido");
		}
		cpu_state_has_changed = monitor->cpu_state != previous_state;
	}

	/*
		LOGICA DELL'OVERRIDE ALLARMI
		Durante un allarme:
		Se lo stato era gia alto prima che la temperatura venisse valutata ma la temperatura
		fa scendere lo stato sotto a alto allora mantieni alto
	    Se la temperatura è alta, mantieni lo stato CPU alto anche se c'è l'allarme

		L'allarme impone che lo stato sia almeno medio
	*/

	int temperature_alarm_active = temperature_alarm_is_active(monitor);
	if (temperature_alarm_active)
	{
		if (initial_state == CPU_LIMIT_HIGH || // prima di valutare la temperatura
			monitor->cpu_state == CPU_LIMIT_HIGH) // dopo aver valutato la temperatura
		{
			monitor->cpu_state = CPU_LIMIT_HIGH;
		}
		else
		{
			monitor->cpu_state = CPU_LIMIT_MEDIUM;
		}
	}

	return EXIT_SUCCESS;
}

const char *cpu_limit_state_name(cpu_limit_state_t state)
{
	switch (state)
	{
	case CPU_LIMIT_UNKNOWN:
		return "sconosciuto";
	case CPU_LIMIT_NORMAL:
		return "normale";
	case CPU_LIMIT_LIGHT:
		return "limitazione leggera";
	case CPU_LIMIT_MEDIUM:
		return "limitazione media";
	case CPU_LIMIT_HIGH:
		return "limitazione alta";
	default:
		return NULL;
	}
}

int debug_cpu_state(monitor_t *monitor, const char *timestamp)
{
	const char *state_name = cpu_limit_state_name(monitor->cpu_state);
	if (state_name == NULL)
	{
		return report_error(monitor->log, "Stato di limitazione CPU non valido.",
				    "ERRORE: stato di limitazione CPU non valido");
	}

	int log_status;
	if (timestamp == NULL)
	{
		log_status = daemon_log_write(monitor->log, "Stato CPU iniziale: %s", state_name);
	}
	else
	{
		log_status = daemon_log_write(monitor->log, "Stato CPU aggiornato: %s; campione: %s",
					      state_name, timestamp);
	}
	if (log_status != 0)
	{
		fprintf(stderr, "Errore scrittura log stato CPU.\n");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

int update_cpu_state(monitor_t *monitor, const fusion_module_metrics_t *metrics,
			    const char *timestamp)
{
	cpu_limit_state_t previous_state = monitor->cpu_state;
	int choose_status = choose_cpu_state(monitor, metrics, timestamp);
	if (choose_status != EXIT_SUCCESS)
	{
		return EXIT_FAILURE;
	}
	if (monitor->cpu_state != previous_state)
	{
		return debug_cpu_state(monitor, timestamp);
	}
	return EXIT_SUCCESS;
}

