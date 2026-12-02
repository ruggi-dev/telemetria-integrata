#ifndef SNMP_METRICS_H
#define SNMP_METRICS_H

#include <stddef.h>

#include "fusion_sensors.h"

#define SNMP_TIMEOUT_MICROSECONDS 1000000L
#define SNMP_SESSION_RETRIES 0

#define SNMP_METRIC_ERROR_SIZE 256
#define SNMP_MAX_ACTIVE_ALARMS 128
#define SNMP_ALARM_TEXT_SIZE 256
#define SNMP_ALARM_TIME_SIZE 64

typedef struct {
	unsigned long index;
	int level;
	unsigned long position;
	char text[SNMP_ALARM_TEXT_SIZE];
	char time[SNMP_ALARM_TIME_SIZE];
} active_alarm_t;

typedef struct {
	const char *oid;
	const char *unit;
	double value;
	char error[SNMP_METRIC_ERROR_SIZE];
} snmp_metric_t;

typedef struct {
	snmp_metric_t sensors[FUSION_SENSOR_COUNT];
} fusion_module_metrics_t;

int snmp_client_init(const char *ecc_host,
		     const char *snmp_user,
		     const char *snmp_sec_level,
		     const char *snmp_auth_proto,
		     const char *snmp_auth_pass,
		     const char *snmp_priv_proto,
		     const char *snmp_priv_pass,
		     const char *mib_dir);

/* Validation functions for SNMP v3 protocols. */
int validate_snmp_auth_protocol(const char *proto);
int validate_snmp_priv_protocol(const char *proto);

/* Always fills all sensor names and errors, including on request failure. */
int snmp_client_read_metrics(fusion_module_metrics_t *metrics);
int snmp_client_read_alarms(active_alarm_t *alarms, size_t capacity,
			    size_t *count, char *error, size_t error_size);
void snmp_client_close(void);

#endif
