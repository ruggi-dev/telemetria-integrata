#ifndef SNMP_METRICS_H
#define SNMP_METRICS_H

#include <stddef.h>

#include "fusion_sensors.h"

/* Valori predefiniti per le richieste SNMP, usati quando non si passano opzioni. */

/* Timeout di una singola richiesta SNMP, in secondi (deve essere > 0). */
#define ECC_SNMP_DEFAULT_TIMEOUT_SECONDS 1U

/* Numero di ritentativi per richiesta dopo il primo tentativo fallito (0 = nessun ritentativo). */
#define ECC_SNMP_DEFAULT_RETRIES 0U

/* Sottocartella di $HOME con i file MIB, usata quando non si passa -M. */
#define ECC_DEFAULT_MIB_SUBDIR "MIB/ecc800"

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
	const char *oid; // OID del sensore SNMP
	const char *unit; // Unità di misura del sensore
	double value; // Valore letto dal sensore
	char error[SNMP_METRIC_ERROR_SIZE]; // Messaggio di errore della lettura del sensore
} snmp_metric_t;

typedef struct {
	snmp_metric_t sensors[FUSION_SENSOR_COUNT]; // Metriche dei sensori lette tramite SNMP
} fusion_module_metrics_t;

/*
 * Parametri della sessione SNMP v3. host, user, sec_level e mib_dirs sono obbligatori
 * (NULL o vuoti fanno fallire snmp_client_init con EINVAL). timeout_seconds a 0 usa
 * ECC_SNMP_DEFAULT_TIMEOUT_SECONDS; retries è valido anche a 0, quindi non viene sostituito.
 */
typedef struct {
	const char *host;
	const char *user;
	const char *sec_level;
	const char *auth_proto;
	const char *auth_pass;
	const char *priv_proto;
	const char *priv_pass;
	const char *mib_dirs;
	const char *mib_modules;
	const char *context_engine_id;
	unsigned int timeout_seconds;
	unsigned int retries;
} snmp_config_t;

int snmp_client_init(const snmp_config_t *config);

/* Validation functions for SNMP v3 protocols. */
int validate_snmp_auth_protocol(const char *proto);
int validate_snmp_priv_protocol(const char *proto);

/* Always fills all sensor names and errors, including on request failure. */
int snmp_client_read_metrics(fusion_module_metrics_t *metrics);
int snmp_client_read_alarms(active_alarm_t *alarms, size_t capacity,
			    size_t *count, char *error, size_t error_size);
void snmp_client_close(void);

#endif
