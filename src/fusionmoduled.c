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
#include "cgroup_limit.h"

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
		.whitelist_path = PROCESS_WHITELIST_DEFAULT_PATH,
		.process_limit_dry_run = 0,
		.process_limit = 0,
		.cgroup_root = CGROUP_ROOT_DEFAULT,
		.cpu_limit_sensor = CPU_LIMIT_TEMPERATURE_SENSOR_OID,
	};

	options_result_t parse_options_res = parse_options(argc, argv, &options);
	if (parse_options_res == OPTIONS_HELP_SHOWN || parse_options_res == OPTIONS_VERSION_SHOWN) {
		return EXIT_SUCCESS;
	}
	if (parse_options_res == OPTIONS_INVALID) {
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

	if (options.process_limit && geteuid() != 0) {
		fprintf(stderr, "--process-limit richiede i privilegi di root.\n");
		return EXIT_FAILURE;
	}

	printf("pid: %d\n", getpid());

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

	/*
	 * Whitelist e limitazione prima di avviare telegram-dashboard: il daemon
	 * si sposta nella slice protetta e il figlio la eredita.
	 */
	process_whitelist_t whitelist = {0};
	int whitelist_loaded = 0;
	if (options.process_limit_dry_run || options.process_limit)
	{
		whitelist_loaded = whitelist_load(options.whitelist_path, &whitelist, &log) == 0;
	}
	const char *limit_root = NULL;
	if (options.process_limit)
	{
		limit_root = cgroup_limit_setup("/proc", options.cgroup_root, whitelist_loaded, &log);
	}

	if (options.enable_telegram_monitor)
	{
		// Crea processo figlio per telegram
		int telegram_status = launch_telegram_monitor(&resources, csv_path,
							      options.cpu_limit_sensor, &log);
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
		.cpu_sensor_oid = options.cpu_limit_sensor,
	};
	monitor.whitelist = whitelist_loaded ? &whitelist : NULL;
	monitor.cgroup_root = limit_root;
	monitor.applied_limit_pct = limit_root != NULL ? CGROUP_LIMIT_PCT_NORMAL : -1;

	// Prepara il monitor leggendo le metriche iniziali e calcolando la prima scadenza di campionamento.
	int prepare_status = prepare_monitor(&monitor);
	if (prepare_status != EXIT_SUCCESS)
	{
		return finish_program(&resources, EXIT_FAILURE);
	}

	/* La sessione SNMP passa al thread lettore fino al suo arresto. */
	snmp_reader_t snmp_reader;
	// Avvia il thread lettore SNMP per raccogliere metriche e allarmi in background.
	int reader_status = initialize_snmp_reader(&snmp_reader, options.interval, ALARM_POLL_SECONDS);
	if (reader_status != 0)
	{
		perror("Avvio thread lettore SNMP");
		return finish_program(&resources, EXIT_FAILURE);
	}
	monitor.reader = &snmp_reader;

	// loop di lettura
	int sampling_status = run_sampling_loop(&monitor);

	/* Il thread va fermato prima che release_resources chiuda la sessione SNMP. */
	snmp_reader_stop(&snmp_reader);
	monitor.reader = NULL;

	/* Nessun limite deve sopravvivere al daemon. */
	if (monitor.cgroup_root != NULL)
	{
		cgroup_limit_apply(monitor.cgroup_root, CGROUP_LIMIT_PCT_NORMAL, &log);
		monitor.cgroup_root = NULL;
	}

	monitor.whitelist = NULL;
	whitelist_free(&whitelist);

	int stop_status = log_stop_reason(&log, sampling_status);
	return finish_program(&resources, stop_status);
}
