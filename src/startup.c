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
/* Apertura dei file e avvio                                           */
/* ------------------------------------------------------------------ */

/**
 * Ricava il percorso del log eventi allarmi dal percorso del CSV:
 * "x.csv" diventa "x.alarms.log", altrimenti si aggiunge ".alarms.log".
 * @return 0 se il percorso entra nel buffer, -1 se e troppo lungo.
 */
int build_events_path(const char *csv_path, char *events_path, size_t size)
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
int build_default_csv_path(const daemon_log_t *log, char *csv_path, size_t size)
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
 * Sceglie il percorso del CSV: quello indicato con -o, oppure quello ricavato
 * dal nome del log.
 * @param default_csv Buffer che ospita il percorso ricavato dal log.
 * @return Il percorso scelto, oppure NULL dopo aver stampato l'errore.
 */
const char *select_csv_path(const program_options_t *options,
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
int open_csv_file(daemon_resources_t *resources, const char *csv_path)
{
	resources->csv = open_output_file(csv_path);
	if (resources->csv == NULL) {
		perror(csv_path);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

/**
 * Registra nel log l'avvio del demone con host SNMP e percorso del CSV.
 * @return EXIT_SUCCESS, oppure EXIT_FAILURE se la scrittura nel log fallisce.
 */
int log_startup(daemon_log_t *log, const char *ecc_host, const char *csv_path)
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
int start_snmp_session(daemon_resources_t *resources,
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
int select_events_path(daemon_log_t *log, const char *csv_path,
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
int open_events_file(daemon_resources_t *resources, const char *events_path)
{
	resources->events = open_output_file(events_path);
	if (resources->events == NULL) {
		perror(events_path);
		return report_error(resources->log, NULL,
				    "ERRORE: apertura log eventi allarmi");
	}
	return EXIT_SUCCESS;
}

/**
 * Stampa un percorso di output. Un percorso relativo viene preceduto dalla
 * cartella di lavoro, cosi' il valore mostrato indica il file anche a chi lo
 * legge da un altro terminale o dal journal.
 * @param cwd Cartella di lavoro del programma, oppure NULL per stampare i
 * percorsi relativi invariati.
 * @param path Percorso da stampare.
 */
static void print_output_path(const char *cwd, const char *path)
{
	if (cwd != NULL && path[0] != '/') {
		printf("%s/%s", cwd, path);
	} else {
		printf("%s", path);
	}
}

/** Mostra all'utente dove vengono scritti CSV, log ed eventi allarmi. */
void print_output_paths(const char *csv_path, const daemon_log_t *log,
			       const char *events_path)
{
	char cwd[PATH_SIZE];
	const char *working_dir = getcwd(cwd, sizeof(cwd));

	printf("Eventi allarmi: ");
	print_output_path(working_dir, events_path);
	printf("\nCSV: ");
	print_output_path(working_dir, csv_path);
	printf("\nLog: ");
	print_output_path(working_dir, log->filepath);
	printf("\n");
	fflush(stdout);
}

/**
 * Chiude, nell'ordine inverso all'apertura, log eventi, sessione SNMP e CSV.
 * Le risorse non ancora aperte vengono ignorate.
 * @param exit_status Esito della raccolta.
 * @return exit_status, oppure EXIT_FAILURE se una chiusura fallisce.
 */
int release_resources(daemon_resources_t *resources, int exit_status)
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
int close_log_file(daemon_log_t *log, int exit_status)
{
	int log_close_status = daemon_log_close(log);
	if (log_close_status != 0) {
		perror("Chiusura log");
		return EXIT_FAILURE;
	}
	return exit_status;
}
/**
 * Libera tutte le risorse aperte e chiude il log: ultimo passo del programma.
 * @return Lo stato di uscita finale del programma.
 */
int finish_program(daemon_resources_t *resources, int exit_status)
{
	int released_status = release_resources(resources, exit_status);
	int closed_status = close_log_file(resources->log, released_status);
	int telegram_closed_status = stop_telegram_monitor(resources, closed_status);
	return telegram_closed_status;
}

/**
 * Modalita --check: verifica la sessione SNMP e la lettura dei sensori, senza
 * creare CSV, log, file eventi o monitor Telegram.
 * @return EXIT_SUCCESS se tutti i sensori sono stati letti, EXIT_FAILURE altrimenti.
 */
int run_check(const program_options_t *options)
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

