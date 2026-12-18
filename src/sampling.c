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
#include "snmp_reader.h"

static int read_snmp_inputs(monitor_t *monitor, const char *timestamp,
			    const struct timespec *now, fusion_module_metrics_t *metrics,
			    int *snmp_status);

/**
 * Legge gli allarmi dall'ECC800 se sono trascorsi ALARM_POLL_SECONDS dall'ultima
 * lettura (o se non sono mai stati letti) e ne registra i cambiamenti.
 * Negli altri cicli resta valido l'elenco dell'ultima lettura.
 * @param now Istante monotono del campione corrente.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
int update_alarms_if_due(monitor_t *monitor, const char *timestamp,
				const struct timespec *now)
{
	
	alarm_tracker_t *tracker = &monitor->alarm_tracker;
	int is_due = 1;
	if (tracker->polled_once) {
		double seconds_since_poll = seconds_between(&tracker->last_poll, now);
		is_due = seconds_since_poll >= ALARM_POLL_SECONDS;
	}
	if (!is_due) {
		return EXIT_SUCCESS;
	}

	active_alarm_t updated[SNMP_MAX_ACTIVE_ALARMS] = {0};
	size_t updated_count = 0;
	char alarm_error[SNMP_METRIC_ERROR_SIZE];
	int alarm_status = snmp_client_read_alarms(updated, SNMP_MAX_ACTIVE_ALARMS,
						   &updated_count, alarm_error,
						   sizeof(alarm_error));
	return apply_alarm_poll(monitor, timestamp, alarm_status, updated, updated_count,
				alarm_error);
}

/**
 * Registra l'esito di una lettura allarmi (diretta o dal thread lettore):
 * cambiamenti, letture fallite e istante dell'ultima lettura.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
int apply_alarm_poll(monitor_t *monitor, const char *timestamp, int alarm_status,
		     const active_alarm_t *updated, size_t updated_count,
		     const char *alarm_error)
{
	alarm_tracker_t *tracker = &monitor->alarm_tracker;

	if (alarm_status == 0) {
		int record_status = record_alarm_changes(
			monitor->csv, monitor->events, monitor->log, timestamp,
			tracker->alarms, tracker->count, updated, updated_count);
		/* Il tracker si aggiorna comunque: un errore a meta non deve far
		 * riscrivere gli stessi eventi al ciclo successivo. */
		memcpy(tracker->alarms, updated, updated_count * sizeof(updated[0]));
		tracker->count = updated_count;
		if (record_status != 0) {
			return report_error(monitor->log,
					    "Errore scrittura log eventi allarme.",
					    "ERRORE: scrittura log eventi allarme");
		}
		if (tracker->failed_polls >= ALARM_STALE_POLLS) {
			daemon_log_write(monitor->log, "Lettura allarmi ripristinata.");
		}
		tracker->failed_polls = 0;
	} else {
		tracker->failed_polls++;
		if (tracker->failed_polls == 1) {
			int log_status = daemon_log_write(monitor->log, "ERRORE SNMP allarmi: %s",
							  alarm_error);
			if (log_status != 0) {
				return report_error(monitor->log, "Errore scrittura log.",
						    "ERRORE scrittura log lettura allarmi");
			}
		}
		if (tracker->failed_polls == ALARM_STALE_POLLS) {
			daemon_log_write(monitor->log,
					 "Elenco allarmi scaduto dopo %u letture fallite: "
					 "ignorato per il throttling CPU.", tracker->failed_polls);
		}
	}

	int clock_status = clock_gettime(CLOCK_MONOTONIC, &tracker->last_poll);
	if (clock_status != 0) {
		perror("clock_gettime");
		return EXIT_FAILURE;
	}
	tracker->polled_once = 1;
	return EXIT_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Ciclo di campionamento                                              */
/* ------------------------------------------------------------------ */

/**
 * Legge i contatori CPU e I/O e l'istante monotono del campione.
 * @param cpu Destinazione dei contatori CPU.
 * @param io Destinazione dei contatori I/O.
 * @param sample_time Destinazione dell'istante di lettura.
 * @return 0 se tutte le letture riescono, -1 in caso di errore.
 */
int read_system_counters(cpu_times_t *cpu, io_stats_t *io,
				struct timespec *sample_time)
{
	int cpu_status = metrics_read_cpu(cpu);
	if (cpu_status != 0) {
		return -1;
	}
	int io_status = metrics_read_io(io);
	if (io_status != 0) {
		return -1;
	}

	int clock_status = clock_gettime(CLOCK_MONOTONIC, sample_time);
	return clock_status;
}

/**
 * Imposta la prima scadenza di campionamento e, se richiesta, la fine della
 * raccolta.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se i tempi non sono rappresentabili.
 */
int schedule_first_sample(monitor_t *monitor)
{
	monitor->deadline = monitor->previous_time;
	monitor->finish = monitor->previous_time;

	// controlla eventuale overflow
	int deadline_overflow = __builtin_add_overflow(
		monitor->deadline.tv_sec, monitor->interval, &monitor->deadline.tv_sec);

	int finish_overflow = 0;
	if (!deadline_overflow && monitor->duration != 0) {
		finish_overflow = __builtin_add_overflow(
			monitor->finish.tv_sec, monitor->duration, &monitor->finish.tv_sec);
	}

	if (deadline_overflow || finish_overflow) {
		return report_error(monitor->log, "Scadenza di campionamento non valida.",
				    "ERRORE: scadenza di campionamento non valida");
	}
	return EXIT_SUCCESS;
}

/* 
* Controlla monitor.finish rispetto a monitor.deadline.
* @return 1 se la durata termina prima della prossima scadenza, 0 altrimenti.
*/
int finish_is_before_next_sample(const monitor_t *monitor)
{
	if (monitor->duration == 0) {
		return 0;
	}
	double seconds_after_finish = seconds_between(&monitor->finish, &monitor->deadline);
	return seconds_after_finish > 0;
}

/**
 * Registra un campione saltato per errore locale. Il daemon continua finche i
 * salti consecutivi non raggiungono MAX_CONSECUTIVE_SAMPLE_FAILURES.
 * @param reason Motivo del salto, scritto nel log.
 * @return EXIT_SUCCESS per proseguire, EXIT_FAILURE se il limite e stato superato.
 */
int skip_sample(monitor_t *monitor, const char *reason)
{
	monitor->consecutive_failures++;
	int log_status = daemon_log_write(monitor->log,
					  "Campione saltato (%u consecutivi): %s",
					  monitor->consecutive_failures, reason);
	if (log_status != 0) {
		return EXIT_FAILURE;
	}
	if (monitor->consecutive_failures >= MAX_CONSECUTIVE_SAMPLE_FAILURES) {
		return report_error(monitor->log, "Troppi campioni consecutivi non validi.",
				    "ERRORE: troppi campioni consecutivi non validi");
	}
	return EXIT_SUCCESS;
}

/**
 * Conta le letture SNMP fallite di fila. Dopo SNMP_FAILURE_ALERT_SAMPLES
 * scrive un avviso nel log, una sola volta; al primo successo scrive il rientro.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se il log non e scrivibile.
 */
/**
 * Scrive una riga di evento monitoraggio nel file eventi, letto da Telegram.
 * Formato: "Monitoraggio ECC800: <ora> | CENTRALINA | <stato> | <dettaglio>".
 * Non fa nulla se il file eventi non e aperto.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE in caso di errore di scrittura.
 */
static int write_monitor_event_from(monitor_t *monitor, const char *timestamp,
				    const char *source, const char *state, const char *detail)
{
	if (monitor->events == NULL) {
		return EXIT_SUCCESS;
	}
	int written = fprintf(monitor->events,
			      "Monitoraggio ECC800: %s | %s | %s | %s\n",
			      timestamp, source, state, detail);
	if (written < 0 || fflush(monitor->events) != 0) {
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

/* Evento della centralina: stesso formato, sorgente "CENTRALINA". */
static int write_monitor_event(monitor_t *monitor, const char *timestamp,
			       const char *state, const char *detail)
{
	return write_monitor_event_from(monitor, timestamp, "CENTRALINA", state, detail);
}

int track_snmp_status(monitor_t *monitor, const char *timestamp, int snmp_status)
{
	if (snmp_status == 0) {
		if (monitor->snmp_alert_reported) {
			int recovered_status = daemon_log_write(monitor->log,
				"Centralina di nuovo raggiungibile dopo %u campioni senza risposta.",
				monitor->snmp_failed_samples);
			if (recovered_status != 0) {
				return EXIT_FAILURE;
			}
			char detail[128];
			snprintf(detail, sizeof(detail), "dopo %u campioni senza risposta",
				 monitor->snmp_failed_samples);
			if (write_monitor_event(monitor, timestamp, "RAGGIUNGIBILE", detail) != EXIT_SUCCESS) {
				return EXIT_FAILURE;
			}
		}
		monitor->snmp_failed_samples = 0;
		monitor->snmp_alert_reported = 0;
		return EXIT_SUCCESS;
	}

	if (monitor->snmp_failed_samples < UINT_MAX) {
		monitor->snmp_failed_samples++;
	}
	if (monitor->snmp_failed_samples >= SNMP_FAILURE_ALERT_SAMPLES && !monitor->snmp_alert_reported) {
		monitor->snmp_alert_reported = 1;
		int alert_status = daemon_log_write(monitor->log,
			"ALLARME: centralina non raggiungibile da %u campioni consecutivi.",
			monitor->snmp_failed_samples);
		if (alert_status != 0) {
			return EXIT_FAILURE;
		}
		char detail[128];
		snprintf(detail, sizeof(detail), "campioni senza risposta: %u",
			 monitor->snmp_failed_samples);
		if (write_monitor_event(monitor, timestamp, "NON RAGGIUNGIBILE", detail) != EXIT_SUCCESS) {
			return EXIT_FAILURE;
		}
	}
	return EXIT_SUCCESS;
}

/**
 * Registra nel log solo le transizioni degli errori SNMP: l'errore compare
 * con una riga, il rientro con un'altra; gli stessi errori ripetuti ai
 * campioni successivi non vengono riscritti. Gli errori dei singoli sensori
 * sono segnalati solo quando la richiesta SNMP e riuscita, perche in caso di
 * errore di richiesta la stessa causa vale per tutti i sensori.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se il log non e scrivibile.
 */
int log_snmp_errors(monitor_t *monitor, const fusion_module_metrics_t *metrics,
		    int snmp_status)
{
	if (snmp_status != 0) {
		if (!monitor->snmp_request_error_reported) {
			monitor->snmp_request_error_reported = 1;
			if (daemon_log_write(monitor->log, "ERRORE SNMP: %s",
					     metrics->sensors[0].error) != 0) {
				return EXIT_FAILURE;
			}
		}
		return EXIT_SUCCESS;
	}
	if (monitor->snmp_request_error_reported) {
		monitor->snmp_request_error_reported = 0;
		if (daemon_log_write(monitor->log, "Lettura SNMP ripristinata.") != 0) {
			return EXIT_FAILURE;
		}
	}
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		const snmp_metric_t *metric = &metrics->sensors[i];
		int failed = metric->error[0] != '\0';
		if (failed && !monitor->snmp_sensor_error_reported[i]) {
			monitor->snmp_sensor_error_reported[i] = 1;
			if (daemon_log_write(monitor->log, "ERRORE SNMP %s: %s",
					     metric->oid, metric->error) != 0) {
				return EXIT_FAILURE;
			}
		} else if (!failed && monitor->snmp_sensor_error_reported[i]) {
			monitor->snmp_sensor_error_reported[i] = 0;
			if (daemon_log_write(monitor->log, "Sensore %s di nuovo disponibile.",
					     metric->oid) != 0) {
				return EXIT_FAILURE;
			}
		}
	}
	return EXIT_SUCCESS;
}

/**
 * Classifica i processi in base alla whitelist e scrive il risultato nel log.
 * Nessun limite viene applicato. Gira al primo campione, ogni
 * PROCESS_SCAN_EVERY_SAMPLES campioni e a ogni cambio di stato CPU; al primo
 * campione e ai cambi di stato scrive anche una riga per processo.
 * Un errore di scansione viene solo registrato: il daemon continua.
 */
static void scan_processes_if_due(monitor_t *monitor, int state_changed, const char *timestamp)
{
	if (monitor->whitelist == NULL)
		return;
	if (monitor->samples_since_process_scan < UINT_MAX)
		monitor->samples_since_process_scan++;
	int first_scan = !monitor->process_scan_done;
	if (!first_scan && !state_changed &&
	    monitor->samples_since_process_scan < PROCESS_SCAN_EVERY_SAMPLES)
		return;

	monitor->samples_since_process_scan = 0;
	monitor->process_scan_done = 1;
	const char *proc_root = monitor->proc_root != NULL ? monitor->proc_root : "/proc";
	process_scan_summary_t summary;
	/* Un daemon-reload di systemd puo riportare cpu.max a "max": si ricontrolla. */
	if (monitor->cgroup_root != NULL && monitor->applied_limit_pct > 0 &&
	    !cgroup_limit_is_applied(monitor->cgroup_root, monitor->applied_limit_pct)) {
		daemon_log_write(monitor->log, "cpu.max di " CGROUP_LIMITED_SLICE
				 " modificato dall'esterno: limite riscritto.");
		cgroup_limit_apply(monitor->cgroup_root, monitor->applied_limit_pct, monitor->log);
	}

	if (process_scan(proc_root, monitor->whitelist, &summary, monitor->log,
			 first_scan || state_changed, monitor->cgroup_root) != 0) {
		daemon_log_write(monitor->log, "Scansione dei processi non riuscita.");
		return;
	}
	if (summary.moved_count > 0) {
		char detail[192];
		snprintf(detail, sizeof(detail), "%zu processi in whitelist spostati da "
			 CGROUP_LIMITED_SLICE " in " CGROUP_PROTECTED_SLICE, summary.moved_count);
		write_monitor_event_from(monitor, timestamp, "LIMITE CPU",
					 "PROCESSI PROTETTI SPOSTATI", detail);
	}
}

/**
 * Con --process-limit scrive in user.slice/cpu.max la percentuale dello stato
 * CPU corrente, solo se diversa dall'ultima scritta. Se la scrittura fallisce
 * applied_limit_pct non cambia e si riprova al campione successivo.
 * @return EXIT_SUCCESS.
 */
static int apply_cpu_limit_if_changed(monitor_t *monitor)
{
	if (monitor->cgroup_root == NULL)
		return EXIT_SUCCESS;
	int pct = get_cpu_limit_percentage(monitor->cpu_state);
	if (pct == monitor->applied_limit_pct)
		return EXIT_SUCCESS;
	if (cgroup_limit_apply(monitor->cgroup_root, pct, monitor->log) != 0)
		return EXIT_SUCCESS; /* gia nel log; nuovo tentativo al prossimo campione */
	monitor->applied_limit_pct = pct;
	return EXIT_SUCCESS;
}

/**
 * Scrive un evento per Telegram a ogni cambio di stato CPU, con il nome del
 * nuovo stato e il limite applicato a user.slice. All'avvio in stato normale
 * non scrive nulla.
 * @param previous_state Stato del campione precedente.
 * @param previous_pct Percentuale applicata prima del campione corrente.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se il file eventi non e scrivibile.
 */
int write_cpu_state_event(monitor_t *monitor, const char *timestamp,
			  cpu_limit_state_t previous_state, int previous_pct)
{
	int first_evaluation = !monitor->cpu_state_reported;
	monitor->cpu_state_reported = 1;
	if (monitor->cpu_state == previous_state)
		return EXIT_SUCCESS;
	if (first_evaluation && monitor->cpu_state == CPU_LIMIT_NORMAL)
		return EXIT_SUCCESS;

	const char *state_name = cpu_limit_state_name(monitor->cpu_state);
	char title[96];
	const char prefix[] = "STATO CPU: ";
	size_t used = sizeof(prefix) - 1;
	if (state_name == NULL || strlen(state_name) + used >= sizeof(title))
		return EXIT_FAILURE;
	memcpy(title, prefix, used);
	for (size_t i = 0; state_name[i] != '\0'; i++)
		title[used + i] = (char)toupper((unsigned char)state_name[i]);
	title[used + strlen(state_name)] = '\0';

	char detail[160];
	if (monitor->cgroup_root == NULL) {
		snprintf(detail, sizeof(detail), "limitazione CPU non attiva");
	} else {
		int applied = monitor->applied_limit_pct;
		int intended = get_cpu_limit_percentage(monitor->cpu_state);
		if (applied != intended)
			snprintf(detail, sizeof(detail), "limite CPU al %d%% non applicato; "
				 CGROUP_LIMITED_SLICE " al %d%%", intended, applied);
		else if (applied == previous_pct)
			snprintf(detail, sizeof(detail),
				 CGROUP_LIMITED_SLICE " al %d%% (invariato)", applied);
		else
			snprintf(detail, sizeof(detail), CGROUP_LIMITED_SLICE " al %d%% (prima %d%%)",
				 applied, previous_pct);
	}
	return write_monitor_event_from(monitor, timestamp, "STATO CPU", title, detail);
}

/**
 * Esegue un campione completo: metriche locali, sensori SNMP, allarmi e
 * scrittura nel CSV.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
int take_sample(monitor_t *monitor)
{
	cpu_times_t current_cpu;
	io_stats_t current_io;
	struct timespec current_time;
	char timestamp[64];

	int counters_status = read_system_counters(&current_cpu, &current_io, &current_time);
	int timestamp_status = -1;
	if (counters_status == 0) {
		timestamp_status = get_current_timestamp(timestamp, sizeof(timestamp));
	}
	if (counters_status != 0 || timestamp_status != 0) {
		/* I contatori di base restano invariati: il delta successivo copre anche il buco. */
		return skip_sample(monitor, "lettura metriche di sistema o orologio");
	}

	double elapsed_seconds = seconds_between(&monitor->previous_time, &current_time);
	if (elapsed_seconds <= 0) 
	{
		monitor->previous_cpu = current_cpu;
		monitor->previous_io = current_io;
		monitor->previous_time = current_time;
		return skip_sample(monitor, "intervallo di campionamento non valido; ricalibrazione");
	}

	double cpu_percent = metrics_cpu_usage_percent(&monitor->previous_cpu, &current_cpu);
	double io_mbps = metrics_io_throughput_mbps(&monitor->previous_io, &current_io,
							 elapsed_seconds);

	//controlla se NaN o infinito
	int cpu_is_valid = isfinite(cpu_percent);
	int io_is_valid = isfinite(io_mbps);
	if (!cpu_is_valid || !io_is_valid) {
		/* Contatori non piu confrontabili (es. dischi cambiati): ricalibrazione. */
		monitor->previous_cpu = current_cpu;
		monitor->previous_io = current_io;
		monitor->previous_time = current_time;
		return skip_sample(monitor,
				   "contatori non confrontabili (topologia dischi o CPU); ricalibrazione");
	}

	monitor->previous_cpu = current_cpu;
	monitor->previous_io = current_io;
	monitor->previous_time = current_time;

	fusion_module_metrics_t metrics;
	int snmp_status = 0;
	int inputs_status = read_snmp_inputs(monitor, timestamp, &current_time,
					     &metrics, &snmp_status);
	if (inputs_status != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}
	if (log_snmp_errors(monitor, &metrics, snmp_status) != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}

	int previous_pct = monitor->applied_limit_pct;
	cpu_limit_state_t state_before_update = monitor->cpu_state;
	int choose_state_status = update_cpu_state(monitor, &metrics, timestamp);
	if (choose_state_status != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}
	if (apply_cpu_limit_if_changed(monitor) != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}
	if (write_cpu_state_event(monitor, timestamp, state_before_update, previous_pct) != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}
	scan_processes_if_due(monitor, monitor->cpu_state != state_before_update, timestamp);
	

	alarm_counts_t alarm_counts = count_alarm_levels(monitor->alarm_tracker.alarms,
							 monitor->alarm_tracker.count);
	int write_status = write_cycle_results(monitor->csv, timestamp,
					       cpu_percent, io_mbps, &metrics,
					       &alarm_counts);
	if (write_status != 0) {
		perror("Scrittura CSV o log");
		return EXIT_FAILURE;
	}
	monitor->consecutive_failures = 0;
	return EXIT_SUCCESS;
}

/**
 * Eta oltre la quale lo snapshot SNMP e considerato vecchio: almeno
 * SNMP_READER_STALE_SECONDS, ma mai meno di due intervalli di lettura.
 */
static double snmp_stale_limit(const monitor_t *monitor)
{
	double by_interval = 2.0 * monitor->interval + ECC_SNMP_DEFAULT_TIMEOUT_SECONDS;
	return by_interval > SNMP_READER_STALE_SECONDS ? by_interval : SNMP_READER_STALE_SECONDS;
}

/**
 * Segna tutti i sensori come non disponibili, mantenendo nomi e unita.
 */
static void mark_metrics_unavailable(fusion_module_metrics_t *metrics, const char *reason)
{
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		snprintf(metrics->sensors[i].error, sizeof(metrics->sensors[i].error), "%s", reason);
	}
}

/**
 * Ottiene metriche e allarmi SNMP per il campione corrente.
 * Senza thread lettore li legge subito; altrimenti usa l'ultimo snapshot,
 * elabora solo le letture nuove e segnala una volta i dati non aggiornati.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int read_snmp_inputs(monitor_t *monitor, const char *timestamp,
			    const struct timespec *now, fusion_module_metrics_t *metrics,
			    int *snmp_status)
{
	if (monitor->reader == NULL) {
		*snmp_status = snmp_client_read_metrics(metrics);
		if (track_snmp_status(monitor, timestamp, *snmp_status) != EXIT_SUCCESS) {
			return EXIT_FAILURE;
		}
		return update_alarms_if_due(monitor, timestamp, now);
	}

	unsigned long seq = 0;
	struct timespec read_time;
	snmp_reader_copy_metrics(monitor->reader, metrics, snmp_status, &seq, &read_time);
	if (seq != monitor->reader_metrics_seq) {
		monitor->reader_metrics_seq = seq;
		if (track_snmp_status(monitor, timestamp, *snmp_status) != EXIT_SUCCESS) {
			return EXIT_FAILURE;
		}
	}

	double age = seconds_between(&read_time, now);
	if (age > snmp_stale_limit(monitor)) {
		char reason[SNMP_METRIC_ERROR_SIZE];
		snprintf(reason, sizeof(reason), "dati SNMP non aggiornati da %.0f s", age);
		mark_metrics_unavailable(metrics, reason);
		*snmp_status = -1;
		if (!monitor->snmp_stale_reported) {
			if (write_monitor_event(monitor, timestamp, "DATI NON AGGIORNATI",
						reason) != EXIT_SUCCESS) {
				return EXIT_FAILURE;
			}
			monitor->snmp_stale_reported = 1;
		}
	} else if (monitor->snmp_stale_reported) {
		if (write_monitor_event(monitor, timestamp, "DATI AGGIORNATI",
					"lettura SNMP di nuovo regolare") != EXIT_SUCCESS) {
			return EXIT_FAILURE;
		}
		monitor->snmp_stale_reported = 0;
	}

	active_alarm_t alarms[SNMP_MAX_ACTIVE_ALARMS];
	size_t alarm_count = 0;
	int alarm_status = 0;
	char alarm_error[SNMP_METRIC_ERROR_SIZE] = "";
	int alarms_new = snmp_reader_copy_alarms_if_new(monitor->reader,
							&monitor->reader_alarm_seq,
							alarms, &alarm_count, &alarm_status,
							alarm_error, sizeof(alarm_error));
	if (alarms_new) {
		return apply_alarm_poll(monitor, timestamp, alarm_status, alarms,
					alarm_count, alarm_error);
	}
	return EXIT_SUCCESS;
}

/**
 * Prepara la scadenza del campione successivo.
 * @param finished Impostato a 1 se la durata richiesta e stata raggiunta.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
int schedule_next_sample(monitor_t *monitor, int *finished)
{
	struct timespec now;
	*finished = 0;

	// Salva l'istante corrente per determinare la scadenza del prossimo campione.
	int clock_status = clock_gettime(CLOCK_MONOTONIC, &now);
	if (clock_status != 0) {
		perror("clock_gettime");
		return EXIT_FAILURE;
	}

	// Se e stata impostata una durata
	if (monitor->duration != 0) 
	{
		// Calcola quanti secondi sono trascorsi dalla fine della durata richiesta.	
		double seconds_past_finish = seconds_between(&monitor->finish, &now);
		if (seconds_past_finish >= 0) // La durata richiesta è stata raggiunta o superata.
		{
			*finished = 1;
			return EXIT_SUCCESS;
		}
	}


	unsigned long skipped = 0; // Indica il numero di campioni saltati a causa di un ciclo lento.
	int advance_status = advance_deadline(&monitor->deadline, monitor->interval, &now, &skipped);
	if (advance_status != 0) 
	{
		return report_error(monitor->log, "Scadenza di campionamento non valida.",
				    "ERRORE: scadenza di campionamento non valida");
	}
	
	if (skipped > 0) 
	{
		int log_status = daemon_log_write(monitor->log,
						  "Ciclo in ritardo: %lu campioni saltati "
						  "(intervallo %u s).", skipped,
						  monitor->interval);
		if (log_status != 0)
		{
			fprintf(stderr, "Errore scrittura log campioni saltati.\n");
			return EXIT_FAILURE;
		}
	}
	return EXIT_SUCCESS;
}

/**
 * Legge le metriche iniziali e calcola la prima scadenza di campionamento.
 * cosa fa: Legge le metriche iniziali del sistema come CPU e I/O e calcola la prima scadenza di campionamento.
 * @param monitor Stato da inizializzare; csv, events, log, interval e duration
 *        devono essere gia impostati.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
int prepare_monitor(monitor_t *monitor)
{
	// legge CPU e memorizza il timestamp corrente
	int initial_status = read_system_counters(&monitor->previous_cpu,
						  &monitor->previous_io,
						  &monitor->previous_time);
	if (initial_status != 0) {
		return report_error(monitor->log,
				    "Impossibile leggere le metriche iniziali.",
				    "ERRORE: lettura metriche iniziali");
	}

	// prepara le scadenze che verranno usate nel ciclo di campionamento
	int first_sample_status = schedule_first_sample(monitor);
	if (first_sample_status != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}
	int cpu_state_log_status = debug_cpu_state(monitor, NULL);
	if (cpu_state_log_status != EXIT_SUCCESS)
	{
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

/**
 * Ripete attesa, campionamento e calcolo della scadenza successiva finche non
 * arriva un segnale di arresto o scade la durata richiesta.
 * @return EXIT_SUCCESS all'arresto normale, EXIT_FAILURE in caso di errore.
 */
int run_sampling_loop(monitor_t *monitor)
{
	int exit_status = EXIT_SUCCESS;

	while (!stopping)
	{
		int finish_comes_first = finish_is_before_next_sample(monitor);
		// Determina quale scadenza verrà raggiunta per prima: la fine della durata o il prossimo campione.
		const struct timespec *wakeup = &monitor->deadline;
		if (finish_comes_first)
		{
			// Se la fine della durata arriva prima del prossimo campione, aggiorna il wakeup.
			wakeup = &monitor->finish;
		}

		// Attende fino alla scadenza determinata dal wakeup
		int wait_status = wait_for_deadline(wakeup);
		if (wait_status != 0)
		{
			perror("Attesa campione");
			exit_status = EXIT_FAILURE;
			break;
		}
		if (stopping || finish_comes_first)
		{
			break;
		}

		exit_status = take_sample(monitor);
		if (exit_status != EXIT_SUCCESS)
		{
			break;
		}

		int finished = 0;
		exit_status = schedule_next_sample(monitor, &finished);
		if (exit_status != EXIT_SUCCESS || finished)
		{
			break;
		}
	}
	return exit_status;
}

/**
 * Registra nel log il motivo dell'arresto.
 * @param exit_status Esito della raccolta.
 * @return exit_status, oppure EXIT_FAILURE se la scrittura nel log fallisce.
 */
int log_stop_reason(daemon_log_t *log, int exit_status)
{
	const char *stop_reason = exit_status != EXIT_SUCCESS ? "errore" :
		stopping == SIGINT ? "interruzione dell'utente (SIGINT)" :
		stopping == SIGTERM ? "richiesta di arresto (SIGTERM)" : "completato";
	int log_status = daemon_log_write(log, "Arresto: %s", stop_reason);
	if (log_status != 0) {
		fprintf(stderr, "Errore scrittura log\n");
		return EXIT_FAILURE;
	}
	return exit_status;
}

