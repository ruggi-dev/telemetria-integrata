#ifndef SNMP_METRICS_H
#define SNMP_METRICS_H

#include <stddef.h>

#include "fusion_sensors.h"

#define SNMP_METRIC_ERROR_SIZE 256

typedef struct {
	const char *oid;
	const char *unit;
	double value;
	char error[SNMP_METRIC_ERROR_SIZE];
} snmp_metric_t;

typedef struct {
	snmp_metric_t sensors[FUSION_SENSOR_COUNT];
} fusion_module_metrics_t;

int snmp_client_init(const char *host, const char *community,
		     const char *mib_dir);
/* Always fills all sensor names and errors, including on request failure. */
int snmp_client_read_metrics(fusion_module_metrics_t *metrics);
void snmp_client_close(void);

#endif
