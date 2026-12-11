#ifndef STARTUP_H
#define STARTUP_H

#include <stdio.h>
#include <sys/types.h>
#include "daemon_log.h"
#include "options.h"

/* Risorse aperte durante l'avvio, da chiudere in ordine inverso. */
typedef struct {
	daemon_log_t *log;
	FILE *csv;
	FILE *events;
	int snmp_started;
	pid_t telegram_monitor_pid;
	int telegram_control_fd;
} daemon_resources_t;

int build_events_path(const char *csv_path, char *events_path, size_t size);
int build_default_csv_path(const daemon_log_t *log, char *csv_path, size_t size);
const char *select_csv_path(const program_options_t *options, const daemon_log_t *log, char *default_csv, size_t size);
int open_csv_file(daemon_resources_t *resources, const char *csv_path);
int log_startup(daemon_log_t *log, const char *ecc_host, const char *csv_path);
int start_snmp_session(daemon_resources_t *resources, const program_options_t *options);
int select_events_path(daemon_log_t *log, const char *csv_path, char *events_path, size_t size);
int open_events_file(daemon_resources_t *resources, const char *events_path);
void print_output_paths(const char *csv_path, const daemon_log_t *log, const char *events_path);
int release_resources(daemon_resources_t *resources, int exit_status);
int close_log_file(daemon_log_t *log, int exit_status);
int finish_program(daemon_resources_t *resources, int exit_status);
int run_check(const program_options_t *options);

#endif /* STARTUP_H */
