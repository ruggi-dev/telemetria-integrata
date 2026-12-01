#include <errno.h>
#include <ctype.h>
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
static oid alarm_text_oid[MAX_OID_LEN];
static size_t alarm_text_oid_length;
static oid alarm_level_oid[MAX_OID_LEN];
static size_t alarm_level_oid_length;
static oid alarm_time_oid[MAX_OID_LEN];
static size_t alarm_time_oid_length;
static oid alarm_position_oid[MAX_OID_LEN];
static size_t alarm_position_oid_length;

#define ALARM_TEXT_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.2"
#define ALARM_LEVEL_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.3"
#define ALARM_TIME_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.5"
#define ALARM_POSITION_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.6"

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

static int parse_alarm_oid(const char *text, oid *value, size_t *length)
{
	*length = MAX_OID_LEN;
	return snmp_parse_oid(text, value, length) == NULL ? -1 : 0;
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
	if (parse_alarm_oid(ALARM_TEXT_OID, alarm_text_oid, &alarm_text_oid_length) != 0 ||
	    parse_alarm_oid(ALARM_LEVEL_OID, alarm_level_oid, &alarm_level_oid_length) != 0 ||
	    parse_alarm_oid(ALARM_TIME_OID, alarm_time_oid, &alarm_time_oid_length) != 0 ||
	    parse_alarm_oid(ALARM_POSITION_OID, alarm_position_oid,
			    &alarm_position_oid_length) != 0) {
		fprintf(stderr, "OID numerico della tabella allarmi non valido.\n");
		snmp_shutdown("fusionmodule-daemon");
		return -1;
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

static void set_alarm_error(char *error, size_t error_size, const char *message)
{
	if (error != NULL && error_size != 0)
		snprintf(error, error_size, "%s", message);
}

static int oid_has_prefix(const oid *value, size_t value_length,
			  const oid *prefix, size_t prefix_length)
{
	return value_length >= prefix_length &&
		snmp_oid_compare(value, prefix_length, prefix, prefix_length) == 0;
}

static int append_alarm_index(const oid *base, size_t base_length,
			      unsigned long index, oid *result, size_t *result_length)
{
	if (base_length >= MAX_OID_LEN) {
		errno = EOVERFLOW;
		return -1;
	}
	memcpy(result, base, base_length * sizeof(*result));
	result[base_length] = (oid)index;
	*result_length = base_length + 1;
	return 0;
}

static int copy_alarm_text(char *destination, size_t size,
			   const u_char *source, size_t source_length)
{
	if (source_length >= size) {
		errno = EOVERFLOW;
		return -1;
	}
	for (size_t i = 0; i < source_length; i++) {
		unsigned char character = source[i];
		destination[i] = character >= 0x20 && character != 0x7f
			? (char)character : '?';
	}
	destination[source_length] = '\0';
	return 0;
}

static int decode_alarm_time(char *destination, size_t size,
			     const netsnmp_variable_list *variable)
{
	if (variable->type != ASN_OCTET_STR || variable->val.string == NULL) {
		errno = EPROTO;
		return -1;
	}
	int printable = 1;
	for (size_t i = 0; i < variable->val_len; i++) {
		if (!isprint(variable->val.string[i])) {
			printable = 0;
			break;
		}
	}
	if (printable)
		return copy_alarm_text(destination, size, variable->val.string,
				       variable->val_len);

	if ((variable->val_len == 8 || variable->val_len == 11) &&
	    variable->val.string[0] >= 0x07 && variable->val.string[0] <= 0x27) {
		const u_char *time = variable->val.string;
		int year = (time[0] << 8) | time[1];
		int written = snprintf(destination, size, "%04d-%02u-%02u %02u:%02u:%02u",
				       year, time[2], time[3], time[4], time[5], time[6]);
		if (written < 0 || (size_t)written >= size) {
			errno = ENOSPC;
			return -1;
		}
		return 0;
	}

	errno = EPROTO;
	return -1;
}

static int read_alarm_details(unsigned long index, active_alarm_t *alarm,
			      char *error, size_t error_size)
{
	oid level_oid[MAX_OID_LEN], time_oid[MAX_OID_LEN], position_oid[MAX_OID_LEN];
	size_t level_length, time_length, position_length;
	if (append_alarm_index(alarm_level_oid, alarm_level_oid_length, index,
			       level_oid, &level_length) != 0 ||
	    append_alarm_index(alarm_time_oid, alarm_time_oid_length, index,
			       time_oid, &time_length) != 0 ||
	    append_alarm_index(alarm_position_oid, alarm_position_oid_length, index,
			       position_oid, &position_length) != 0) {
		set_alarm_error(error, error_size, "OID allarme troppo lungo");
		return -1;
	}

	netsnmp_pdu *request = snmp_pdu_create(SNMP_MSG_GET);
	if (request == NULL) {
		set_alarm_error(error, error_size, "Memoria insufficiente per richiesta allarme");
		return -1;
	}
	if (snmp_add_null_var(request, level_oid, level_length) == NULL ||
	    snmp_add_null_var(request, time_oid, time_length) == NULL ||
	    snmp_add_null_var(request, position_oid, position_length) == NULL) {
		snmp_free_pdu(request);
		set_alarm_error(error, error_size, "Memoria insufficiente per OID allarme");
		return -1;
	}

	netsnmp_pdu *response = NULL;
	int status = snmp_synch_response(snmp_session, request, &response);
	if (status != STAT_SUCCESS || response == NULL ||
	    response->errstat != SNMP_ERR_NOERROR) {
		const char *message = status == STAT_TIMEOUT ? "Timeout SNMP dettagli allarme" :
			(status == STAT_SUCCESS && response != NULL
			 ? snmp_errstring(response->errstat) : "Errore SNMP dettagli allarme");
		set_alarm_error(error, error_size, message);
		if (response != NULL)
			snmp_free_pdu(response);
		return -1;
	}

	netsnmp_variable_list *variable = response->variables;
	int valid_level = variable != NULL &&
		snmp_oid_compare(variable->name, variable->name_length,
				 level_oid, level_length) == 0 &&
		variable->type == ASN_INTEGER && variable->val.integer != NULL;
	if (valid_level) {
		alarm->level = (int)*variable->val.integer;
		variable = variable->next_variable;
	}
	int valid_time = valid_level && variable != NULL &&
		snmp_oid_compare(variable->name, variable->name_length,
				 time_oid, time_length) == 0 &&
		decode_alarm_time(alarm->time, sizeof(alarm->time), variable) == 0;
	if (valid_time)
		variable = variable->next_variable;
	int position_type_valid = variable != NULL &&
		(variable->type == ASN_INTEGER || variable->type == ASN_GAUGE ||
		 variable->type == ASN_UNSIGNED || variable->type == ASN_COUNTER ||
		 variable->type == ASN_TIMETICKS);
	int valid_position = valid_time && variable != NULL &&
		snmp_oid_compare(variable->name, variable->name_length,
				 position_oid, position_length) == 0 &&
		position_type_valid && variable->val.integer != NULL;
	if (valid_position && *variable->val.integer >= 0)
		alarm->position = (unsigned long)*variable->val.integer;
	else
		valid_position = 0;

	snmp_free_pdu(response);
	if (!valid_level || !valid_time || !valid_position) {
		set_alarm_error(error, error_size, "Tipo o OID dettaglio allarme inatteso");
		errno = EPROTO;
		return -1;
	}
	return 0;
}

int snmp_client_read_alarms(active_alarm_t *alarms, size_t capacity,
			    size_t *count, char *error, size_t error_size)
{
	if (alarms == NULL || count == NULL || error == NULL || error_size == 0 ||
	    snmp_session == NULL || alarm_text_oid_length == 0) {
		errno = EINVAL;
		set_alarm_error(error, error_size, "Parametri lettura allarmi non validi");
		return -1;
	}
	*count = 0;
	error[0] = '\0';

	oid cursor[MAX_OID_LEN];
	size_t cursor_length = alarm_text_oid_length;
	memcpy(cursor, alarm_text_oid, cursor_length * sizeof(*cursor));
	int finished = 0;
	while (!finished) {
		netsnmp_pdu *request = snmp_pdu_create(SNMP_MSG_GETNEXT);
		if (request == NULL ||
		    snmp_add_null_var(request, cursor, cursor_length) == NULL) {
			if (request != NULL)
				snmp_free_pdu(request);
			set_alarm_error(error, error_size, "Memoria insufficiente per GETNEXT allarmi");
			return -1;
		}
		netsnmp_pdu *response = NULL;
		int status = snmp_synch_response(snmp_session, request, &response);
		if (status != STAT_SUCCESS || response == NULL ||
		    response->errstat != SNMP_ERR_NOERROR) {
			const char *message = status == STAT_TIMEOUT ? "Timeout SNMP lettura allarmi" :
				(status == STAT_SUCCESS && response != NULL
				 ? snmp_errstring(response->errstat) : "Errore SNMP lettura allarmi");
			set_alarm_error(error, error_size, message);
			if (response != NULL)
				snmp_free_pdu(response);
			return -1;
		}
		netsnmp_variable_list *variable = response->variables;
		if (variable == NULL) {
			snmp_free_pdu(response);
			set_alarm_error(error, error_size, "Risposta GETNEXT allarmi vuota");
			return -1;
		}
		if (variable->type != SNMP_ENDOFMIBVIEW &&
		    snmp_oid_compare(variable->name, variable->name_length,
				     cursor, cursor_length) <= 0) {
			snmp_free_pdu(response);
			set_alarm_error(error, error_size,
					"GETNEXT allarmi non ha avanzato l'OID");
			return -1;
		}
		if (variable->type == SNMP_ENDOFMIBVIEW ||
		    !oid_has_prefix(variable->name, variable->name_length,
				    alarm_text_oid, alarm_text_oid_length)) {
			finished = 1;
		} else if (variable->type != ASN_OCTET_STR || variable->val.string == NULL ||
			   variable->name_length != alarm_text_oid_length + 1) {
			snmp_free_pdu(response);
			set_alarm_error(error, error_size, "OID o tipo testo allarme inatteso");
			return -1;
		} else {
			if (*count == capacity) {
				snmp_free_pdu(response);
				errno = ENOSPC;
				set_alarm_error(error, error_size, "Superato il limite di allarmi attivi");
				return -1;
			}
			active_alarm_t *alarm = &alarms[*count];
			memset(alarm, 0, sizeof(*alarm));
			alarm->index = (unsigned long)variable->name[alarm_text_oid_length];
			if (copy_alarm_text(alarm->text, sizeof(alarm->text),
					    variable->val.string, variable->val_len) != 0) {
				snmp_free_pdu(response);
				set_alarm_error(error, error_size, "Testo allarme troppo lungo");
				return -1;
			}
			memcpy(cursor, variable->name,
			       variable->name_length * sizeof(*cursor));
			cursor_length = variable->name_length;
			snmp_free_pdu(response);
			if (read_alarm_details(alarm->index, alarm, error, error_size) != 0)
				return -1;
			(*count)++;
			continue;
		}
		snmp_free_pdu(response);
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
