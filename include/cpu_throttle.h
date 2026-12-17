#ifndef CPU_THROTTLE_H
#define CPU_THROTTLE_H

#include "monitor.h"
#include "snmp_metrics.h"

int metrics_get_sensor_value(const fusion_module_metrics_t *metrics, const char *sensor_oid, double *value);
/* Vero se sensor_oid e uno dei sensori configurati in FUSION_SENSORS. */
int cpu_limit_sensor_valid(const char *sensor_oid);
int contains_ignore_case(const char *haystack, const char *needle);
int temperature_alarm_is_active(monitor_t *monitor);
int enforce_missing_sensor_policy(monitor_t *monitor);
int choose_cpu_state(monitor_t *monitor, const fusion_module_metrics_t *metrics, const char *timestamp);
/* Nome dello stato CPU ("normale", "limitazione leggera", ...); NULL se non valido. */
const char *cpu_limit_state_name(cpu_limit_state_t state);
int debug_cpu_state(monitor_t *monitor, const char *timestamp);
int update_cpu_state(monitor_t *monitor, const fusion_module_metrics_t *metrics, const char *timestamp);

#endif /* CPU_THROTTLE_H */
