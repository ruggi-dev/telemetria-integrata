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


#define PATH_SIZE 4096
#define ALARM_POLL_SECONDS 3
#define FUSIONMODULE_MONITOR_VERSION "1.0.0"
#define CSV_HEADER "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n"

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

/* Tutto lo stato necessario al ciclo di campionamento. */
typedef struct {
	FILE *csv;
	FILE *events;
	daemon_log_t *log;
	unsigned int interval;
	unsigned int duration;

	cpu_times_t previous_cpu;
	io_stats_t previous_io;
	struct timespec previous_time;

	struct timespec deadline;
	struct timespec finish;

	alarm_tracker_t alarm_tracker;

	cpu_limit_state_t cpu_state;

	/* Campioni consecutivi saltati per errori locali; azzerato a ogni campione valido. */
	unsigned int consecutive_failures;

	/* Ultimo esito di temperature_alarm_is_active, per loggare solo i cambi. */
	int temperature_alarm_reported;
} monitor_t;

/* Numero di campioni saltati di seguito oltre il quale il daemon si arresta. */
#define MAX_CONSECUTIVE_SAMPLE_FAILURES 10

/* Risorse aperte durante l'avvio, da chiudere in ordine inverso. */
typedef struct {
	daemon_log_t *log;
	FILE *csv;
	FILE *events;
	int snmp_started;
	pid_t telegram_monitor_pid;
	int telegram_control_fd;
} daemon_resources_t;

typedef struct {
	const char *ecc_host;
	const char *snmp_user;
	const char *snmp_sec_level;
	const char *snmp_auth_proto;
	const char *snmp_auth_pass;
	const char *snmp_priv_proto;
	const char *snmp_priv_pass;
	const char *mib_dir;
	const char *mib_modules;
	const char *snmp_context_engine_id;
	const char *csv_path;
	unsigned int interval;
	unsigned int duration;
	unsigned int snmp_timeout_seconds;
	unsigned int snmp_retries;
	int enable_telegram_monitor;
	int check_only;
} program_options_t;

typedef enum
{
	OPTIONS_OK,
	OPTIONS_HELP_SHOWN,
	OPTIONS_VERSION_SHOWN,
	OPTIONS_INVALID
} options_result_t;

/* Valore fuori dall'intervallo dei caratteri, per le opzioni solo lunghe. */
enum {
	OPTION_CHECK = 256
};

static volatile sig_atomic_t stopping;

static double seconds_between(const struct timespec *start,
			      const struct timespec *end);

/* ------------------------------------------------------------------ */
/* Errori e segnali                                                    */
/* ------------------------------------------------------------------ */

/**
 * Segnala un errore su stderr e nel log, riportando anche un errore del log.
 * @param log Log in cui registrare l'errore.
 * @param stderr_message Messaggio per stderr, oppure NULL se gia segnalato.
 * @param log_message Messaggio da registrare nel log.
 * @return EXIT_FAILURE, da usare come stato di uscita.
 */
static int report_error(daemon_log_t *log, const char *stderr_message,
			const char *log_message)
{
	if (stderr_message != NULL) {
		fprintf(stderr, "%s\n", stderr_message);
	}
	int log_status = daemon_log_write(log, "%s", log_message);
	if (log_status != 0) {
		fprintf(stderr, "Errore scrittura log\n");
	}
	return EXIT_FAILURE;
}

/**
 * Richiede l'arresto ordinato del monitor quando arriva un segnale.
 * @param signal_number Numero del segnale ricevuto.
 */
static void handle_stop_signal(int signal_number)
{
	if (!stopping) {
		stopping = signal_number;
	}
}

/**
 * Installa il gestore che richiede l'arresto su SIGINT e SIGTERM.
 * @return 0 se l'installazione riesce, -1 in caso di errore.
 */
static int install_stop_handlers(void)
{
	struct sigaction action = {0};
	action.sa_handler = handle_stop_signal;
	sigemptyset(&action.sa_mask);

	int int_status = sigaction(SIGINT, &action, NULL);
	if (int_status != 0) {
		return -1;
	}
	int term_status = sigaction(SIGTERM, &action, NULL);
	if (term_status != 0) {
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Scrittura del CSV                                                   */
/* ------------------------------------------------------------------ */

/**
 * Scrive un campo CSV tra virgolette, raddoppiando quelle presenti nel testo.
 * @param file File CSV aperto in scrittura.
 * @param text Testo del campo.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
static int write_csv_field(FILE *file, const char *text)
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
static int write_csv_row(FILE *file, const char *timestamp, const char *source,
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
static int write_decimal_row(FILE *csv, const char *timestamp, const char *source,
			     const char *metric, double value, const char *unit)
{
	char text[64];
	snprintf(text, sizeof(text), "%.6f", value);
	return write_csv_row(csv, timestamp, source, metric, text, unit, "");
}

/** Scrive una riga CSV il cui valore e un contatore intero. */
static int write_count_row(FILE *csv, const char *timestamp, const char *metric,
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
static int write_system_rows(FILE *csv, const char *timestamp,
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
static int write_snmp_rows(FILE *csv, daemon_log_t *log, const char *timestamp,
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
static int write_alarm_count_rows(FILE *csv, const char *timestamp,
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
static int write_cycle_results(FILE *csv, daemon_log_t *log, const char *timestamp,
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

/* ------------------------------------------------------------------ */
/* Eventi degli allarmi                                                */
/* ------------------------------------------------------------------ */

static const char *alarm_level_name(int level)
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
static const char *alarm_start_text(const active_alarm_t *alarm)
{
	return alarm->time[0] != '\0' ? alarm->time : "non disponibile";
}

/**
 * Aggiunge una riga leggibile al log eventi degli allarmi.
 * @param event "NUOVO" oppure "RIENTRATO".
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
static int write_alarm_event(FILE *file, const char *timestamp, const char *event,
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
static int write_alarm_history_row(FILE *csv, const char *timestamp,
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
static int find_alarm_index(const active_alarm_t *alarms, size_t count,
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
static int record_alarm_event(FILE *csv, FILE *events, daemon_log_t *log,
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
static int record_alarm_changes(FILE *csv, FILE *events, daemon_log_t *log,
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
static alarm_counts_t count_alarm_levels(const active_alarm_t *alarms, size_t count)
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

/**
 * Legge gli allarmi dall'ECC800 se sono trascorsi ALARM_POLL_SECONDS dall'ultima
 * lettura (o se non sono mai stati letti) e ne registra i cambiamenti.
 * Negli altri cicli resta valido l'elenco dell'ultima lettura.
 * @param now Istante monotono del campione corrente.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int update_alarms_if_due(monitor_t *monitor, const char *timestamp,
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
		if (tracker->failed_polls == ALARM_STALE_POLLS) {
			daemon_log_write(monitor->log,
					 "Elenco allarmi scaduto dopo %u letture fallite: "
					 "ignorato per il throttling CPU.", tracker->failed_polls);
		}
		int log_status = daemon_log_write(monitor->log, "ERRORE SNMP allarmi: %s",
						  alarm_error);
		if (log_status != 0) {
			return report_error(monitor->log, "Errore scrittura log.",
					    "ERRORE scrittura log lettura allarmi");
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
/* Tempo                                                               */
/* ------------------------------------------------------------------ */

/**
 * Formatta la data e l'ora locali correnti con precisione al millisecondo.
 * @param buffer Destinazione della stringa.
 * @param size Dimensione disponibile in byte.
 * @return 0 se la formattazione riesce, -1 in caso di errore.
 */
static int get_current_timestamp(char *buffer, size_t size)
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
static double seconds_between(const struct timespec *start,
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
static int wait_for_deadline(const struct timespec *deadline)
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
static int advance_deadline(struct timespec *deadline, unsigned int interval,
			    const struct timespec *now, unsigned long *skipped)
{
	unsigned long skipped_count = 0;
	if (skipped != NULL) {
		*skipped = 0;
	}
	int overflow = __builtin_add_overflow(deadline->tv_sec, interval,
					      &deadline->tv_sec);
	if (overflow) {
		return -1;
	}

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
static int read_system_counters(cpu_times_t *cpu, io_stats_t *io,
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
static int schedule_first_sample(monitor_t *monitor)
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

/** Vero se la durata richiesta termina prima della prossima scadenza. */
static int finish_is_before_next_sample(const monitor_t *monitor)
{
	if (monitor->duration == 0) {
		return 0;
	}
	double seconds_after_finish = seconds_between(&monitor->finish, &monitor->deadline);
	return seconds_after_finish > 0;
}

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

/** Vero se needle compare in haystack senza distinguere maiuscole e minuscole. */
static int contains_ignore_case(const char *haystack, const char *needle)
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
static int temperature_alarm_is_active(monitor_t *monitor)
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

static int choose_cpu_state (monitor_t *monitor,
							const fusion_module_metrics_t *metrics,
							const char *timestamp)
{
	const cpu_limit_thresholds_t thresholds = CPU_LIMIT_TEMPERATURE_THRESHOLDS_INITIALIZER;
	int valid_state = monitor->cpu_state >= CPU_LIMIT_UNKNOWN && monitor->cpu_state <= CPU_LIMIT_HIGH;
	if (!valid_state)
	{
		return report_error(monitor->log, "Stato di limitazione CPU non valido.",
				    "ERRORE: stato di limitazione CPU non valido");
	}

	double sensor_value;
	int sensor_status = metrics_get_sensor_value(metrics, thresholds.sensor_oid, &sensor_value);
	if (sensor_status != 0)
	{
		int log_status = daemon_log_write(monitor->log,
						  "Sensore %s non disponibile al campione %s; "
						  "stato CPU invariato.",
						  thresholds.sensor_oid, timestamp);
		if (log_status != 0)
		{
			fprintf(stderr, "Errore scrittura log sensore temperatura.\n");
			return EXIT_FAILURE;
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

static int debug_cpu_state(monitor_t *monitor, const char *timestamp)
{
	const char *state_name;
	switch (monitor->cpu_state)
	{
	case CPU_LIMIT_UNKNOWN:
		state_name = "sconosciuto";
		break;
	case CPU_LIMIT_NORMAL:
		state_name = "normale";
		break;
	case CPU_LIMIT_LIGHT:
		state_name = "limitazione leggera";
		break;
	case CPU_LIMIT_MEDIUM:
		state_name = "limitazione media";
		break;
	case CPU_LIMIT_HIGH:
		state_name = "limitazione alta";
		break;
	default:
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

static int update_cpu_state(monitor_t *monitor, const fusion_module_metrics_t *metrics,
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

/**
 * Registra un campione saltato per errore locale. Il daemon continua finche i
 * salti consecutivi non raggiungono MAX_CONSECUTIVE_SAMPLE_FAILURES.
 * @param reason Motivo del salto, scritto nel log.
 * @return EXIT_SUCCESS per proseguire, EXIT_FAILURE se il limite e stato superato.
 */
static int skip_sample(monitor_t *monitor, const char *reason)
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
 * Esegue un campione completo: metriche locali, sensori SNMP, allarmi e
 * scrittura nel CSV.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int take_sample(monitor_t *monitor)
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
	double io_mbps = metrics_io_throughput_mbps(&monitor->previous_io, &current_io, elapsed_seconds);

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
	int snmp_status = snmp_client_read_metrics(&metrics);

	int alarms_status = update_alarms_if_due(monitor, timestamp, &current_time);
	if (alarms_status != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}


	
	int choose_state_status = update_cpu_state(monitor, &metrics, timestamp);
	if(choose_state_status != EXIT_SUCCESS) {
		return EXIT_FAILURE;
	}
	

	alarm_counts_t alarm_counts = count_alarm_levels(monitor->alarm_tracker.alarms,
							 monitor->alarm_tracker.count);
	int write_status = write_cycle_results(monitor->csv, monitor->log, timestamp,
					       cpu_percent, io_mbps, &metrics,
					       &alarm_counts, snmp_status);
	if (write_status != 0) {
		perror("Scrittura CSV o log");
		return EXIT_FAILURE;
	}
	monitor->consecutive_failures = 0;
	return EXIT_SUCCESS;
}

/**
 * Prepara la scadenza del campione successivo.
 * @param finished Impostato a 1 se la durata richiesta e stata raggiunta.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int schedule_next_sample(monitor_t *monitor, int *finished)
{
	struct timespec now;
	*finished = 0;

	int clock_status = clock_gettime(CLOCK_MONOTONIC, &now);
	if (clock_status != 0) {
		perror("clock_gettime");
		return EXIT_FAILURE;
	}

	if (monitor->duration != 0) {
		double seconds_past_finish = seconds_between(&monitor->finish, &now);
		if (seconds_past_finish >= 0) {
			*finished = 1;
			return EXIT_SUCCESS;
		}
	}

	unsigned long skipped = 0;
	int advance_status = advance_deadline(&monitor->deadline, monitor->interval, &now,
					      &skipped);
	if (advance_status != 0) {
		return report_error(monitor->log, "Scadenza di campionamento non valida.",
				    "ERRORE: scadenza di campionamento non valida");
	}
	if (skipped > 0) {
		int log_status = daemon_log_write(monitor->log,
						  "Ciclo in ritardo: %lu campioni saltati "
						  "(intervallo %u s).", skipped,
						  monitor->interval);
		if (log_status != 0) {
			fprintf(stderr, "Errore scrittura log campioni saltati.\n");
			return EXIT_FAILURE;
		}
	}
	return EXIT_SUCCESS;
}

/**
 * Legge le metriche iniziali e calcola la prima scadenza di campionamento.
 * @param monitor Stato da inizializzare; csv, events, log, interval e duration
 *        devono essere gia impostati.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int prepare_monitor(monitor_t *monitor)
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
static int run_sampling_loop(monitor_t *monitor)
{
	int exit_status = EXIT_SUCCESS;

	while (!stopping)
	{
		int finish_comes_first = finish_is_before_next_sample(monitor);
		const struct timespec *wakeup = &monitor->deadline;
		if (finish_comes_first)
		{
			wakeup = &monitor->finish;
		}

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
static int log_stop_reason(daemon_log_t *log, int exit_status)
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

/* ------------------------------------------------------------------ */
/* Apertura dei file e avvio                                           */
/* ------------------------------------------------------------------ */

/**
 * Ricava il percorso del log eventi allarmi dal percorso del CSV:
 * "x.csv" diventa "x.alarms.log", altrimenti si aggiunge ".alarms.log".
 * @return 0 se il percorso entra nel buffer, -1 se e troppo lungo.
 */
static int build_events_path(const char *csv_path, char *events_path, size_t size)
{
	size_t csv_length = strlen(csv_path);
	int has_csv_extension = 0;
	if (csv_length >= 4) {
		int extension_difference = strcmp(csv_path + csv_length - 4, ".csv");
		has_csv_extension = extension_difference == 0;
	}

	int written;
	if (has_csv_extension) {
		written = snprintf(events_path, size, "%.*s.alarms.log",
				   (int)(csv_length - 4), csv_path);
	} else {
		written = snprintf(events_path, size, "%s.alarms.log", csv_path);
	}

	return written < 0 || (size_t)written >= size ? -1 : 0;
}

/**
 * Ricava il percorso CSV predefinito sostituendo l'estensione del file di log.
 * @return 0 se riesce, -1 se il nome del log non ha estensione.
 */
static int build_default_csv_path(const daemon_log_t *log, char *csv_path, size_t size)
{
	int written = snprintf(csv_path, size, "%s", log->filepath);
	if (written < 0 || (size_t)written >= size) {
		return -1;
	}
	/* Il punto deve stare nel nome del file, non in una directory. */
	char *slash = strrchr(csv_path, '/');
	char *name = slash != NULL ? slash + 1 : csv_path;
	char *extension = strrchr(name, '.');
	if (extension == NULL || extension == name) {
		return -1;
	}

	size_t prefix_length = (size_t)(extension - csv_path);
	if (prefix_length + sizeof(".csv") > size) {
		return -1;
	}
	memcpy(extension, ".csv", sizeof(".csv"));
	return 0;
}

/**
 * Mostra le opzioni disponibili e i requisiti per avviare il programma.
 * @param program Nome del programma da mostrare nell'esempio di utilizzo.
 */
static void print_usage(const char *program)
{
	printf("Uso: %s [opzioni] [agente]\n"
	       "\n"
	       "Agente: argomento posizionale oppure -H; se assente si usa ECC_HOST.\n"
	       "\n"
	       "Opzioni generali:\n"
	       "  -i, --interval secondi   intervallo nominale tra i campioni (predefinito 1)\n"
	       "  -d, --duration secondi   durata della raccolta (predefinita: fino a Ctrl+C o SIGTERM)\n"
	       "  -o file                  file CSV; se esiste viene sovrascritto (predefinito: derivato dal log)\n"
	       "  -t, --telegram           avvia anche il monitor Telegram\n"
	       "      --check              verifica connessione SNMP e sensori, poi esce senza creare file\n"
	       "  -V, --version            mostra la versione ed esce\n"
	       "  -h, --help               mostra questo aiuto\n"
	       "\n"
	       "Opzioni SNMP v3 (ogni flag ha una variabile d'ambiente equivalente):\n"
	       "  -H host                  agente SNMP, anche host:porta o udp:host:porta (ECC_HOST)\n"
	       "  -u utente                utente SNMP (SNMP_USER)\n"
	       "  -l livello               noAuthNoPriv, authNoPriv, authPriv (SNMP_SEC_LEVEL)\n"
	       "  -a protocollo            MD5, SHA, SHA-1, SHA-224, SHA-256, SHA-384, SHA-512 (SNMP_AUTH_PROTO)\n"
	       "  -A password              password di autenticazione, almeno 8 caratteri (ECC800_SNMP_AUTH_PASS)\n"
	       "  -x protocollo            DES, AES, AES-128, AES-192, AES-256 (SNMP_PRIV_PROTO)\n"
	       "  -X password              password di cifratura, almeno 8 caratteri (ECC800_SNMP_PRIV_PASS)\n"
	       "  -r numero                tentativi per richiesta (predefinito 0)\n"
	       "  -T secondi               timeout per richiesta (predefinito 1)\n"
	       "  -E engineID              context engine ID in esadecimale\n"
	       "  -m moduli                moduli MIB da caricare, separati da ':' (predefinito ALL)\n"
	       "  -M directory             directory MIB, separate da ':' (predefinita $HOME/MIB)\n"
	       "\n"
	       "I flag hanno la precedenza sulle variabili d'ambiente.\n"
	       "Le password passate con -A e -X sono visibili in ps e nella cronologia della shell:\n"
	       "preferire le variabili d'ambiente.\n"
	       "Terminare con Ctrl+C o SIGTERM.\n", program);
}

static int is_empty(const char *text)
{
	return text == NULL || text[0] == '\0';
}

/**
 * Verifica i protocolli di autenticazione e cifratura richiesti dal livello scelto.
 * @return 0 se sono validi, -1 dopo aver stampato l'errore su stderr.
 */
static int validate_snmp_protocols(const program_options_t *options)
{
	if (strcmp(options->snmp_sec_level, "noAuthNoPriv") != 0 &&
	    validate_snmp_auth_protocol(options->snmp_auth_proto) != 0)
	{
		fprintf(stderr, "Protocollo di autenticazione non valido: %s (-a)\n",
			options->snmp_auth_proto);
		return -1;
	}
	if (strcmp(options->snmp_sec_level, "authPriv") == 0 &&
	    validate_snmp_priv_protocol(options->snmp_priv_proto) != 0)
	{
		fprintf(stderr, "Protocollo di cifratura non valido: %s (-x)\n",
			options->snmp_priv_proto);
		return -1;
	}
	return 0;
}

/** Costruisce i parametri della sessione SNMP a partire dalle opzioni. */
static snmp_config_t snmp_config_from_options(const program_options_t *options)
{
	snmp_config_t config = {
		.host = options->ecc_host,
		.user = options->snmp_user,
		.sec_level = options->snmp_sec_level,
		.auth_proto = options->snmp_auth_proto,
		.auth_pass = options->snmp_auth_pass,
		.priv_proto = options->snmp_priv_proto,
		.priv_pass = options->snmp_priv_pass,
		.mib_dirs = options->mib_dir,
		.mib_modules = options->mib_modules,
		.context_engine_id = options->snmp_context_engine_id,
		.timeout_seconds = options->snmp_timeout_seconds,
		.retries = options->snmp_retries,
	};
	return config;
}

/**
 * Sceglie il percorso del CSV: quello indicato con -o, oppure quello ricavato
 * dal nome del log.
 * @param default_csv Buffer che ospita il percorso ricavato dal log.
 * @return Il percorso scelto, oppure NULL dopo aver stampato l'errore.
 */
static const char *select_csv_path(const program_options_t *options,
				   const daemon_log_t *log,
				   char *default_csv, size_t size)
{
	if (options->csv_path != NULL) {
		return options->csv_path;
	}

	int default_path_status = build_default_csv_path(log, default_csv, size);
	if (default_path_status != 0) {
		fprintf(stderr, "Nome log non valido.\n");
		return NULL;
	}
	return default_csv;
}

/**
 * Crea il file CSV, sovrascrivendo quello esistente.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver stampato l'errore.
 */
/**
 * Crea o tronca un file di output con gli stessi permessi del log (0600) e
 * FD_CLOEXEC, cosi non viene ereditato dai processi avviati con exec.
 * @return Stream aperto in scrittura, oppure NULL con errno impostato.
 */
static FILE *open_output_file(const char *path)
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

static int open_csv_file(daemon_resources_t *resources, const char *csv_path)
{
	resources->csv = open_output_file(csv_path);
	if (resources->csv == NULL) {
		perror(csv_path);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

/**
 * Scrive l'intestazione del CSV e la rende subito visibile su disco.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver stampato l'errore.
 */
static int write_csv_header(FILE *csv)
{
	int header_result = fputs(CSV_HEADER, csv);
	int header_flush = header_result == EOF ? EOF : fflush(csv);
	if (header_result == EOF || header_flush != 0) {
		perror("Scrittura intestazione CSV");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

/**
 * Registra nel log l'avvio del demone con host SNMP e percorso del CSV.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se la scrittura nel log fallisce.
 */
static int log_startup(daemon_log_t *log, const char *ecc_host, const char *csv_path)
{
	int log_status = daemon_log_write(log, "Avvio; host SNMP: %s; CSV: %s",
					  ecc_host, csv_path);
	if (log_status != 0) {
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

/**
 * Carica i MIB e apre la sessione SNMP verso la centralina.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int start_snmp_session(daemon_resources_t *resources,
			      const program_options_t *options)
{
	if (validate_snmp_protocols(options) != 0)
	{
		return report_error(resources->log, NULL,
				    "ERRORE: protocollo SNMP v3 non valido");
	}

	snmp_config_t config = snmp_config_from_options(options);
	int snmp_status = snmp_client_init(&config);
	if (snmp_status != 0)
	{
		return report_error(resources->log, NULL,
				    "ERRORE: inizializzazione SNMP fallita (vedi stderr)");
	}
	resources->snmp_started = 1;
	return EXIT_SUCCESS;
}

/**
 * Ricava il percorso del log eventi dal percorso del CSV.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int select_events_path(daemon_log_t *log, const char *csv_path,
			      char *events_path, size_t size)
{
	int path_status = build_events_path(csv_path, events_path, size);
	if (path_status != 0) {
		return report_error(log, "Percorso log allarmi troppo lungo.",
				    "ERRORE: percorso log allarmi troppo lungo");
	}
	return EXIT_SUCCESS;
}

/**
 * Crea il log eventi allarmi, sovrascrivendo quello esistente come il CSV.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE dopo aver segnalato l'errore.
 */
static int open_events_file(daemon_resources_t *resources, const char *events_path)
{
	resources->events = open_output_file(events_path);
	if (resources->events == NULL) {
		perror(events_path);
		return report_error(resources->log, NULL,
				    "ERRORE: apertura log eventi allarmi");
	}
	return EXIT_SUCCESS;
}

/** Mostra all'utente dove vengono scritti CSV, log ed eventi allarmi. */
static void print_output_paths(const char *csv_path, const daemon_log_t *log,
			       const char *events_path)
{
	printf("Eventi allarmi: %s\n", events_path);
	printf("CSV: %s\nLog: %s\n", csv_path, log->filepath);
	fflush(stdout);
}

/**
 * Chiude, nell'ordine inverso all'apertura, log eventi, sessione SNMP e CSV.
 * Le risorse non ancora aperte vengono ignorate.
 * @param exit_status Esito della raccolta.
 * @return exit_status, oppure EXIT_FAILURE se una chiusura fallisce.
 */
static int release_resources(daemon_resources_t *resources, int exit_status)
{
	if (resources->events != NULL) {
		int events_close_status = fclose(resources->events);
		resources->events = NULL;
		if (events_close_status != 0) {
			perror("Chiusura log eventi allarmi");
			exit_status = EXIT_FAILURE;
		}
	}

	if (resources->snmp_started) {
		snmp_client_close();
		resources->snmp_started = 0;
	}

	if (resources->csv != NULL) {
		int csv_close_status = fclose(resources->csv);
		resources->csv = NULL;
		if (csv_close_status != 0) {
			perror("Chiusura CSV");
			exit_status = EXIT_FAILURE;
		}
	}
	return exit_status;
}

/**
 * Chiude il file di log del demone.
 * @return exit_status, oppure EXIT_FAILURE se la chiusura fallisce.
 */
static int close_log_file(daemon_log_t *log, int exit_status)
{
	int log_close_status = daemon_log_close(log);
	if (log_close_status != 0) {
		perror("Chiusura log");
		return EXIT_FAILURE;
	}
	return exit_status;
}

/**
 * Determina il path assoluto della directory dove è installato il daemon.
 * Usa /proc/self/exe per ottenere il path assoluto dell'eseguibile corrente.
 * @param daemon_dir Buffer dove scrivere la directory (PATH_SIZE bytes).
 * @return 0 se successo, -1 altrimenti.
 */
static int get_daemon_directory(char *daemon_dir, size_t size)
{
	char exe_path[PATH_SIZE];
	ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
	if (len == -1) {
		perror("readlink(/proc/self/exe)");
		return -1;
	}

	exe_path[len] = '\0';

	/* Rimuovi il nome dell'eseguibile per ottenere la directory. */
	char *last_slash = strrchr(exe_path, '/');
	if (last_slash == NULL) {
		fprintf(stderr, "Errore: path dell'eseguibile non contiene slash\n");
		return -1;
	}

	size_t dir_len = last_slash - exe_path;
	if (dir_len >= size) {
		fprintf(stderr, "Errore: path della directory troppo lungo\n");
		return -1;
	}

	strncpy(daemon_dir, exe_path, dir_len);
	daemon_dir[dir_len] = '\0';
	return 0;
}

static void run_telegram_monitor(const char *csv_path, int control_fd,
				 const sigset_t *previous_mask)
{

	// Ignora il segnale SIGINT nel monitor Telegram per evitare che venga interrotto dal terminale padre.
	struct sigaction ignore_interrupt = {0};
	ignore_interrupt.sa_handler = SIG_IGN;
	sigemptyset(&ignore_interrupt.sa_mask);

	//configura il figlio per ignorare SIGINT
	int signal_status = sigaction(SIGINT, &ignore_interrupt, NULL);
	if (signal_status == 0)
	{
		//sostituisce la maschera dei segnali con quella precedente del padre
		signal_status = sigprocmask(SIG_SETMASK, previous_mask, NULL);
	}
	if (signal_status != 0)
	{
		perror("Configurazione segnali monitor Telegram");
		_exit(EXIT_FAILURE);
	}

	// ottieni directory del daemon
	char daemon_dir[PATH_SIZE];
	int dir_status = get_daemon_directory(daemon_dir, sizeof(daemon_dir));
	if (dir_status != 0)
	{
		perror("get_daemon_directory");
		_exit(EXIT_FAILURE);
	}

	// costruisci il path completo per l'eseguibile telegram-dashboard nella directory del daemon
	char dashboard_path[PATH_SIZE];
	int path_length = snprintf(dashboard_path, sizeof(dashboard_path),
				   "%s/telegram-dashboard", daemon_dir);
	if (path_length < 0 || (size_t)path_length >= sizeof(dashboard_path))
	{
		fprintf(stderr, "Errore: path telegram-dashboard troppo lungo\n");
		_exit(EXIT_FAILURE);
	}


	char control_fd_text[32];
	// Converte il file descriptor di controllo in stringa per passarlo come argomento a telegram-dashboard.
	snprintf(control_fd_text, sizeof(control_fd_text), "%d", control_fd);
	// Esegue l'eseguibile telegram-dashboard con gli argomenti specificati.
	execl(dashboard_path, "telegram-dashboard", csv_path,
	      TELEGRAM_CONTROL_OPTION, control_fd_text, NULL);

	// Se l'esecuzione tramite il path completo fallisce, prova a eseguire telegram-dashboard dal PATH.
	execlp("telegram-dashboard", "telegram-dashboard", csv_path,
	       TELEGRAM_CONTROL_OPTION, control_fd_text, NULL);

	perror("exec telegram-dashboard");
	_exit(EXIT_FAILURE);
}

/**
 * Lancia il monitor Telegram come processo figlio non bloccante.
 * Cerca l'eseguibile nella directory del daemon e poi nel PATH.
 * @param resources Struttura per tracciare il PID e il canale del figlio.
 * @param csv_path Percorso del file CSV da passare al monitor.
 * @param log Log daemon per registrare l'avvio.
 * @return EXIT_SUCCESS se il figlio è stato creato e l'avvio registrato;
 *         eventuali errori di exec nel figlio non sono rilevati qui.
 */
static int launch_telegram_monitor(daemon_resources_t *resources,
				   const char *csv_path, daemon_log_t *log)
{
	int control_sockets[2];
	int socket_status = socketpair(AF_UNIX, SOCK_STREAM, 0, control_sockets);
	if (socket_status != 0)
	{
		perror("Canale monitor Telegram");
		return EXIT_FAILURE;
	}

	/* Il figlio eredita SIGINT bloccato e può impostarlo come ignorato. */
	sigset_t blocked_signals;
	sigset_t previous_mask;
	sigemptyset(&blocked_signals); // Inizializza il set dei segnali bloccati come vuoto
	sigaddset(&blocked_signals, SIGINT); // Aggiunge SIGINT al set dei segnali bloccati
	/*	sigprocmask con SIG_BLOCK aggiunge i segnali di blocked_signals al set dei segnali
		bloccati del processo corrente */
	int mask_status = sigprocmask(SIG_BLOCK, &blocked_signals, &previous_mask);
	if (mask_status != 0)
	{
		perror("Blocco SIGINT");
		close(control_sockets[0]);
		close(control_sockets[1]);
		return EXIT_FAILURE;
	}

	pid_t monitor_pid = fork();
	if (monitor_pid == -1)
	{
		perror("fork() per telegram monitor");
		daemon_log_write(log, "Errore avvio monitor Telegram: fork fallito");
		close(control_sockets[0]);
		close(control_sockets[1]);
		// Ripristina la maschera dei segnali del processo padre prima di uscire.
		mask_status = sigprocmask(SIG_SETMASK, &previous_mask, NULL);
		if (mask_status != 0)
		{
			perror("Ripristino maschera segnali");
		}
		return EXIT_FAILURE;
	}

	// processo figlio telegram
	if (monitor_pid == 0)
	{
		close(control_sockets[0]);// chiudi il lato del padre del socketpair nel figlio
		/* Chiude CSV, log e socket SNMP ereditati: al figlio serve solo il canale. */
		long max_fd = sysconf(_SC_OPEN_MAX);
		if (max_fd < 0 || max_fd > 65536) {
			max_fd = 65536;
		}
		for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) {
			if (fd != control_sockets[1]) {
				close(fd);
			}
		}
		run_telegram_monitor(csv_path, control_sockets[1], &previous_mask);
	}

	close(control_sockets[1]); // chiudi il lato del figlio del socketpair nel padre
	resources->telegram_monitor_pid = monitor_pid;
	resources->telegram_control_fd = control_sockets[0];
	// ripristina la maschera dei segnali del processo padre dopo aver creato il figlio
	mask_status = sigprocmask(SIG_SETMASK, &previous_mask, NULL);
	if (mask_status != 0)
	{
		perror("Ripristino maschera segnali");
		return EXIT_FAILURE;
	}
	int log_status = daemon_log_write(log, "Monitor Telegram avviato (PID: %d)",
					  monitor_pid);
	if (log_status != 0)
	{
		fprintf(stderr, "Errore scrittura log monitor Telegram.\n");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

static int stop_telegram_monitor(daemon_resources_t *resources, int exit_status)
{
	if (resources->telegram_monitor_pid <= 0)
	{
		return exit_status;
	}

	char reason = TELEGRAM_STOP_COMPLETE;
	if (exit_status != EXIT_SUCCESS)
	{
		reason = TELEGRAM_STOP_ERROR;
	}
	else if (stopping == SIGINT)
	{
		reason = TELEGRAM_STOP_USER;
	}
	else if (stopping == SIGTERM)
	{
		reason = TELEGRAM_STOP_SIGNAL;
	}
	ssize_t sent = send(resources->telegram_control_fd, &reason, 1, MSG_NOSIGNAL);
	if (sent != 1)
	{
		perror("Notifica arresto monitor Telegram");
		exit_status = EXIT_FAILURE;
	}
	int close_status = close(resources->telegram_control_fd);
	if (close_status != 0)
	{
		perror("Chiusura canale monitor Telegram");
		exit_status = EXIT_FAILURE;
	}
	resources->telegram_control_fd = -1;

	/* Attesa con conteggio dei passi da 50 ms: non dipende dall'orologio. */
	const unsigned int max_polls = (unsigned int)TELEGRAM_SHUTDOWN_WAIT_SECONDS * 20U;
	unsigned int polls = 0;
	int child_status = 0;
	pid_t waited = 0;
	while (waited == 0)
	{
		waited = waitpid(resources->telegram_monitor_pid, &child_status, WNOHANG);
		if (waited < 0 && errno == EINTR)
		{
			waited = 0;
			continue;
		}
		if (waited != 0)
		{
			break;
		}
		if (polls >= max_polls)
		{
			fprintf(stderr, "Tempo di arresto del monitor Telegram scaduto.\n");
			break;
		}
		polls++;
		struct timespec pause = {.tv_nsec = 50000000};
		int sleep_status = nanosleep(&pause, NULL);
		if (sleep_status != 0 && errno != EINTR)
		{
			perror("Attesa monitor Telegram");
			break;
		}
	}
	if (waited == 0)
	{
		int kill_status = kill(resources->telegram_monitor_pid, SIGKILL);
		if (kill_status != 0 && errno != ESRCH)
		{
			perror("Terminazione monitor Telegram");
		}
		waited = waitpid(resources->telegram_monitor_pid, &child_status, 0);
		while (waited < 0 && errno == EINTR)
		{
			waited = waitpid(resources->telegram_monitor_pid, &child_status, 0);
		}
		exit_status = EXIT_FAILURE;
	}
	if (waited < 0)
	{
		perror("Attesa monitor Telegram");
		exit_status = EXIT_FAILURE;
	}
	else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0)
	{
		fprintf(stderr, "Monitor Telegram terminato senza confermare l'arresto.\n");
		exit_status = EXIT_FAILURE;
	}
	resources->telegram_monitor_pid = -1;
	return exit_status;
}

/**
 * Libera tutte le risorse aperte e chiude il log: ultimo passo del programma.
 * @return Lo stato di uscita finale del programma.
 */
static int finish_program(daemon_resources_t *resources, int exit_status)
{
	int released_status = release_resources(resources, exit_status);
	int closed_status = close_log_file(resources->log, released_status);
	int telegram_closed_status = stop_telegram_monitor(resources, closed_status);
	return telegram_closed_status;
}

// Funzione per analizzare le opzioni della riga di comando, ritorna un valore di tipo options_result_t
static options_result_t parse_options(int argc,
				      char **argv,
				      program_options_t *options)
{
	static const struct option long_options[] = {
		{"interval", required_argument, NULL, 'i'},
		{"duration", required_argument, NULL, 'd'},
		{"timeout", required_argument, NULL, 'T'},
		{"telegram", no_argument, NULL, 't'},
		{"check", no_argument, NULL, OPTION_CHECK},
		{"version", no_argument, NULL, 'V'},
		{"help", no_argument, NULL, 'h'},
		{NULL, 0, NULL, 0}
	};
	const char *option_string = "H:M:m:o:i:d:u:l:a:A:x:X:r:T:E:thV";
	int host_from_flag = 0;
	int option;

	// optind = 0 riinizializza getopt, utile quando la funzione viene chiamata piu volte
	optind = 0;
	while ((option = getopt_long(argc, argv, option_string, long_options, NULL)) != -1)
	{
		switch (option)
		{
		case 'H':
			options->ecc_host = optarg;
			host_from_flag = 1;
			break;
		case 'M':
			options->mib_dir = optarg;
			break;
		case 'm':
			options->mib_modules = optarg;
			break;
		case 'o':
			options->csv_path = optarg;
			break;
		case 'u':
			options->snmp_user = optarg;
			break;
		case 'l':
			options->snmp_sec_level = optarg;
			break;
		case 'a':
			options->snmp_auth_proto = optarg;
			break;
		case 'A':
			options->snmp_auth_pass = optarg;
			break;
		case 'x':
			options->snmp_priv_proto = optarg;
			break;
		case 'X':
			options->snmp_priv_pass = optarg;
			break;
		case 'E':
			options->snmp_context_engine_id = optarg;
			break;
		case 'i':
			if (parse_positive_seconds(optarg, UINT_MAX, &options->interval) != 0)
			{
				fprintf(stderr, "Intervallo non valido: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 'd':
			if (parse_positive_seconds(optarg, UINT_MAX, &options->duration) != 0)
			{
				fprintf(stderr, "Durata non valida: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 'T':
			if (parse_positive_seconds(optarg, UINT_MAX, &options->snmp_timeout_seconds) != 0)
			{
				fprintf(stderr, "Timeout non valido: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 'r':
			if (parse_non_negative_int(optarg, UINT_MAX, &options->snmp_retries) != 0)
			{
				fprintf(stderr, "Numero di tentativi non valido: %s\n", optarg);
				return OPTIONS_INVALID;
			}
			break;
		case 't':
			options->enable_telegram_monitor = 1;
			break;
		case OPTION_CHECK:
			options->check_only = 1;
			break;
		case 'V':
			printf("fusionmodule-daemon %s\n", FUSIONMODULE_MONITOR_VERSION);
			return OPTIONS_VERSION_SHOWN;
		case 'h':
			print_usage(argv[0]);
			return OPTIONS_HELP_SHOWN;
		default:
			print_usage(argv[0]);
			return OPTIONS_INVALID;
		}
	}

	if (optind < argc)
	{
		if (argc - optind > 1)
		{
			fprintf(stderr, "Troppi argomenti: indicare un solo agente.\n");
			return OPTIONS_INVALID;
		}
		if (host_from_flag)
		{
			fprintf(stderr, "Agente indicato sia con -H sia come argomento.\n");
			return OPTIONS_INVALID;
		}
		options->ecc_host = argv[optind];
	}
	return OPTIONS_OK;
}

/**
 * Verifica che tutti i parametri SNMP v3 siano stati forniti.
 * @return 0 se sono validi, -1 altrimenti dopo aver stampato l'errore.
 */
static int check_required_options(const program_options_t *options)
{
	if (is_empty(options->ecc_host))
	{
		fprintf(stderr, "Imposta l'host come argomento, con -H o con ECC_HOST.\n");
		return -1;
	}
	if (is_empty(options->snmp_user))
	{
		fprintf(stderr, "Imposta l'utente SNMP con -u o con SNMP_USER.\n");
		return -1;
	}
	if (is_empty(options->snmp_sec_level))
	{
		fprintf(stderr, "Imposta il livello di sicurezza con -l o con SNMP_SEC_LEVEL.\n");
		return -1;
	}

	const char *level = options->snmp_sec_level;
	int level_known = strcmp(level, "noAuthNoPriv") == 0 ||
			  strcmp(level, "authNoPriv") == 0 ||
			  strcmp(level, "authPriv") == 0;
	if (!level_known)
	{
		fprintf(stderr, "Livello di sicurezza non valido: %s (valori: noAuthNoPriv, authNoPriv, authPriv)\n",
			level);
		return -1;
	}

	int needs_auth = strcmp(level, "noAuthNoPriv") != 0;
	int needs_priv = strcmp(level, "authPriv") == 0;
	if (needs_auth && is_empty(options->snmp_auth_proto))
	{
		fprintf(stderr, "Imposta il protocollo di autenticazione con -a o con SNMP_AUTH_PROTO.\n");
		return -1;
	}
	if (needs_auth && is_empty(options->snmp_auth_pass))
	{
		fprintf(stderr, "Imposta la password di autenticazione con -A o con ECC800_SNMP_AUTH_PASS.\n");
		return -1;
	}
	if (needs_priv && is_empty(options->snmp_priv_proto))
	{
		fprintf(stderr, "Imposta il protocollo di cifratura con -x o con SNMP_PRIV_PROTO.\n");
		return -1;
	}
	if (needs_priv && is_empty(options->snmp_priv_pass))
	{
		fprintf(stderr, "Imposta la password di cifratura con -X o con ECC800_SNMP_PRIV_PASS.\n");
		return -1;
	}
	return 0;
}

/**
 * Se -M non e stato indicato, usa la directory $HOME/MIB.
 * @param mib_path Buffer che ospita il percorso costruito.
 * @return 0 se options->mib_dir e valida, -1 in caso di errore.
 */
static int resolve_mib_dir(program_options_t *options, char *mib_path, size_t size)
{
	if (options->mib_dir != NULL) {
		return 0;
	}

	const char *home = getenv("HOME");
	if (home == NULL || home[0] == '\0') {
		fprintf(stderr, "HOME non impostata: specifica la directory MIB con -M.\n");
		return -1;
	}

	int written = snprintf(mib_path, size, "%s/%s", home, ECC_DEFAULT_MIB_SUBDIR);
	if (written < 0 || (size_t)written >= size) {
		fprintf(stderr, "Percorso MIB troppo lungo.\n");
		return -1;
	}
	options->mib_dir = mib_path;
	return 0;
}

/**
 * Modalita --check: verifica la sessione SNMP e la lettura dei sensori, senza
 * creare CSV, log, file eventi o monitor Telegram.
 * @return EXIT_SUCCESS se tutti i sensori sono stati letti, EXIT_FAILURE altrimenti.
 */
static int run_check(const program_options_t *options)
{
	if (validate_snmp_protocols(options) != 0)
	{
		return EXIT_FAILURE;
	}

	snmp_config_t config = snmp_config_from_options(options);
	if (snmp_client_init(&config) != 0)
	{
		fprintf(stderr, "Connessione SNMP fallita: verificare host, credenziali e MIB.\n");
		return EXIT_FAILURE;
	}

	fusion_module_metrics_t metrics;
	int read_status = snmp_client_read_metrics(&metrics);
	size_t readable = 0;
	size_t failed = 0;
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
	{
		if (metrics.sensors[i].error[0] == '\0')
		{
			readable++;
		}
		else
		{
			failed++;
			printf("Sensore %s: %s\n", metrics.sensors[i].oid, metrics.sensors[i].error);
		}
	}
	snmp_client_close();

	printf("Controllo SNMP: %zu sensori letti, %zu con errore.\n", readable, failed);
	int all_readable = read_status == 0 && failed == 0;
	return all_readable ? EXIT_SUCCESS : EXIT_FAILURE;
}

/**
 * Configura il monitor, apre le risorse e avvia la raccolta delle metriche.
 * @param argc Numero di argomenti della riga di comando.
 * @param argv Argomenti della riga di comando, incluso il nome del programma.
 * @return EXIT_SUCCESS in caso di successo, EXIT_FAILURE in caso di errore.
 */
int main(int argc, char **argv)
{
	program_options_t options = {
		.ecc_host = getenv("ECC_HOST"),
		.snmp_user = getenv("SNMP_USER"),
		.snmp_sec_level = getenv("SNMP_SEC_LEVEL"),
		.snmp_auth_proto = getenv("SNMP_AUTH_PROTO"),
		.snmp_auth_pass = getenv("ECC800_SNMP_AUTH_PASS"),
		.snmp_priv_proto = getenv("SNMP_PRIV_PROTO"),
		.snmp_priv_pass = getenv("ECC800_SNMP_PRIV_PASS"),
		.snmp_timeout_seconds = ECC_SNMP_DEFAULT_TIMEOUT_SECONDS,
		.snmp_retries = ECC_SNMP_DEFAULT_RETRIES,
		.interval = 1,
		.duration = 0,
		.enable_telegram_monitor = 0,
		.check_only = 0,
	};

	options_result_t parsed = parse_options(argc, argv, &options);
	if (parsed == OPTIONS_HELP_SHOWN || parsed == OPTIONS_VERSION_SHOWN) {
		return EXIT_SUCCESS;
	}
	if (parsed == OPTIONS_INVALID) {
		return EXIT_FAILURE;
	}

	int options_status = check_required_options(&options);
	if (options_status != 0) {
		return EXIT_FAILURE;
	}

	char mib_path[PATH_SIZE];
	int mib_status = resolve_mib_dir(&options, mib_path, sizeof(mib_path));
	if (mib_status != 0) {
		return EXIT_FAILURE;
	}

	if (options.check_only) {
		return run_check(&options);
	}

	printf("pid:%d \n", getpid());

	int handlers_status = install_stop_handlers();
	if (handlers_status != 0) {
		perror("Installazione gestori segnali");
		return EXIT_FAILURE;
	}

	daemon_log_t log = {0};
	int log_open_status = daemon_log_open(&log);
	if (log_open_status != 0) {
		return EXIT_FAILURE;
	}
	daemon_resources_t resources = {
		.log = &log,
		.telegram_monitor_pid = -1,
		.telegram_control_fd = -1
	};

	char default_csv_path[sizeof(log.filepath)];
	const char *csv_path = select_csv_path(&options, &log, default_csv_path,
					       sizeof(default_csv_path));
	if (csv_path == NULL) {
		return finish_program(&resources, EXIT_FAILURE);
	}

	/* SNMP prima del CSV: se l'ECC800 non risponde non resta un CSV vuoto. */
	int snmp_status = start_snmp_session(&resources, &options);
	if (snmp_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	int csv_status = open_csv_file(&resources, csv_path);
	if (csv_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	int header_status = write_csv_header(resources.csv);
	if (header_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	int startup_status = log_startup(&log, options.ecc_host, csv_path);
	if (startup_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	char events_path[PATH_SIZE];
	int events_path_status = select_events_path(&log, csv_path, events_path,
						    sizeof(events_path));
	if (events_path_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	int events_status = open_events_file(&resources, events_path);
	if (events_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	print_output_paths(csv_path, &log, events_path);

	if (options.enable_telegram_monitor)
	{
		int telegram_status = launch_telegram_monitor(&resources, csv_path, &log);
		if (telegram_status != EXIT_SUCCESS)
		{
			return finish_program(&resources, EXIT_FAILURE);
		}
	}

	monitor_t monitor = {
		.csv = resources.csv,
		.events = resources.events,
		.log = &log,
		.interval = options.interval,
		.duration = options.duration,
		.cpu_state = CPU_LIMIT_UNKNOWN,
	};
	int prepare_status = prepare_monitor(&monitor);
	if (prepare_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	// loop di lettura
	int sampling_status = run_sampling_loop(&monitor);

	int stop_status = log_stop_reason(&log, sampling_status);
	return finish_program(&resources, stop_status);
}
