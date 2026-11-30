#include <errno.h>
#include <net-snmp/net-snmp-config.h>
#include <net-snmp/net-snmp-includes.h>
#include <stdio.h>
#include <string.h>

#include "snmp_oid.h"
#include "snmp_metrics.h"

typedef struct {
	const char *name;
	const char *unit;
	double divisor;
	u_char type;
	oid value[MAX_OID_LEN];
	size_t length;
} sensor_t;

static sensor_t sensors[FUSION_SENSOR_COUNT] = {
#define SENSOR_ENTRY(name, unit, divisor, type) {name, unit, divisor, type, {0}, 0},
	FUSION_SENSORS(SENSOR_ENTRY)
#undef SENSOR_ENTRY
};

static netsnmp_session *snmp_session;

static void initialize_metrics(fusion_module_metrics_t *metrics, const char *error)
{
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		metrics->sensors[i].oid = sensors[i].name;
		metrics->sensors[i].unit = sensors[i].unit;
		metrics->sensors[i].value = 0;
		snprintf(metrics->sensors[i].error,
			 sizeof(metrics->sensors[i].error), "%s", error);
	}
}

int snmp_client_init(const char *host, const char *community, const char *mib_dir)
{
	if (host == NULL || community == NULL || mib_dir == NULL ||
	    host[0] == '\0' || community[0] == '\0') {
		errno = EINVAL;
		return -1;
	}
	if (snmp_oid_init(mib_dir) != 0) {
		perror("Errore caricamento MIB");
		return -1;
	}
	if (netsnmp_ds_set_boolean(NETSNMP_DS_LIBRARY_ID,
				   NETSNMP_DS_LIB_DONT_PERSIST_STATE, 1)
	    != SNMPERR_SUCCESS) {
		fprintf(stderr, "Impossibile inizializzare le opzioni Net-SNMP.\n");
		return -1;
	}
	init_snmp("fusionmodule-daemon");
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		sensors[i].length = MAX_OID_LEN;
		if (snmp_parse_oid(sensors[i].name, sensors[i].value,
				   &sensors[i].length) == NULL) {
			fprintf(stderr, "OID non riconosciuto nel MIB: %s\n", sensors[i].name);
			snmp_shutdown("fusionmodule-daemon");
			return -1;
		}
	}

	netsnmp_session session;
	snmp_sess_init(&session);
	session.peername = (char *)host;
	session.version = SNMP_VERSION_2c;
	session.community = (u_char *)community;
	session.community_len = strlen(community);
	session.timeout = 1000000L;
	session.retries = 0;
	snmp_session = snmp_open(&session);
	if (snmp_session == NULL) {
		snmp_perror("Connessione SNMP");
		snmp_shutdown("fusionmodule-daemon");
		return -1;
	}
	return 0;
}

static void decode_response(fusion_module_metrics_t *metrics,
			    const netsnmp_variable_list *variable)
{
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		snmp_metric_t *metric = &metrics->sensors[i];
		if (variable == NULL) {
			snprintf(metric->error, sizeof(metric->error), "OID assente nella risposta");
			continue;
		}
		if (snmp_oid_compare(variable->name, variable->name_length,
				     sensors[i].value, sensors[i].length) != 0) {
			snprintf(metric->error, sizeof(metric->error), "OID inatteso nella risposta");
		} else if (variable->type == SNMP_NOSUCHOBJECT ||
			   variable->type == SNMP_NOSUCHINSTANCE ||
			   variable->type == SNMP_ENDOFMIBVIEW) {
			snprintf(metric->error, sizeof(metric->error), "OID non disponibile");
		} else if (variable->type != sensors[i].type ||
			   variable->val.integer == NULL) {
			snprintf(metric->error, sizeof(metric->error), "Tipo SNMP inatteso");
		} else {
			double raw = variable->type == ASN_INTEGER
				? (double)*variable->val.integer
				: (double)(unsigned long)*variable->val.integer;
			metric->value = raw / sensors[i].divisor;
			metric->error[0] = '\0';
		}
		variable = variable->next_variable;
	}
}

int snmp_client_read_metrics(fusion_module_metrics_t *metrics)
{
	if (metrics == NULL) {
		errno = EINVAL;
		return -1;
	}
	initialize_metrics(metrics, "Sessione SNMP non disponibile");
	if (snmp_session == NULL) {
		errno = EINVAL;
		return -1;
	}
	netsnmp_pdu *request = snmp_pdu_create(SNMP_MSG_GET);
	if (request == NULL) {
		initialize_metrics(metrics, "Memoria insufficiente per richiesta SNMP");
		errno = ENOMEM;
		return -1;
	}
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		if (snmp_add_null_var(request, sensors[i].value, sensors[i].length) == NULL) {
			snmp_free_pdu(request);
			initialize_metrics(metrics, "Memoria insufficiente per OID SNMP");
			errno = ENOMEM;
			return -1;
		}
	}
	netsnmp_pdu *response = NULL;
	int status = snmp_synch_response(snmp_session, request, &response);
	if (status != STAT_SUCCESS || response == NULL ||
	    response->errstat != SNMP_ERR_NOERROR) {
		const char *error = status == STAT_TIMEOUT ? "Timeout SNMP" :
			(status == STAT_SUCCESS && response != NULL
			 ? snmp_errstring(response->errstat) : "Errore comunicazione SNMP");
		initialize_metrics(metrics, error);
		if (response != NULL)
			snmp_free_pdu(response);
		return -1;
	}
	initialize_metrics(metrics, "OID assente nella risposta");
	decode_response(metrics, response->variables);
	snmp_free_pdu(response);
	return 0;
}

void snmp_client_close(void)
{
	if (snmp_session != NULL) {
		snmp_close(snmp_session);
		snmp_session = NULL;
	}
	snmp_shutdown("fusionmodule-daemon");
}
