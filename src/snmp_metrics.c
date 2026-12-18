#include <errno.h>
#include <ctype.h>
#include <net-snmp/net-snmp-config.h>
#include <net-snmp/net-snmp-includes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "snmp_oid.h"
#include "snmp_metrics.h"

#define SNMP_APP_NAME "fusionmoduled"

/* Colonne di hwActiveAlarmTable: ogni cella si indirizza con "colonna.indice". */
#define ALARM_TEXT_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.2"
#define ALARM_LEVEL_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.3"
#define ALARM_TIME_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.5"
#define ALARM_POSITION_OID ".1.3.6.1.4.1.2011.6.178.1.1.1.2.4.1.6"

/*
 * IPOTESI, non misura automatica: all'installazione l'ECC800 era avanti di
 * circa 6 h 58 min rispetto al PC (UTC+8 contro UTC+1, con circa 2 minuti di
 * deriva). Non segue ora legale ne regolazioni dell'orologio della centralina:
 * se cambiano, impostare ECC_CLOCK_OFFSET_SECONDS.
 */
#define ECC_CLOCK_OFFSET_DEFAULT_SECONDS (-(6L * 3600 + 58L * 60))

/* Numero massimo di sensori per richiesta GET, per restare in un datagramma UDP. */
#define SENSORS_PER_REQUEST 16

/* Risultati di read_next_alarm_row (oltre a -1 per errore). */
#define ALARM_TABLE_END 0
#define ALARM_ROW_FOUND 1

typedef struct {
	const char *name;
	const char *unit;
	double divisor;
	u_char type;
	oid value[MAX_OID_LEN];
	size_t length;
} sensor_t;

typedef struct {
	oid value[MAX_OID_LEN];
	size_t length;
} oid_path_t;

static sensor_t sensors[FUSION_SENSOR_COUNT] = {
#define SENSOR_ENTRY(name, unit, divisor, type) {name, unit, divisor, type, {0}, 0},
	FUSION_SENSORS(SENSOR_ENTRY)
#undef SENSOR_ENTRY
};

static netsnmp_session *snmp_session;
static oid_path_t alarm_text_column;
static oid_path_t alarm_level_column;
static oid_path_t alarm_time_column;
static oid_path_t alarm_position_column;

/* Forward declarations for protocol conversion functions. */
static oid *get_auth_proto_oid(const char *proto, size_t *oid_len);
static oid *get_priv_proto_oid(const char *proto, size_t *oid_len);

/* ------------------------------------------------------------------ */
/* Funzioni di supporto                                                */
/* ------------------------------------------------------------------ */

/**
 * Sceglie il messaggio d'errore per una richiesta SNMP non riuscita.
 * @param status Esito di snmp_synch_response.
 * @param response Risposta ricevuta, oppure NULL.
 */
static const char *request_failure_message(int status, const netsnmp_pdu *response,
					   const char *timeout_message,
					   const char *generic_message)
{
	if (status == STAT_TIMEOUT) {
		return timeout_message;
	}
	if (status == STAT_SUCCESS && response != NULL) {
		return snmp_errstring(response->errstat);
	}
	return generic_message;
}

static void set_alarm_error(char *error, size_t error_size, const char *message)
{
	if (error != NULL && error_size != 0) {
		snprintf(error, error_size, "%s", message);
	}
}

/**
 * Invia una richiesta e attende la risposta. La richiesta viene sempre
 * consumata da Net-SNMP.
 * @return 0 se arriva una risposta senza errori (da liberare con
 *         snmp_free_pdu), -1 altrimenti con il messaggio in error.
 */
static int send_alarm_request(netsnmp_pdu *request, netsnmp_pdu **response,
			      char *error, size_t error_size,
			      const char *timeout_message, const char *generic_message)
{
	*response = NULL;
	int status = snmp_synch_response(snmp_session, request, response);
	int succeeded = status == STAT_SUCCESS && *response != NULL &&
		(*response)->errstat == SNMP_ERR_NOERROR;
	if (succeeded) {
		return 0;
	}

	set_alarm_error(error, error_size,
			request_failure_message(status, *response, timeout_message,
						generic_message));
	if (*response != NULL) {
		snmp_free_pdu(*response);
		*response = NULL;
	}
	return -1;
}

static int parse_oid_path(const char *text, oid_path_t *path)
{
	path->length = MAX_OID_LEN;
	return snmp_parse_oid(text, path->value, &path->length) == NULL ? -1 : 0;
}

/**
 * Costruisce l'OID di una cella della tabella: colonna + indice dell'allarme.
 * @return 0 se riesce, -1 se l'OID supererebbe MAX_OID_LEN.
 */
static int build_cell_oid(const oid_path_t *column, unsigned long index,
			  oid_path_t *cell)
{
	if (column->length >= MAX_OID_LEN) {
		errno = EOVERFLOW;
		return -1;
	}
	memcpy(cell->value, column->value, column->length * sizeof(oid));
	cell->value[column->length] = (oid)index;
	cell->length = column->length + 1;
	return 0;
}

static int oid_has_prefix(const oid *value, size_t value_length,
			  const oid *prefix, size_t prefix_length)
{
	return value_length >= prefix_length &&
		snmp_oid_compare(value, prefix_length, prefix, prefix_length) == 0;
}

/** Vero se la variabile ricevuta ha esattamente l'OID atteso. */
static int variable_has_oid(const netsnmp_variable_list *variable,
			    const oid_path_t *expected)
{
	return variable != NULL &&
		snmp_oid_compare(variable->name, variable->name_length,
				 expected->value, expected->length) == 0;
}

static int is_numeric_type(u_char type)
{
	return type == ASN_INTEGER || type == ASN_GAUGE || type == ASN_UNSIGNED ||
		type == ASN_COUNTER || type == ASN_TIMETICKS;
}

/* ------------------------------------------------------------------ */
/* Sensori scalari                                                     */
/* ------------------------------------------------------------------ */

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

/** Scrive lo stesso errore nei soli sensori [first, first + count). */
static void set_range_error(fusion_module_metrics_t *metrics, size_t first, size_t count,
			    const char *error)
{
	for (size_t i = first; i < first + count; i++) {
		metrics->sensors[i].value = 0;
		snprintf(metrics->sensors[i].error, sizeof(metrics->sensors[i].error),
			 "%s", error);
	}
}

/**
 * Decodifica nei sensori [first, first + count) i valori di una risposta GET.
 * Le variabili devono arrivare nello stesso ordine dei sensori richiesti;
 * ogni anomalia viene scritta nell'errore del sensore corrispondente.
 */
static void decode_response(fusion_module_metrics_t *metrics, size_t first, size_t count,
			    const netsnmp_variable_list *variable)
{
	for (size_t i = first; i < first + count; i++) {
		snmp_metric_t *metric = &metrics->sensors[i];

		if (variable == NULL) {
			snprintf(metric->error, sizeof(metric->error), "OID assente nella risposta");
			continue;
		}

		int same_oid = snmp_oid_compare(variable->name, variable->name_length,
						sensors[i].value, sensors[i].length) == 0;
		int missing = variable->type == SNMP_NOSUCHOBJECT ||
			variable->type == SNMP_NOSUCHINSTANCE ||
			variable->type == SNMP_ENDOFMIBVIEW;

		if (!same_oid) {
			snprintf(metric->error, sizeof(metric->error), "OID inatteso nella risposta");
		} else if (missing) {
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

/**
 * Legge con una sola richiesta GET i sensori [first, first + count).
 * @return 0 se la risposta e valida, -1 altrimenti (errore nei soli sensori del gruppo).
 */
static int read_sensor_range(fusion_module_metrics_t *metrics, size_t first, size_t count)
{
	// Crea una richiesta SNMP di tipo GET per leggere i sensori.
	netsnmp_pdu *request = snmp_pdu_create(SNMP_MSG_GET);
	if (request == NULL) {
		set_range_error(metrics, first, count, "Memoria insufficiente per richiesta SNMP");
		errno = ENOMEM;
		return -1;
	}
	for (size_t i = first; i < first + count; i++) {
		netsnmp_variable_list *added = snmp_add_null_var(request, sensors[i].value,
								 sensors[i].length);
		if (added == NULL) {
			snmp_free_pdu(request);
			set_range_error(metrics, first, count, "Memoria insufficiente per OID SNMP");
			errno = ENOMEM;
			return -1;
		}
	}

	// Invia la request  SNMP e attende la risposta.
	netsnmp_pdu *response = NULL;
	int status = snmp_synch_response(snmp_session, request, &response);
	int succeeded = status == STAT_SUCCESS && response != NULL &&
		response->errstat == SNMP_ERR_NOERROR;
	if (!succeeded) {
		set_range_error(metrics, first, count,
				request_failure_message(status, response, "Timeout SNMP",
							"Errore comunicazione SNMP"));
		if (response != NULL) {
			snmp_free_pdu(response);
		}
		return -1;
	}

	decode_response(metrics, first, count, response->variables);
	snmp_free_pdu(response);
	return 0;
}

/**
 * Legge tutte le metriche dei sensori tramite SNMP.
 * @return 0 se tutte le letture hanno avuto successo, -1 se almeno un gruppo di sensori ha fallito.
 */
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

	initialize_metrics(metrics, "OID assente nella risposta");
	/* Un gruppo in errore non invalida i gruppi gia letti ne blocca i successivi. */
	int result = 0;
	for (size_t first = 0; first < FUSION_SENSOR_COUNT; first += SENSORS_PER_REQUEST) {
		size_t remaining = FUSION_SENSOR_COUNT - first;
		size_t count = remaining < SENSORS_PER_REQUEST ? remaining : SENSORS_PER_REQUEST;
		int range_status = read_sensor_range(metrics, first, count);
		if (range_status != 0) {
			result = -1;
		}
	}
	return result;
}

/* ------------------------------------------------------------------ */
/* Decodifica dei campi di un allarme                                  */
/* ------------------------------------------------------------------ */

/**
 * Copia un testo ricevuto via SNMP sostituendo i caratteri di controllo con '?'.
 * @return 0 se il testo entra nel buffer, -1 altrimenti.
 */
static int copy_alarm_text(char *destination, size_t size,
			   const u_char *source, size_t source_length)
{
	if (source_length >= size) {
		errno = EOVERFLOW;
		return -1;
	}
	for (size_t i = 0; i < source_length; i++) {
		unsigned char character = source[i];
		int printable = character >= 0x20 && character != 0x7f;
		destination[i] = printable ? (char)character : '?';
	}
	destination[source_length] = '\0';
	return 0;
}

/**
 * Legge l'ora dell'allarme cosi come la invia l'ECC800: testo leggibile
 * oppure formato binario DateAndTime (8 o 11 byte).
 * @return 0 se riesce, -1 se il formato non e riconosciuto.
 */
static int decode_raw_alarm_time(char *destination, size_t size,
				 const netsnmp_variable_list *variable)
{
	if (variable->type != ASN_OCTET_STR || variable->val.string == NULL) {
		errno = EPROTO;
		return -1;
	}

	int is_text = 1;
	for (size_t i = 0; i < variable->val_len; i++) {
		int printable = isprint(variable->val.string[i]);
		if (!printable) {
			is_text = 0;
			break;
		}
	}
	if (is_text) {
		return copy_alarm_text(destination, size, variable->val.string,
				       variable->val_len);
	}

	int is_date_and_time = (variable->val_len == 8 || variable->val_len == 11) &&
		variable->val.string[0] >= 0x07 && variable->val.string[0] <= 0x27;
	if (!is_date_and_time) {
		errno = EPROTO;
		return -1;
	}

	const u_char *bytes = variable->val.string;
	int year = (bytes[0] << 8) | bytes[1];
	int written = snprintf(destination, size, "%04d-%02u-%02u %02u:%02u:%02u",
			       year, bytes[2], bytes[3], bytes[4], bytes[5], bytes[6]);
	if (written < 0 || (size_t)written >= size) {
		errno = ENOSPC;
		return -1;
	}
	return 0;
}

/** Scarto, in secondi, da sommare all'ora ECC800 per ottenere l'ora del PC. */
static long ecc_clock_offset_seconds(void)
{
	const char *value = getenv("ECC_CLOCK_OFFSET_SECONDS");
	if (value == NULL || value[0] == '\0') {
		return ECC_CLOCK_OFFSET_DEFAULT_SECONDS;
	}

	char *end = NULL;
	long offset = strtol(value, &end, 10);
	return *end == '\0' ? offset : ECC_CLOCK_OFFSET_DEFAULT_SECONDS;
}

/**
 * Converte in ora locale del PC una data "AAAA-MM-GG hh:mm:ss" dell'ECC800.
 * Un testo in un altro formato resta invariato.
 */
static void apply_ecc_clock_offset(char *text, size_t size)
{
	struct tm parts = {0};
	int year;
	int month;
	int day;
	int fields = sscanf(text, "%d-%d-%d %d:%d:%d", &year, &month, &day,
			    &parts.tm_hour, &parts.tm_min, &parts.tm_sec);
	if (fields != 6) {
		return;
	}

	parts.tm_year = year - 1900;
	parts.tm_mon = month - 1;
	parts.tm_mday = day;

	/* timegm/gmtime_r servono solo per l'aritmetica sulle date, senza fuso. */
	time_t seconds = timegm(&parts);
	if (seconds == (time_t)-1) {
		return;
	}
	seconds += ecc_clock_offset_seconds();

	struct tm shifted;
	struct tm *shifted_result = gmtime_r(&seconds, &shifted);
	if (shifted_result == NULL) {
		return;
	}
	snprintf(text, size, "%04d-%02d-%02d %02d:%02d:%02d",
		 shifted.tm_year + 1900, shifted.tm_mon + 1, shifted.tm_mday,
		 shifted.tm_hour, shifted.tm_min, shifted.tm_sec);
}

/** Legge l'ora dell'allarme e la converte nell'ora locale del PC. */
static int decode_alarm_time(char *destination, size_t size,
			     const netsnmp_variable_list *variable)
{
	int raw_status = decode_raw_alarm_time(destination, size, variable);
	if (raw_status != 0) {
		return -1;
	}
	apply_ecc_clock_offset(destination, size);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Lettura della tabella allarmi                                       */
/* ------------------------------------------------------------------ */

/**
 * Estrae gravita, ora e posizione dalla risposta GET dei dettagli.
 * Le variabili devono arrivare in quest'ordine, ciascuna con l'OID atteso.
 * @return 0 se tutto e corretto, -1 se OID o tipi sono inattesi.
 */
static int extract_alarm_details(const netsnmp_variable_list *variable,
				 const oid_path_t *level_cell,
				 const oid_path_t *time_cell,
				 const oid_path_t *position_cell,
				 active_alarm_t *alarm)
{
	int has_level_oid = variable_has_oid(variable, level_cell);
	if (!has_level_oid || variable->type != ASN_INTEGER ||
	    variable->val.integer == NULL) {
		return -1;
	}
	alarm->level = (int)*variable->val.integer;

	variable = variable->next_variable;
	int has_time_oid = variable_has_oid(variable, time_cell);
	if (!has_time_oid) {
		return -1;
	}
	int time_status = decode_alarm_time(alarm->time, sizeof(alarm->time), variable);
	if (time_status != 0) {
		return -1;
	}

	variable = variable->next_variable;
	int has_position_oid = variable_has_oid(variable, position_cell);
	if (!has_position_oid) {
		return -1;
	}
	int position_is_numeric = is_numeric_type(variable->type);
	if (!position_is_numeric || variable->val.integer == NULL ||
	    *variable->val.integer < 0) {
		return -1;
	}
	alarm->position = (unsigned long)*variable->val.integer;

	return 0;
}

/**
 * Legge con una sola GET gravita, ora e posizione dell'allarme indicato.
 * @return 0 se riesce, -1 in caso di errore (messaggio in error).
 */
static int read_alarm_details(unsigned long index, active_alarm_t *alarm,
			      char *error, size_t error_size)
{
	oid_path_t level_cell;
	oid_path_t time_cell;
	oid_path_t position_cell;
	int level_oid_status = build_cell_oid(&alarm_level_column, index, &level_cell);
	int time_oid_status = -1;
	int position_oid_status = -1;
	if (level_oid_status == 0) {
		time_oid_status = build_cell_oid(&alarm_time_column, index, &time_cell);
	}
	if (time_oid_status == 0) {
		position_oid_status = build_cell_oid(&alarm_position_column, index, &position_cell);
	}
	if (position_oid_status != 0) {
		set_alarm_error(error, error_size, "OID allarme troppo lungo");
		return -1;
	}

	netsnmp_pdu *request = snmp_pdu_create(SNMP_MSG_GET);
	if (request == NULL) {
		set_alarm_error(error, error_size, "Memoria insufficiente per richiesta allarme");
		return -1;
	}
	// Aggiunge gli OID delle celle alla richiesta SNMP come variabili nulle.
	netsnmp_variable_list *level_var = snmp_add_null_var(request, level_cell.value,
							     level_cell.length);
	netsnmp_variable_list *time_var = NULL;
	netsnmp_variable_list *position_var = NULL;
	if (level_var != NULL) {
		time_var = snmp_add_null_var(request, time_cell.value, time_cell.length);
	}
	if (time_var != NULL) {
		position_var = snmp_add_null_var(request, position_cell.value,
						 position_cell.length);
	}
	if (position_var == NULL) {
		snmp_free_pdu(request);
		set_alarm_error(error, error_size, "Memoria insufficiente per OID allarme");
		return -1;
	}

	netsnmp_pdu *response;
	int details_request_status = send_alarm_request(request, &response, error, error_size,
							"Timeout SNMP dettagli allarme",
							"Errore SNMP dettagli allarme");
	if (details_request_status != 0) {
		return -1;
	}

	int details_status = extract_alarm_details(response->variables, &level_cell,
						   &time_cell, &position_cell, alarm);
	snmp_free_pdu(response);
	if (details_status != 0) {
		set_alarm_error(error, error_size, "Tipo o OID dettaglio allarme inatteso");
		errno = EPROTO;
		return -1;
	}
	return 0;
}

/**
 * Controlla la risposta a una GETNEXT sulla colonna del testo e, se contiene
 * un nuovo allarme, ne riempie indice e testo e avanza il cursore.
 * @return ALARM_ROW_FOUND, ALARM_TABLE_END oppure -1 (messaggio in error).
 */
static int inspect_alarm_row(const netsnmp_variable_list *variable, oid_path_t *cursor,
			     active_alarm_t *row, char *error, size_t error_size)
{
	if (variable == NULL) {
		set_alarm_error(error, error_size, "Risposta GETNEXT allarmi vuota");
		return -1;
	}

	int past_end = variable->type == SNMP_ENDOFMIBVIEW;
	if (!past_end) {
		int order = snmp_oid_compare(variable->name, variable->name_length,
					     cursor->value, cursor->length);
		if (order <= 0) {
			set_alarm_error(error, error_size,
					"GETNEXT allarmi non ha avanzato l'OID");
			return -1;
		}
	}

	int outside_column = past_end;
	if (!past_end) {
		int in_column = oid_has_prefix(variable->name, variable->name_length,
					       alarm_text_column.value,
					       alarm_text_column.length);
		outside_column = !in_column;
	}
	if (outside_column) {
		return ALARM_TABLE_END;
	}

	if (variable->type != ASN_OCTET_STR || variable->val.string == NULL ||
	    variable->name_length != alarm_text_column.length + 1) {
		set_alarm_error(error, error_size, "OID o tipo testo allarme inatteso");
		return -1;
	}

	memset(row, 0, sizeof(*row));
	row->index = (unsigned long)variable->name[alarm_text_column.length];
	int copy_status = copy_alarm_text(row->text, sizeof(row->text),
					  variable->val.string, variable->val_len);
	if (copy_status != 0) {
		set_alarm_error(error, error_size, "Testo allarme troppo lungo");
		return -1;
	}

	memcpy(cursor->value, variable->name, variable->name_length * sizeof(oid));
	cursor->length = variable->name_length;
	return ALARM_ROW_FOUND;
}

/**
 * Chiede alla tabella la riga successiva a quella indicata dal cursore.
 * @return ALARM_ROW_FOUND (cursor e row aggiornati), ALARM_TABLE_END oppure -1.
 */
static int read_next_alarm_row(oid_path_t *cursor, active_alarm_t *row,
			       char *error, size_t error_size)
{
	netsnmp_pdu *request = snmp_pdu_create(SNMP_MSG_GETNEXT);
	if (request == NULL ||
	    snmp_add_null_var(request, cursor->value, cursor->length) == NULL) {
		if (request != NULL) {
			snmp_free_pdu(request);
		}
		set_alarm_error(error, error_size, "Memoria insufficiente per GETNEXT allarmi");
		return -1;
	}

	netsnmp_pdu *response;
	int next_request_status = send_alarm_request(request, &response, error, error_size,
						     "Timeout SNMP lettura allarmi",
						     "Errore SNMP lettura allarmi");
	if (next_request_status != 0) {
		return -1;
	}

	int row_status = inspect_alarm_row(response->variables, cursor, row,
					   error, error_size);
	snmp_free_pdu(response);
	return row_status;
}

/*
 * Scorre la colonna del testo con GETNEXT, partendo dalla sua radice: ogni
 * risposta contiene l'indice dell'allarme successivo, e la scansione termina
 * quando l'OID restituito esce dalla colonna. Per ogni allarme trovato una GET
 * legge gravita, ora e posizione.
 */
int snmp_client_read_alarms(active_alarm_t *alarms, size_t capacity,
			    size_t *count, char *error, size_t error_size)
{
	if (alarms == NULL || count == NULL || error == NULL || error_size == 0 ||
	    snmp_session == NULL || alarm_text_column.length == 0) {
		errno = EINVAL;
		set_alarm_error(error, error_size, "Parametri lettura allarmi non validi");
		return -1;
	}
	*count = 0;
	error[0] = '\0';

	oid_path_t cursor = alarm_text_column;
	active_alarm_t row;
	int row_status = read_next_alarm_row(&cursor, &row, error, error_size);

	while (row_status == ALARM_ROW_FOUND) {
		if (*count == capacity) {
			errno = ENOSPC;
			set_alarm_error(error, error_size, "Superato il limite di allarmi attivi");
			return -1;
		}
		int details_status = read_alarm_details(row.index, &row, error, error_size);
		if (details_status != 0) {
			return -1;
		}

		alarms[*count] = row;
		(*count)++;
		row_status = read_next_alarm_row(&cursor, &row, error, error_size);
	}

	return row_status == ALARM_TABLE_END ? 0 : -1;
}


/** Traduce gli OID dei sensori e degli allarmi usando i MIB caricati*/
static int parse_all_oids(void)
{
	// per ogni sensore
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) 
	{
		sensors[i].length = MAX_OID_LEN;
		// parsing dell'OID del sensore usando la libreria Net-SNMP
		oid *parse_result = snmp_parse_oid(sensors[i].name, sensors[i].value,
						   &sensors[i].length);
		if (parse_result == NULL) {
			fprintf(stderr, "OID non riconosciuto nel MIB: %s\n", sensors[i].name);
			return -1;
		}
	}

	// allarmi
	// parsing dell'OID della colonna del testo degli allarmi
	int text_path_status = parse_oid_path(ALARM_TEXT_OID, &alarm_text_column);
	int level_path_status = -1;
	int time_path_status = -1;
	int position_path_status = -1;
	if (text_path_status == 0) {
		level_path_status = parse_oid_path(ALARM_LEVEL_OID, &alarm_level_column);
	}
	if (level_path_status == 0) {
		time_path_status = parse_oid_path(ALARM_TIME_OID, &alarm_time_column);
	}
	if (time_path_status == 0) {
		position_path_status = parse_oid_path(ALARM_POSITION_OID,
						      &alarm_position_column);
	}
	if (position_path_status != 0) {
		fprintf(stderr, "OID numerico della tabella allarmi non valido.\n");
		return -1;
	}
	return 0;
}

/**
 * Converte il nome testuale del protocollo di autenticazione SNMP v3
 * nell'OID corrispondente di Net-SNMP.
 * @param proto Nome del protocollo (es. "MD5", "SHA", "SHA-1", "SHA-224", "SHA-256", "SHA-384", "SHA-512")
 * @return Puntatore all'OID, oppure NULL se protocollo non riconosciuto.
 */
int validate_snmp_auth_protocol(const char *proto)
{
	if (proto == NULL || proto[0] == '\0') {
		return -1;
	}

	size_t oid_len = 0;
	oid *auth_oid = get_auth_proto_oid(proto, &oid_len);
	if (auth_oid == NULL) {
		fprintf(stderr, "Protocollo di autenticazione non riconosciuto: %s\n", proto);
		fprintf(stderr, "Protocolli supportati (da Net-SNMP): MD5, SHA, SHA-1, SHA-224, SHA-256, SHA-384, SHA-512\n");
		return -1;
	}
	return 0;
}

/**
 * Verifica se il protocollo di encryption SNMP v3 è supportato.
 * @param proto Nome del protocollo (es. "DES", "AES", "AES-128", "AES-192", "AES-256")
 * @return 0 se supportato, -1 altrimenti con messaggio di errore su stderr.
 */
int validate_snmp_priv_protocol(const char *proto)
{
	if (proto == NULL || proto[0] == '\0') {
		return -1;
	}

	size_t oid_len = 0;
	oid *priv_oid = get_priv_proto_oid(proto, &oid_len);
	if (priv_oid == NULL) {
		fprintf(stderr, "Protocollo di encryption non riconosciuto: %s\n", proto);
		fprintf(stderr, "Protocolli supportati (da Net-SNMP): DES, AES, AES-128, AES-192, AES-256\n");
		return -1;
	}
	return 0;
}

/**
 * Converte il nome testuale del protocollo di autenticazione SNMP v3
 * nell'OID corrispondente di Net-SNMP.
 * @param proto Nome del protocollo (es. "MD5", "SHA", "SHA-1", "SHA-224", "SHA-256", "SHA-384", "SHA-512")
 * @return Puntatore all'OID, oppure NULL se protocollo non riconosciuto.
 */
static oid *get_auth_proto_oid(const char *proto, size_t *oid_len)
{
	if (proto == NULL || proto[0] == '\0') {
		return NULL;
	}
	
	if (strcmp(proto, "MD5") == 0) {
		*oid_len = USM_AUTH_PROTO_MD5_LEN;
		return usmHMACMD5AuthProtocol;
	}
	if (strcmp(proto, "SHA") == 0 || strcmp(proto, "SHA-1") == 0) {
		*oid_len = USM_AUTH_PROTO_SHA_LEN;
		return usmHMACSHA1AuthProtocol;
	}
	if (strcmp(proto, "SHA-224") == 0 || strcmp(proto, "SHA224") == 0) {
		*oid_len = 10;
		return usmHMAC128SHA224AuthProtocol;
	}
	if (strcmp(proto, "SHA-256") == 0 || strcmp(proto, "SHA256") == 0) {
		*oid_len = 10;
		return usmHMAC192SHA256AuthProtocol;
	}
	if (strcmp(proto, "SHA-384") == 0 || strcmp(proto, "SHA384") == 0) {
		*oid_len = 10;
		return usmHMAC256SHA384AuthProtocol;
	}
	if (strcmp(proto, "SHA-512") == 0 || strcmp(proto, "SHA512") == 0) {
		*oid_len = 10;
		return usmHMAC384SHA512AuthProtocol;
	}
	
	fprintf(stderr, "Protocollo di autenticazione non riconosciuto: %s\n", proto);
	fprintf(stderr, "Protocolli supportati: MD5, SHA, SHA-1, SHA-224, SHA-256, SHA-384, SHA-512\n");
	return NULL;
}

/**
 * Converte il nome testuale del protocollo di encryption SNMP v3
 * nell'OID corrispondente di Net-SNMP.
 * @param proto Nome del protocollo (es. "DES", "AES", "AES-192", "AES-256")
 * @return Puntatore all'OID, oppure NULL se protocollo non riconosciuto.
 */
static oid *get_priv_proto_oid(const char *proto, size_t *oid_len)
{
	if (proto == NULL || proto[0] == '\0') {
		return NULL;
	}
	
	if (strcmp(proto, "DES") == 0) {
		*oid_len = USM_PRIV_PROTO_DES_LEN;
		return usmDESPrivProtocol;
	}
	if (strcmp(proto, "AES") == 0 || strcmp(proto, "AES-128") == 0 ||
	    strcmp(proto, "AES128") == 0) {
		*oid_len = USM_PRIV_PROTO_AES_LEN;
		return usmAESPrivProtocol;
	}
	if (strcmp(proto, "AES-192") == 0 || strcmp(proto, "AES192") == 0) {
		*oid_len = sizeof(usmAES192PrivProtocol) / sizeof(oid);
		return usmAES192PrivProtocol;
	}
	if (strcmp(proto, "AES-256") == 0 || strcmp(proto, "AES256") == 0) {
		*oid_len = sizeof(usmAES256PrivProtocol) / sizeof(oid);
		return usmAES256PrivProtocol;
	}
	
	fprintf(stderr, "Protocollo di encryption non riconosciuto: %s\n", proto);
	fprintf(stderr, "Protocolli supportati: DES, AES, AES-128, AES-192, AES-256\n");
	return NULL;
}

/**
 * Inizializza la sessione SNMP v3 con autenticazione e/o encryption.
 * Supporta i livelli di sicurezza:
 * - noAuthNoPriv: nessuna autenticazione, nessuna encryption
 * - authNoPriv: con autenticazione, senza encryption
 * - authPriv: con autenticazione e encryption
 * @return 0 se successo, -1 altrimenti.
 */
int snmp_client_init(const snmp_config_t *config)
{
	const char *host = config->host;
	const char *snmp_user = config->user;
	const char *snmp_sec_level = config->sec_level;
	const char *snmp_auth_proto = config->auth_proto;
	const char *snmp_auth_pass = config->auth_pass;
	const char *snmp_priv_proto = config->priv_proto;
	const char *snmp_priv_pass = config->priv_pass;
	const char *mib_dir = config->mib_dirs;
	unsigned int timeout_seconds = config->timeout_seconds > 0 ? config->timeout_seconds : ECC_SNMP_DEFAULT_TIMEOUT_SECONDS;
	unsigned int retries = config->retries;

	if (host == NULL || snmp_user == NULL || snmp_sec_level == NULL ||
	    mib_dir == NULL || host[0] == '\0' || snmp_user[0] == '\0' ||
	    snmp_sec_level[0] == '\0' || mib_dir[0] == '\0')
		{
		errno = EINVAL;
		return -1;
	}

	int mib_status = snmp_oid_init(mib_dir, config->mib_modules);
	if (mib_status != 0) {
		perror("Errore caricamento MIB");
		return -1;
	}
	
	// imposta l'opzione per non salvare lo stato persistente di Net-SNMP. In questo modo Net-snmp non 
	// legge e non salva le sue impostazioni e il suo stato su file, ma solo in memoria 
	// durante l'esecuzione del programma
	int persist_status = netsnmp_ds_set_boolean(NETSNMP_DS_LIBRARY_ID,
						    NETSNMP_DS_LIB_DONT_PERSIST_STATE, 1);
	if (persist_status != SNMPERR_SUCCESS) {
		fprintf(stderr, "Impossibile inizializzare le opzioni Net-SNMP.\n");
		return -1;
	}

	// inizializza la libreria SNMP e legge tutte le MIB disponibili;
	// l'output diagnostico di Net-SNMP su stderr viene soppresso per non
	// riempire il journal all'avvio (gli errori nostri restano su stderr).
	snmp_disable_stderrlog();
	init_snmp(SNMP_APP_NAME);
	int oid_status = parse_all_oids();
	if (oid_status != 0) {
		snmp_shutdown(SNMP_APP_NAME);
		return -1;
	}

	/* Configurazione sessione SNMP v3 */
	netsnmp_session session;
	snmp_sess_init(&session);
	session.peername = (char *)host;
	session.version = SNMP_VERSION_3;
	session.timeout = timeout_seconds * 1000000L;
	session.retries = (int)retries;

	/* Username (obbligatorio per SNMPv3) */
	session.securityName = (char *)snmp_user;
	session.securityNameLen = strlen(snmp_user);

	/* Determine security level and validate parameters */
	int sec_level_int = 0;
	if (strcmp(snmp_sec_level, "noAuthNoPriv") == 0) {
		session.securityLevel = SNMP_SEC_LEVEL_NOAUTH;
		sec_level_int = SNMP_SEC_LEVEL_NOAUTH;
	}
	else if (strcmp(snmp_sec_level, "authNoPriv") == 0) {
		session.securityLevel = SNMP_SEC_LEVEL_AUTHNOPRIV;
		sec_level_int = SNMP_SEC_LEVEL_AUTHNOPRIV;

		if (snmp_auth_proto == NULL || snmp_auth_pass == NULL ||
		    snmp_auth_proto[0] == '\0' || snmp_auth_pass[0] == '\0') {
			fprintf(stderr, "Per authNoPriv, sono richiesti SNMP_AUTH_PROTO e ECC800_SNMP_AUTH_PASS.\n");
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}
	}
	else if (strcmp(snmp_sec_level, "authPriv") == 0) {
		session.securityLevel = SNMP_SEC_LEVEL_AUTHPRIV;
		sec_level_int = SNMP_SEC_LEVEL_AUTHPRIV;

		if (snmp_auth_proto == NULL || snmp_auth_pass == NULL ||
		    snmp_priv_proto == NULL || snmp_priv_pass == NULL ||
		    snmp_auth_proto[0] == '\0' || snmp_auth_pass[0] == '\0' ||
		    snmp_priv_proto[0] == '\0' || snmp_priv_pass[0] == '\0') {
			fprintf(stderr, "Per authPriv, sono richiesti SNMP_AUTH_PROTO, ECC800_SNMP_AUTH_PASS, SNMP_PRIV_PROTO, ECC800_SNMP_PRIV_PASS.\n");
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}
	}
	else {
		fprintf(stderr, "Livello di sicurezza SNMP non riconosciuto: %s\n", snmp_sec_level);
		fprintf(stderr, "Valori validi: noAuthNoPriv, authNoPriv, authPriv\n");
		snmp_shutdown(SNMP_APP_NAME);
		return -1;
	}

	/* Configurazione autenticazione (se richiesta) */
	if (sec_level_int == SNMP_SEC_LEVEL_AUTHNOPRIV || sec_level_int == SNMP_SEC_LEVEL_AUTHPRIV) {
		size_t auth_oid_len = 0;
		// parsing dell'OID del protocollo di autenticazione usando la libreria Net-SNMP
		oid *auth_proto_oid = get_auth_proto_oid(snmp_auth_proto, &auth_oid_len);
		if (auth_proto_oid == NULL) {
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}

		session.securityAuthProto = auth_proto_oid;
		session.securityAuthProtoLen = auth_oid_len;
		session.securityAuthKeyLen = USM_AUTH_KU_LEN;
		
		size_t auth_pass_len = strlen(snmp_auth_pass);

		// generazione della chiave di autenticazione usando la password fornita
		int auth_key_status = generate_Ku(session.securityAuthProto,
						  session.securityAuthProtoLen,
						  (u_char *)snmp_auth_pass, auth_pass_len,
						  session.securityAuthKey,
						  &session.securityAuthKeyLen);
		if (auth_key_status != SNMPERR_SUCCESS)
		{
			fprintf(stderr, "Errore generazione chiave di autenticazione (verifica -A/ECC800_SNMP_AUTH_PASS: almeno 8 caratteri).\n");
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}
	}

	/* Configurazione encryption (se richiesta) */
	if (sec_level_int == SNMP_SEC_LEVEL_AUTHPRIV) {
		size_t priv_oid_len = 0;
		// seleziona l'OID Net-SNMP del protocollo di cifratura.
		oid *priv_proto_oid = get_priv_proto_oid(snmp_priv_proto, &priv_oid_len);
		if (priv_proto_oid == NULL) {
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}

		session.securityPrivProto = priv_proto_oid;
		session.securityPrivProtoLen = priv_oid_len;
		session.securityPrivKeyLen = USM_PRIV_KU_LEN;
		
		// generazione della chiave di cifratura usando la password fornita
		size_t priv_pass_len = strlen(snmp_priv_pass);
		int priv_key_status = generate_Ku(session.securityAuthProto,
						  session.securityAuthProtoLen,
						  (u_char *)snmp_priv_pass, priv_pass_len,
						  session.securityPrivKey,
						  &session.securityPrivKeyLen);
		if (priv_key_status != SNMPERR_SUCCESS)
		{
			fprintf(stderr, "Errore generazione chiave di encryption.\n");
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}
	}

	/* Apertura della sessione */
	u_char *context_engine_id = NULL;
	size_t context_engine_id_len = 0;
	size_t context_engine_id_offset = 0;
	if (config->context_engine_id != NULL && config->context_engine_id[0] != '\0') {
		int hex_status = snmp_hex_to_binary(&context_engine_id, &context_engine_id_len,
						    &context_engine_id_offset, 1,
						    config->context_engine_id);
		if (hex_status != 1 || context_engine_id_offset == 0) {
			fprintf(stderr, "Context engine ID (-E) non valido: atteso un valore esadecimale.\n");
			free(context_engine_id);
			snmp_shutdown(SNMP_APP_NAME);
			return -1;
		}
		session.contextEngineID = context_engine_id;
		session.contextEngineIDLen = context_engine_id_offset;
	}

	snmp_session = snmp_open(&session);
	free(context_engine_id);
	if (snmp_session == NULL) {
		snmp_perror("Connessione SNMP v3");
		snmp_shutdown(SNMP_APP_NAME);
		return -1;
	}
	
	return 0;
}

void snmp_client_close(void)
{
	if (snmp_session != NULL) {
		snmp_close(snmp_session);
		snmp_session = NULL;
	}
	snmp_shutdown(SNMP_APP_NAME);
}
