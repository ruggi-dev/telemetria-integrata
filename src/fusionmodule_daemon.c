#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cli.h"
#include "daemon_log.h"
#include "metrics.h"
#include "snmp_metrics.h"

#define DEFAULT_HOST "172.29.2.30"
#define PATH_SIZE 4096

static volatile sig_atomic_t stopping;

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
	if (stderr_message != NULL)
		fprintf(stderr, "%s\n", stderr_message);
	if (daemon_log_write(log, "%s", log_message) != 0)
		fprintf(stderr, "Errore scrittura log\n");
	return EXIT_FAILURE;
}

/**
 * Richiede l'arresto ordinato del monitor quando arriva un segnale.
 * @param signal_number Numero del segnale ricevuto.
 */
static void handle_stop_signal(int signal_number)
{
	(void)signal_number;
	stopping = 1;
}

/**
 * Scrive un campo CSV tra virgolette, raddoppiando quelle presenti nel testo.
 * @param file File CSV aperto in scrittura.
 * @param text Testo del campo.
 * @return 0 se la scrittura riesce, -1 in caso di errore.
 */
static int write_csv_field(FILE *file, const char *text)
{
	if (fputc('"', file) == EOF)
		return -1;

	for (const char *p = text; *p != '\0'; p++) {
		if (*p == '"' && fputc('"', file) == EOF)
			return -1;
		if (fputc(*p, file) == EOF)
			return -1;
	}

	return fputc('"', file) == EOF ? -1 : 0;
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

	for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (i != 0 && fputc(',', file) == EOF)
			return -1;
		if (write_csv_field(file, fields[i]) != 0)
			return -1;
	}

	return fputc('\n', file) == EOF ? -1 : 0;
}

/**
 * Formatta la data e l'ora locali correnti con precisione al millisecondo.
 * @param buffer Destinazione della stringa.
 * @param size Dimensione disponibile in byte.
 * @return 0 se la formattazione riesce, -1 in caso di errore.
 */
static int format_current_timestamp(char *buffer, size_t size)
{
	struct timespec now;
	struct tm local;
	char date[32];

	if (clock_gettime(CLOCK_REALTIME, &now) != 0)
		return -1;
	if (localtime_r(&now.tv_sec, &local) == NULL)
		return -1;
	if (strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local) == 0)
		return -1;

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
	int result;

	do {
		result = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, deadline, NULL);
	} while (result == EINTR && !stopping);

	if (result != 0 && !(result == EINTR && stopping)) {
		errno = result;
		return -1;
	}

	return 0;
}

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
	if (metrics_read_cpu(cpu) != 0)
		return -1;
	if (metrics_read_io(io) != 0)
		return -1;
	return clock_gettime(CLOCK_MONOTONIC, sample_time);
}

/**
 * Avanza la scadenza, saltando gli intervalli persi durante un ciclo lento.
 * @param deadline Scadenza da aggiornare sull'orologio monotono.
 * @param interval Intervallo nominale tra i campioni in secondi.
 * @param now Istante al termine del ciclo.
 * @return 0 se la scadenza e valida, -1 in caso di overflow.
 */
static int advance_deadline(struct timespec *deadline, unsigned int interval,
			    const struct timespec *now)
{
	int overflow = __builtin_add_overflow(deadline->tv_sec, interval,
					      &deadline->tv_sec);
	if (overflow)
		return -1;

	double delay = seconds_between(deadline, now);
	while (delay >= interval) {
		overflow = __builtin_add_overflow(deadline->tv_sec, interval,
						  &deadline->tv_sec);
		if (overflow)
			return -1;
		delay = seconds_between(deadline, now);
	}
	return 0;
}

/**
 * Salva nel CSV le metriche di un ciclo e registra gli eventuali errori SNMP.
 * @param csv File CSV aperto in scrittura.
 * @param log Log in cui registrare gli errori.
 * @param timestamp Data e ora associate al ciclo.
 * @param cpu_percent Utilizzo della CPU in percentuale.
 * @param io_mbps Velocita di lettura e scrittura dei dischi in MB/s.
 * @param metrics Letture ed eventuali errori dei sensori SNMP.
 * @param snmp_status Esito della richiesta SNMP; 0 indica successo.
 * @return 0 se il salvataggio riesce, -1 in caso di errore di scrittura.
 */
static int write_cycle_results(FILE *csv, daemon_log_t *log, const char *timestamp,
			       double cpu_percent, double io_mbps,
			       const fusion_module_metrics_t *metrics,
			       int snmp_status)
{
	char number[64];

	snprintf(number, sizeof(number), "%.6f", cpu_percent);
	if (write_csv_row(csv, timestamp, "system", "cpu_usage", number, "%", "") != 0)
		return -1;

	snprintf(number, sizeof(number), "%.6f", io_mbps);
	if (write_csv_row(csv, timestamp, "system", "io_throughput", number, "MB/s", "") != 0)
		return -1;

	if (snmp_status != 0 &&
	    daemon_log_write(log, "ERRORE SNMP: %s", metrics->sensors[0].error) != 0)
		return -1;

	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		const snmp_metric_t *metric = &metrics->sensors[i];
		const char *value = "";

		if (metric->error[0] == '\0') {
			snprintf(number, sizeof(number), "%.6f", metric->value);
			value = number;
		} else if (snmp_status == 0 &&
			   daemon_log_write(log, "ERRORE SNMP %s: %s",
					    metric->oid, metric->error) != 0) {
			return -1;
		}

		if (write_csv_row(csv, timestamp, "snmp", metric->oid, value,
				  metric->unit, metric->error) != 0)
			return -1;
	}

	return fflush(csv) == 0 ? 0 : -1;
}

/**
 * Raccoglie periodicamente le metriche locali e SNMP fino all'arresto.
 * @param csv File CSV aperto in scrittura.
 * @param csv_path Percorso del CSV da mostrare all'avvio.
 * @param log Log in cui registrare eventi ed errori.
 * @param interval Intervallo nominale tra i campioni in secondi.
 * @param duration Durata in secondi, oppure 0 per una raccolta senza limite.
 * @return EXIT_SUCCESS all'arresto normale, EXIT_FAILURE in caso di errore.
 */
static int run_monitor(FILE *csv, const char *csv_path, daemon_log_t *log,
		       unsigned int interval, unsigned int duration)
{
	cpu_times_t previous_cpu, current_cpu;
	io_stats_t previous_io, current_io;
	struct timespec previous_time, current_time, deadline, finish;

	// Lettura iniziale delle metriche di sistema e del tempo corrente
	if (read_system_counters(&previous_cpu, &previous_io, &previous_time) != 0) {
		return report_error(log, "Impossibile leggere le metriche iniziali.",
				    "ERRORE: lettura metriche iniziali");
	}

	printf("CSV: %s\nLog: %s\n", csv_path, log->filepath);
	fflush(stdout);

	deadline = previous_time;
	finish = previous_time;

	int deadline_overflow =
		__builtin_add_overflow(deadline.tv_sec, interval, &deadline.tv_sec);

	int finish_overflow = 0;
	if (!deadline_overflow && duration != 0) {
		finish_overflow =
			__builtin_add_overflow(finish.tv_sec, duration, &finish.tv_sec);
	}

	if (deadline_overflow || finish_overflow) {
		return report_error(log, "Scadenza di campionamento non valida.",
				    "ERRORE: scadenza di campionamento non valida");
	}
	int exit_status = EXIT_SUCCESS;

	while (!stopping) {
		int finish_before_sample = 0;
		if (duration != 0) {
			double time_after_finish = seconds_between(&finish, &deadline);
			finish_before_sample = time_after_finish > 0;
		}
		const struct timespec *next_wakeup = finish_before_sample ? &finish : &deadline;
		if (wait_for_deadline(next_wakeup) != 0) {
			perror("Attesa campione");
			exit_status = EXIT_FAILURE;
			break;
		}
		if (stopping || finish_before_sample)
			break;

		char timestamp[64];
		if (read_system_counters(&current_cpu, &current_io, &current_time) != 0 ||
		    format_current_timestamp(timestamp, sizeof(timestamp)) != 0) {
			exit_status = report_error(
				log, "Errore lettura metriche di sistema o orologio.",
				"ERRORE: lettura metriche di sistema o orologio");
			break;
		}

		double elapsed_seconds = seconds_between(&previous_time, &current_time);
		if (elapsed_seconds <= 0) {
			fprintf(stderr, "Intervallo di campionamento non valido.\n");
			exit_status = EXIT_FAILURE;
			break;
		}

		double cpu_percent = metrics_cpu_usage_percent(&previous_cpu, &current_cpu);
		double io_mbps = metrics_io_throughput_mbps(&previous_io, &current_io,
							     elapsed_seconds);
		if (!isfinite(cpu_percent) || !isfinite(io_mbps)) {
			exit_status = report_error(
				log, "Contatori di sistema non validi o topologia dischi cambiata.",
				"ERRORE: contatori di sistema non validi o topologia dischi cambiata");
			break;
		}

		previous_cpu = current_cpu;
		previous_io = current_io;
		previous_time = current_time;

		fusion_module_metrics_t metrics;
		int snmp_status = snmp_client_read_metrics(&metrics);
		if (write_cycle_results(csv, log, timestamp, cpu_percent, io_mbps,
					&metrics, snmp_status) != 0) {
			perror("Scrittura CSV o log");
			exit_status = EXIT_FAILURE;
			break;
		}

		struct timespec now;
		if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
			perror("clock_gettime");
			exit_status = EXIT_FAILURE;
			break;
		}
		if (duration != 0 && seconds_between(&finish, &now) >= 0)
			break;
		if (advance_deadline(&deadline, interval, &now) != 0) {
			exit_status = report_error(log, "Scadenza di campionamento non valida.",
						   "ERRORE: scadenza di campionamento non valida");
			break;
		}
	}

	if (daemon_log_write(log, "Arresto: %s",
			     exit_status == EXIT_SUCCESS ? "completato" : "errore") != 0) {
		fprintf(stderr, "Errore scrittura log\n");
		exit_status = EXIT_FAILURE;
	}
	return exit_status;
}

/**
 * Mostra le opzioni disponibili e i requisiti per avviare il programma.
 * @param program Nome del programma da mostrare nell'esempio di utilizzo.
 */
static void print_usage(const char *program)
{
	printf("Uso: %s [-H host] [-M directory_mib] [-o nuovo_file_csv]\n"
	       "       [-c community] [-i intervallo_secondi] [-d durata_secondi] [-h]\n"
	       "Community: -c oppure ECC_COMMUNITY; -c ha la precedenza.\n"
	       "Intervallo predefinito: 1 secondo; durata predefinita: illimitata.\n"
	       "Terminare con Ctrl+C o SIGTERM.\n", program);
}

/**
 * Scrive l'intestazione, apre la sessione SNMP e avvia il monitor.
 * @param csv File CSV aperto in scrittura.
 * @param csv_path Percorso del file CSV.
 * @param log Log aperto.
 * @param host Indirizzo della centralina.
 * @param community Community SNMPv2c.
 * @param mib_dir Directory dei MIB.
 * @param interval Intervallo nominale tra i campioni in secondi.
 * @param duration Durata in secondi, oppure 0 per una raccolta senza limite.
 * @return EXIT_SUCCESS all'arresto normale, EXIT_FAILURE in caso di errore.
 */
static int run_monitor_with_snmp(FILE *csv, const char *csv_path, daemon_log_t *log,
				 const char *host, const char *community, const char *mib_dir,
				 unsigned int interval, unsigned int duration)
{
	if (fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n", csv) == EOF ||
	    fflush(csv) != 0) {
		perror("Scrittura intestazione CSV");
		return EXIT_FAILURE;
	}

	if (daemon_log_write(log, "Avvio; host SNMP: %s; CSV: %s", host, csv_path) != 0)
		return EXIT_FAILURE;

	if (snmp_client_init(host, community, mib_dir) != 0) {
		return report_error(log, NULL,
				    "ERRORE: inizializzazione SNMP fallita (vedi stderr)");
	}

	int exit_status = run_monitor(csv, csv_path, log, interval, duration);
	snmp_client_close();
	return exit_status;
}

/**
 * Apre il CSV, avvia il monitor e chiude il file al termine.
 * @param log Log aperto.
 * @param csv_path Percorso del CSV, oppure NULL per usare quello predefinito.
 * @param host Indirizzo della centralina.
 * @param community Community SNMPv2c.
 * @param mib_dir Directory dei MIB.
 * @param interval Intervallo nominale tra i campioni in secondi.
 * @param duration Durata in secondi, oppure 0 per una raccolta senza limite.
 * @return EXIT_SUCCESS all'arresto normale, EXIT_FAILURE in caso di errore.
 */
static int run_monitor_with_csv(daemon_log_t *log, const char *csv_path,
				const char *host, const char *community, const char *mib_dir,
				unsigned int interval, unsigned int duration)
{
	char default_csv[sizeof(log->filepath)];
	if (csv_path == NULL) {
		snprintf(default_csv, sizeof(default_csv), "%s", log->filepath);
		char *extension = strrchr(default_csv, '.');
		if (extension == NULL) {
			fprintf(stderr, "Nome log non valido.\n");
			return EXIT_FAILURE;
		}
		memcpy(extension, ".csv", 5);
		csv_path = default_csv;
	}

	FILE *csv = fopen(csv_path, "wx");
	if (csv == NULL) {
		perror(csv_path);
		return EXIT_FAILURE;
	}

	int exit_status = run_monitor_with_snmp(csv, csv_path, log, host, community,
						mib_dir, interval, duration);
	if (fclose(csv) != 0) {
		perror("Chiusura CSV");
		exit_status = EXIT_FAILURE;
	}
	return exit_status;
}

/**
 * Configura il monitor, apre le risorse e avvia la raccolta delle metriche.
 * @param argc Numero di argomenti della riga di comando.
 * @param argv Argomenti della riga di comando, incluso il nome del programma.
 * @return EXIT_SUCCESS in caso di successo, EXIT_FAILURE in caso di errore.
 */
int main(int argc, char **argv)
{
	const char *host = DEFAULT_HOST;
	const char *mib_dir = NULL;
	const char *csv_path = NULL;
	const char *community = getenv("ECC_COMMUNITY");
	unsigned int interval = 1;
	unsigned int duration = 0;
	int option = getopt(argc, argv, "H:M:o:c:i:d:h");

	while (option != -1) {
		switch (option) {
		case 'H':
			host = optarg;
			break;
		case 'M':
			mib_dir = optarg;
			break;
		case 'o':
			csv_path = optarg;
			break;
		case 'c':
			community = optarg;
			break;
		case 'i':
			if (parse_positive_seconds(optarg, UINT_MAX, &interval) != 0) {
				fprintf(stderr, "Intervallo non valido: %s\n", optarg);
				return EXIT_FAILURE;
			}
			break;
		case 'd':
			if (parse_positive_seconds(optarg, UINT_MAX, &duration) != 0) {
				fprintf(stderr, "Durata non valida: %s\n", optarg);
				return EXIT_FAILURE;
			}
			break;
		case 'h':
			print_usage(argv[0]);
			return EXIT_SUCCESS;
		default:
			print_usage(argv[0]);
			return EXIT_FAILURE;
		}
		option = getopt(argc, argv, "H:M:o:c:i:d:h");
	}

	if (optind != argc || host[0] == '\0') {
		fprintf(stderr, "Argomenti non validi.\n");
		return EXIT_FAILURE;
	}

	if (community == NULL || community[0] == '\0') {
		fprintf(stderr, "Imposta la community con -c o nella variabile ECC_COMMUNITY.\n");
		return EXIT_FAILURE;
	}

	char mib_path[PATH_SIZE];
	if (mib_dir == NULL) {
		const char *home = getenv("HOME");
		if (home == NULL || home[0] == '\0') {
			fprintf(stderr, "HOME non impostata: specifica la directory MIB con -M.\n");
			return EXIT_FAILURE;
		}
		int n = snprintf(mib_path, sizeof(mib_path), "%s/MIB", home);
		if (n < 0 || (size_t)n >= sizeof(mib_path)) {
			fprintf(stderr, "Percorso MIB troppo lungo.\n");
			return EXIT_FAILURE;
		}
		mib_dir = mib_path;
	}

	struct sigaction action = {0};
	action.sa_handler = handle_stop_signal; // Quando ricevi SIGINT o SIGTERM, richiedi l'arresto
	sigemptyset(&action.sa_mask); // Non bloccare altri segnali durante l'esecuzione del gestore
	if (sigaction(SIGINT, &action, NULL) != 0 ||
	    sigaction(SIGTERM, &action, NULL) != 0) {
		perror("Installazione gestori segnali");
		return EXIT_FAILURE;
	}

	//Avvia il logging del daemon
	daemon_log_t log = {0};
	if (daemon_log_open(&log) != 0)
		return EXIT_FAILURE;

	int exit_status = run_monitor_with_csv(&log, csv_path, host, community, mib_dir,
					       interval, duration);
	if (daemon_log_close(&log) != 0) {
		perror("Chiusura log");
		exit_status = EXIT_FAILURE;
	}
	return exit_status;
}
