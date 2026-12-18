#ifndef SAMPLING_H
#define SAMPLING_H

#include <time.h>
#include "monitor.h"
#include "daemon_log.h"

int update_alarms_if_due(monitor_t *monitor, const char *timestamp, const struct timespec *now);
int apply_alarm_poll(monitor_t *monitor, const char *timestamp, int alarm_status,
		     const active_alarm_t *updated, size_t updated_count, const char *alarm_error);
int read_system_counters(cpu_times_t *cpu, io_stats_t *io, struct timespec *sample_time);
int schedule_first_sample(monitor_t *monitor);
int finish_is_before_next_sample(const monitor_t *monitor);
int skip_sample(monitor_t *monitor, const char *reason);
int take_sample(monitor_t *monitor);
int write_cpu_state_event(monitor_t *monitor, const char *timestamp,
			  cpu_limit_state_t previous_state, int previous_pct);
int track_snmp_status(monitor_t *monitor, const char *timestamp, int snmp_status);
int log_snmp_errors(monitor_t *monitor, const fusion_module_metrics_t *metrics,
		    int snmp_status);
int schedule_next_sample(monitor_t *monitor, int *finished);
int prepare_monitor(monitor_t *monitor);
int run_sampling_loop(monitor_t *monitor);
int log_stop_reason(daemon_log_t *log, int exit_status);

#endif /* SAMPLING_H */
