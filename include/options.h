#ifndef OPTIONS_H
#define OPTIONS_H

#include <stddef.h>
#include "snmp_metrics.h"

#define PATH_SIZE 4096
#define FUSIONMODULE_MONITOR_VERSION "1.0.0"
typedef struct {
	const char *ecc_host;
	const char *snmp_user;
	const char *snmp_sec_level;
	const char *snmp_auth_proto;
	const char *snmp_auth_pass;
	const char *snmp_priv_proto;
	const char *snmp_priv_pass;
	const char *mib_dir;
	const char *mib_modules;
	const char *snmp_context_engine_id;
	const char *csv_path;
	unsigned int interval;
	unsigned int duration;
	unsigned int snmp_timeout_seconds;
	unsigned int snmp_retries;
	int enable_telegram_monitor;
	int check_only;
	const char *whitelist_path;
	int process_limit_dry_run;
	int process_limit;
	const char *cgroup_root;
	const char *cpu_limit_sensor;
} program_options_t;

typedef enum
{
	OPTIONS_OK,
	OPTIONS_HELP_SHOWN,
	OPTIONS_VERSION_SHOWN,
	OPTIONS_INVALID
} options_result_t;

/* Valore fuori dall'intervallo dei caratteri, per le opzioni solo lunghe. */
enum {
	OPTION_CHECK = 256,
	OPTION_WHITELIST,
	OPTION_PROCESS_LIMIT_DRY_RUN,
	OPTION_PROCESS_LIMIT,
	OPTION_CGROUP_ROOT,
	OPTION_CPU_SENSOR
};

void print_usage(const char *program);
int is_empty(const char *text);
int validate_snmp_protocols(const program_options_t *options);
snmp_config_t snmp_config_from_options(const program_options_t *options);
options_result_t parse_options(int argc, char **argv, program_options_t *options);
int check_required_options(const program_options_t *options);
int resolve_mib_dir(program_options_t *options, char *mib_path, size_t size);

#endif /* OPTIONS_H */
