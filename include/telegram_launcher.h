#ifndef TELEGRAM_LAUNCHER_H
#define TELEGRAM_LAUNCHER_H

#include <stddef.h>
#include "startup.h"
#include "daemon_log.h"

int get_daemon_directory(char *daemon_dir, size_t size);
void run_telegram_monitor(const char *csv_path, int control_fd, const char *cpu_sensor_oid,
			  const sigset_t *previous_mask);
int launch_telegram_monitor(daemon_resources_t *resources, const char *csv_path,
			    const char *cpu_sensor_oid, daemon_log_t *log);
int stop_telegram_monitor(daemon_resources_t *resources, int exit_status);

#endif /* TELEGRAM_LAUNCHER_H */
