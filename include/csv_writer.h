#ifndef CSV_WRITER_H
#define CSV_WRITER_H

#include <stdio.h>
#include "alarms.h"
#include "daemon_log.h"
#include "snmp_metrics.h"

#define CSV_HEADER "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n"

int write_csv_field(FILE *file, const char *text);
int write_csv_row(FILE *file, const char *timestamp, const char *source, const char *metric, const char *value, const char *unit, const char *error);
int write_decimal_row(FILE *csv, const char *timestamp, const char *source, const char *metric, double value, const char *unit);
int write_count_row(FILE *csv, const char *timestamp, const char *metric, size_t value);
int write_system_rows(FILE *csv, const char *timestamp, double cpu_percent, double io_mbps);
int write_snmp_rows(FILE *csv, daemon_log_t *log, const char *timestamp, const fusion_module_metrics_t *metrics, int snmp_status);
int write_alarm_count_rows(FILE *csv, const char *timestamp, const alarm_counts_t *alarms);
int write_cycle_results(FILE *csv, daemon_log_t *log, const char *timestamp, double cpu_percent, double io_mbps, const fusion_module_metrics_t *metrics, const alarm_counts_t *alarms, int snmp_status);
FILE *open_output_file(const char *path);
int write_csv_header(FILE *csv);

#endif /* CSV_WRITER_H */
