#include <curl/curl.h>
#include <errno.h>
#include <inttypes.h>
#include <json-c/json.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "fusion_sensors.h"
#include "telegram_control.h"

#define RESPONSE_SIZE 65536
#define DASHBOARD_SIZE 4096
#define ALARM_HISTORY_LIMIT 10
#define ALARM_HISTORY_ENTRY_SIZE 768
#define ALARM_HISTORY_SIZE (ALARM_HISTORY_LIMIT * ALARM_HISTORY_ENTRY_SIZE + 128)

static const char command_help[] =
	"📋 Comandi disponibili:\n"
	"/temperatura - temperature aggiornate\n"
	"/alimentazione - alimentazione aggiornata\n"
	"/sistema - CPU e I/O aggiornati\n"
	"/allarmi - ultimi eventi di allarme\n"
	"/dashboard - ultimo campione completo\n"
	"/aiuto - mostra i comandi";

enum {
	CSV_TIMESTAMP,
	CSV_SOURCE,
	CSV_METRIC,
	CSV_VALUE,
	CSV_UNIT,
	CSV_ERROR,
	CSV_FIELDS
};

enum {
	SYSTEM_CPU,
	SYSTEM_IO,
	SYSTEM_METRIC_COUNT
};

enum {
	ALARM_CRITICAL,
	ALARM_MAJOR,
	ALARM_MINOR,
	ALARM_COUNT_METRIC_COUNT
};

static const char *alarm_count_metrics[] = {
	"alarms_critical", "alarms_major", "alarms_minor"
};

enum {
	SENSOR_PSU_START = 6,
	SENSOR_ENVIRONMENT_START = 8,
	SENSOR_UPS_START = 10
};

typedef enum {
	TELEGRAM_ERROR = -1,
	TELEGRAM_ACCEPTED = 0,
	TELEGRAM_MESSAGE_NOT_FOUND = 1
} telegram_result_t;

static const char *sensor_oids[] = {
#define SENSOR_OID(name, unit, divisor, type) name, //Macro temporanea
	FUSION_SENSORS(SENSOR_OID) //Intera lista di sensori
#undef SENSOR_OID
};

static const char *sensor_labels[] = {
	"Mandata aria 4121", "Mandata aria 4122",
	"Ritorno aria 4121", "Ritorno aria 4122",
	"Corridoio freddo 4121", "Corridoio freddo 4122",
	"Potenza PSU 4121", "Potenza PSU 4122",
	"Sensore ambiente 4123", "Sensore ambiente 4124",
	"Potenza UPS 4118", "Potenza UPS 4119",
	"Carico UPS 4118", "Carico UPS 4119",
	"Potenza uscita DC 111"
};

typedef struct {
	char value[64];
	char unit[32];
	int available;
} dashboard_value_t;

typedef struct {
	char timestamp[64];
	dashboard_value_t values[FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT +
				 ALARM_COUNT_METRIC_COUNT];
} dashboard_sample_t;

typedef enum {
	VIEW_NONE,
	VIEW_TEMPERATURE,
	VIEW_POWER,
	VIEW_SYSTEM
} dashboard_view_t;

typedef struct {
	dashboard_view_t view;
	int64_t message_id;
	int pending;
	double next_send;
} live_view_t;

typedef struct {
	int active;
	int64_t update_id;
	size_t position;
	char text[ALARM_HISTORY_SIZE];
} history_delivery_t;

typedef struct {
	dashboard_sample_t current;
	size_t next_row;
} csv_reader_t;

typedef struct {
	char data[RESPONSE_SIZE];
	size_t length;
} response_t;

typedef struct {
	int connected;
	int announced;
	int outage_pending;
	char failure_reason[128];
	double retry_after_until;
} telegram_connection_t;

static volatile sig_atomic_t stopping;
static int shutdown_control_fd = -1;
static int monotonic_seconds(double *seconds);

static int daemon_control_pending(void)
{
	if (stopping) {
		return 1;
	}
	if (shutdown_control_fd < 0) {
		return 0;
	}
	char reason;
	ssize_t received = recv(shutdown_control_fd, &reason, 1, MSG_PEEK | MSG_DONTWAIT);
	if (received >= 0) {
		return 1;
	}
	return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
}

// Funzione per validare le etichette dei sensori prima di iniziare il ciclo principale.
static int validate_sensor_labels(void)
{
	size_t label_count = sizeof(sensor_labels) / sizeof(sensor_labels[0]);
	if (label_count != FUSION_SENSOR_COUNT) {
		fprintf(stderr, "Il numero di sensori e di etichette non corrisponde.\n");
		return -1;
	}
	if (label_count < SENSOR_UPS_START) {
		fprintf(stderr, "Il catalogo dei sensori non contiene tutti i gruppi previsti.\n");
		return -1;
	}
	return 0;
}

static void handle_stop_signal(int signal_number)
{
	stopping = signal_number;
}

static int parse_csv_line(char *line, char *fields[CSV_FIELDS])
{
	char *cursor = line;

	for (size_t i = 0; i < CSV_FIELDS; i++) {
		if (*cursor != '"') {
			return -1;
		}
		cursor++;
		char *destination = cursor;
		fields[i] = destination;
		int closed = 0;
		while (*cursor != '\0') {
			if (*cursor == '"') {
				cursor++;
				if (*cursor != '"') {
					closed = 1;
					break;
				}
			}
			*destination++ = *cursor++;
		}
		if (!closed) {
			return -1;
		}
		char delimiter = *cursor;
		char expected_delimiter = i + 1 == CSV_FIELDS ? '\n' : ',';
		if (delimiter != expected_delimiter) {
			return -1;
		}
		*destination = '\0';
		cursor++;
	}
	return *cursor == '\0' ? 0 : -1;
}

static int copy_text(char *destination, size_t size, const char *source)
{
	int length = snprintf(destination, size, "%s", source);
	return length < 0 || (size_t)length >= size ? -1 : 0;
}

static int read_csv_row(csv_reader_t *reader, char *line,
			dashboard_sample_t *sample)
{
	char *fields[CSV_FIELDS];
	int status = parse_csv_line(line, fields);
	if (status != 0) {
		return -1;
	}

	if (strcmp(fields[CSV_SOURCE], "alarm") == 0) {
		int valid_event = strcmp(fields[CSV_METRIC], "NUOVO") == 0 ||
			strcmp(fields[CSV_METRIC], "RIENTRATO") == 0;
		return valid_event && fields[CSV_VALUE][0] != '\0' &&
			fields[CSV_ERROR][0] == '\0' ? 0 : -1;
	}

	int is_system = strcmp(fields[CSV_SOURCE], "system") == 0;
	int is_cpu = strcmp(fields[CSV_METRIC], "cpu_usage") == 0;
	if (is_system && is_cpu) {
		if (reader->next_row != 0) {
			return -1;
		}
		memset(&reader->current, 0, sizeof(reader->current));
		reader->next_row = 0;
		status = copy_text(reader->current.timestamp, sizeof(reader->current.timestamp),
				   fields[CSV_TIMESTAMP]);
		if (status != 0) {
			return -1;
		}
	}

	size_t row = reader->next_row;
	const size_t total_rows = FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT +
		ALARM_COUNT_METRIC_COUNT;
	if (row >= total_rows) {
		return -1;
	}
	int timestamp_matches = strcmp(fields[CSV_TIMESTAMP], reader->current.timestamp) == 0;
	if (!timestamp_matches) {
		return -1;
	}
	if (row == SYSTEM_CPU && (!is_system || !is_cpu)) {
		return -1;
	}
	if (row == SYSTEM_IO) {
		int is_io = strcmp(fields[CSV_METRIC], "io_throughput") == 0;
		if (!is_system || !is_io) {
			return -1;
		}
	}
	if (row >= SYSTEM_METRIC_COUNT &&
	    row < SYSTEM_METRIC_COUNT + FUSION_SENSOR_COUNT) {
		int is_snmp = strcmp(fields[CSV_SOURCE], "snmp") == 0;
		const char *expected_oid = sensor_oids[row - SYSTEM_METRIC_COUNT];
		int oid_matches = strcmp(fields[CSV_METRIC], expected_oid) == 0;
		if (!is_snmp || !oid_matches) {
			return -1;
		}
	} else if (row >= SYSTEM_METRIC_COUNT + FUSION_SENSOR_COUNT) {
		size_t alarm_index = row - SYSTEM_METRIC_COUNT - FUSION_SENSOR_COUNT;
		int is_system = strcmp(fields[CSV_SOURCE], "system") == 0;
		if (!is_system || strcmp(fields[CSV_METRIC],
					 alarm_count_metrics[alarm_index]) != 0) {
			return -1;
		}
	}

	dashboard_value_t *value = &reader->current.values[row];
	if (fields[CSV_ERROR][0] == '\0') {
		char *end;
		errno = 0;
		double number = strtod(fields[CSV_VALUE], &end);
		int invalid_number = errno != 0 || end == fields[CSV_VALUE] ||
			*end != '\0' || !isfinite(number);
		if (invalid_number) {
			return -1;
		}
		status = copy_text(value->value, sizeof(value->value), fields[CSV_VALUE]);
		if (status != 0) {
			return -1;
		}
		status = copy_text(value->unit, sizeof(value->unit), fields[CSV_UNIT]);
		if (status != 0) {
			return -1;
		}
		value->available = 1;
	} else if (fields[CSV_VALUE][0] != '\0') {
		return -1;
	}

	reader->next_row++;
	if (reader->next_row == total_rows) {
		*sample = reader->current;
		reader->next_row = 0;
		return 1;
	}
	return 0;
}

/* Rilegge le righe incomplete dopo il prossimo flush del daemon. */
static int read_available_samples(FILE *csv, csv_reader_t *reader,
				  dashboard_sample_t *latest, int *updated)
{
	char *line = NULL; // Buffer per leggere le righe del CSV.
	size_t capacity = 0; // Capacità iniziale del buffer per le righe del CSV.
	int result = 0;
	*updated = 0;
	clearerr(csv);// Pulisce eventuali errori precedenti sul file CSV.

	off_t position = ftello(csv); // Salva la posizione corrente nel file CSV per eventuale ripristino.
	struct stat file_info;
	if (position < 0) {
		perror("Controllo CSV");
		return -1;
	}
	int file_status = fstat(fileno(csv), &file_info);// Ottiene informazioni sul file e le salva in file_info.
	if (file_status != 0) {
		perror("Controllo CSV");
		return -1;
	}
	// Controlla se il file CSV è stato troncato rispetto alla posizione salvata.
if (S_ISREG(file_info.st_mode)) // Controlla se il file è un file regolare.
{
    if (file_info.st_size < position) // Controlla se il file è stato troncato rispetto alla posizione salvata.
	{
        fprintf(stderr, "Il CSV e stato troncato: riavvia la dashboard.\n");
        return -1;
    }
}
	ssize_t length = getline(&line, &capacity, csv);
	while (length >= 0) 
	{
		if (length == 0 || line[length - 1] != '\n') {
			if (fseeko(csv, position, SEEK_SET) != 0) // Ripristina la posizione nel file CSV in caso di riga incompleta.
			{
				perror("Ripristino posizione CSV");
				result = -1;
			}
			break;
		}
		int row_result = read_csv_row(reader, line, latest);
		switch (row_result) {
		case -1:
			fprintf(stderr, "Riga CSV non valida o campione incompleto.\n");
			result = -1;
			break;
		case 0:
			break;
		case 1:
			*updated = 1;
			break;
		default:
			fprintf(stderr, "Esito di lettura CSV inatteso: %d.\n", row_result);
			result = -1;
			break;
		}
		if (result != 0) {
			break;
		}
		position = ftello(csv);
		if (position < 0) {
			perror("Posizione CSV");
			result = -1;
			break;
		}
		length = getline(&line, &capacity, csv);
	}
	if (ferror(csv)) {
		perror("Lettura CSV");
		result = -1;
	}
	free(line);
	return result;
}

static int append_text(char *buffer, size_t size, size_t *used,
		       const char *format, ...)
{
	va_list args;
	va_start(args, format);
	int length = vsnprintf(buffer + *used, size - *used, format, args);
	va_end(args);
	if (length < 0 || (size_t)length >= size - *used) {
		return -1;
	}
	*used += (size_t)length;
	return 0;
}

static int format_alarm_entry(char *buffer, size_t size, char *fields[CSV_FIELDS])
{
	const char marker[] = " | ora ECC800: ";
	const char *time_marker = NULL;
	for (const char *match = strstr(fields[CSV_VALUE], marker);
	     match != NULL; match = strstr(match + 1, marker)) {
		time_marker = match;
	}
	int is_returned = strcmp(fields[CSV_METRIC], "RIENTRATO") == 0;
	const char *start = "non disponibile";
	const char *description_end = fields[CSV_VALUE] + strlen(fields[CSV_VALUE]);
	if (time_marker != NULL) {
		start = time_marker + sizeof(marker) - 1;
		description_end = time_marker;
		const char *position = NULL;
		for (const char *match = strstr(fields[CSV_VALUE], " | posizione ");
		     match != NULL && match < time_marker;
		     match = strstr(match + 1, " | posizione ")) {
			position = match;
		}
		if (!is_returned && position != NULL) {
			const char *detected = strstr(position, " | rilevato: ");
			if (detected != NULL && detected < time_marker) {
				description_end = detected;
			}
		}
		if (*start == '\0') {
			start = "non disponibile";
		}
	}
	char description[ALARM_HISTORY_ENTRY_SIZE];
	size_t description_length = (size_t)(description_end - fields[CSV_VALUE]);
	if (description_length >= sizeof(description)) {
		return -1;
	}
	memcpy(description, fields[CSV_VALUE], description_length);
	description[description_length] = '\0';

	char *index = description;
	char *level = strstr(index, " | ");
	char *text = level != NULL ? strstr(level + 3, " | ") : NULL;
	if (level != NULL && text != NULL && index[0] == '#') {
		*level = '\0';
		level += 3;
		*text = '\0';
		text += 3;
	} else {
		index = NULL;
		level = NULL;
		text = description;
	}

	char *position = NULL;
	for (char *match = strstr(text, " | posizione "); match != NULL;
	     match = strstr(match + 1, " | posizione ")) {
		position = match;
	}
	if (position != NULL) {
		char *number = position + strlen(" | posizione ");
		int valid_position = *number != '\0';
		for (char *p = number; *p != '\0'; p++) {
			if (*p < '0' || *p > '9') {
				valid_position = 0;
			}
		}
		if (valid_position) {
			*position = '\0';
			position = number;
		} else {
			position = NULL;
		}
	}

	const char *indicator = "⚪";
	if (is_returned) {
		indicator = "🟢";
	} else if (level != NULL && strcmp(level, "Critical") == 0) {
		indicator = "🔴";
	} else if (level != NULL && strcmp(level, "Major") == 0) {
		indicator = "🟠";
	} else if (level != NULL && strcmp(level, "Minor") == 0) {
		indicator = "🟡";
	} else if (level != NULL && strcmp(level, "Warning") == 0) {
		indicator = "🔵";
	}

	size_t used = 0;
	if (append_text(buffer, size, &used, "%s %s", indicator, fields[CSV_METRIC]) != 0 ||
	    (level != NULL && append_text(buffer, size, &used, " · %s", level) != 0) ||
	    (index != NULL && append_text(buffer, size, &used, " · %s", index) != 0) ||
	    append_text(buffer, size, &used, "\n%s\nInizio ECC800: %s", text, start) != 0 ||
	    (position != NULL && append_text(buffer, size, &used, "\nPosizione: %s", position) != 0) ||
	    (is_returned && append_text(buffer, size, &used, "\nRientro rilevato: %s",
					fields[CSV_TIMESTAMP]) != 0) ||
	    (!is_returned && time_marker == NULL &&
	     append_text(buffer, size, &used, "\nRilevato: %s", fields[CSV_TIMESTAMP]) != 0)) {
		return -1;
	}
	return 0;
}

static int format_alarm_history(const char *csv_path, char *buffer, size_t size)
{
	char entries[ALARM_HISTORY_LIMIT][ALARM_HISTORY_ENTRY_SIZE] = {{0}};
	size_t count = 0;
	size_t next = 0;
	FILE *csv = fopen(csv_path, "r");
	if (csv == NULL) {
		perror("Apertura CSV per storico allarmi");
		return -1;
	}

	char *line = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&line, &capacity, csv);
	if (length < 0 ||
	    strcmp(line, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") != 0) {
		fprintf(stderr, "Intestazione CSV non valida per lo storico allarmi.\n");
		free(line);
		fclose(csv);
		return -1;
	}

	char *fields[CSV_FIELDS];
	int status = 0;
	while ((length = getline(&line, &capacity, csv)) >= 0) {
		if (length == 0 || line[length - 1] != '\n') {
			break;
		}
		if (parse_csv_line(line, fields) != 0) {
			status = -1;
			break;
		}
		if (strcmp(fields[CSV_SOURCE], "alarm") != 0) {
			continue;
		}
		int valid_event = strcmp(fields[CSV_METRIC], "NUOVO") == 0 ||
			strcmp(fields[CSV_METRIC], "RIENTRATO") == 0;
		if (!valid_event || fields[CSV_VALUE][0] == '\0' ||
		    fields[CSV_ERROR][0] != '\0') {
			status = -1;
			break;
		}
		if (format_alarm_entry(entries[next], sizeof(entries[next]), fields) != 0) {
			status = -1;
			break;
		}
		next = (next + 1) % ALARM_HISTORY_LIMIT;
		if (count < ALARM_HISTORY_LIMIT) {
			count++;
		}
	}
	if (ferror(csv)) {
		status = -1;
	}
	free(line);
	if (fclose(csv) != 0) {
		status = -1;
	}
	if (status != 0) {
		fprintf(stderr, "Lettura CSV non valida durante lo storico allarmi.\n");
		return -1;
	}

	size_t used = 0;
	if (count == 0) {
		return append_text(buffer, size, &used,
				   "📋 Storico allarmi\nNessun evento nel CSV.\n");
	}
	if (append_text(buffer, size, &used, "📋 Storico allarmi · ultimi %zu\n",
			count) != 0) {
		return -1;
	}
	size_t first = (next + ALARM_HISTORY_LIMIT - count) % ALARM_HISTORY_LIMIT;
	for (size_t i = 0; i < count; i++) {
		size_t index = (first + i) % ALARM_HISTORY_LIMIT;
		if (append_text(buffer, size, &used, i == 0 ? "\n%s" : "\n\n%s",
				entries[index]) != 0) {
			return -1;
		}
	}
	return 0;
}

static int append_value(char *buffer, size_t size, size_t *used,
			const char *label, const dashboard_value_t *value)
{
	if (!value->available) {
		return append_text(buffer, size, used, "%s: non disponibile\n", label);
	}
	const char *unit = strcmp(value->unit, "C") == 0 ? "°C" : value->unit;
	return append_text(buffer, size, used, "%s: %.2f %s\n", label,
			   strtod(value->value, NULL), unit);
}

static int append_sensors(char *buffer, size_t size, size_t *used,
			  const dashboard_sample_t *sample, size_t first, size_t end)
{
	for (size_t i = first; i < end; i++) {
		const dashboard_value_t *value = &sample->values[i + SYSTEM_METRIC_COUNT];
		int status = append_value(buffer, size, used, sensor_labels[i], value);
		if (status != 0) {
			return -1;
		}
	}
	return 0;
}

static int append_system(char *buffer, size_t size, size_t *used,
			 const dashboard_sample_t *sample)
{
	if (append_text(buffer, size, used, "🖥 SISTEMA LOCALE\n") != 0 ||
	    append_value(buffer, size, used, "CPU", &sample->values[SYSTEM_CPU]) != 0 ||
	    append_value(buffer, size, used, "I/O dischi", &sample->values[SYSTEM_IO]) != 0) {
		return -1;
	}
	return 0;
}

static int append_temperatures(char *buffer, size_t size, size_t *used,
			       const dashboard_sample_t *sample)
{
	if (append_text(buffer, size, used, "🌡 TEMPERATURE\n") != 0 ||
	    append_sensors(buffer, size, used, sample, 0, SENSOR_PSU_START) != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_ENVIRONMENT_START,
			   SENSOR_UPS_START) != 0) {
		return -1;
	}
	return 0;
}

static int append_power(char *buffer, size_t size, size_t *used,
			const dashboard_sample_t *sample)
{
	if (append_text(buffer, size, used, "⚡ ALIMENTAZIONE\n") != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_PSU_START,
			   SENSOR_ENVIRONMENT_START) != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_UPS_START,
			   FUSION_SENSOR_COUNT) != 0) {
		return -1;
	}
	return 0;
}

static int append_alarm_count(char *buffer, size_t size, size_t *used,
			      const char *label, const dashboard_value_t *value)
{
	if (!value->available) {
		return append_text(buffer, size, used, "%s: non disponibile\n", label);
	}
	return append_text(buffer, size, used, "%s: %.0f\n", label,
			   strtod(value->value, NULL));
}

static int format_dashboard(char *buffer, size_t size, const dashboard_sample_t *sample)
{
	size_t used = 0;
	if (append_text(buffer, size, &used, "📊 FUSIONMODULE 800\nCampione: %s\n\n",
			sample->timestamp) != 0 ||
	    append_system(buffer, size, &used, sample) != 0 ||
	    append_text(buffer, size, &used, "\n") != 0 ||
	    append_temperatures(buffer, size, &used, sample) != 0 ||
	    append_text(buffer, size, &used, "\n") != 0 ||
	    append_power(buffer, size, &used, sample) != 0) {
		return -1;
	}
	size_t alarms = FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT;
	if (append_text(buffer, size, &used, "\n🚨 ALLARMI ATTIVI\n") != 0 ||
	    append_alarm_count(buffer, size, &used, "🔴 Critical",
			       &sample->values[alarms + ALARM_CRITICAL]) != 0 ||
	    append_alarm_count(buffer, size, &used, "🟠 Major",
			       &sample->values[alarms + ALARM_MAJOR]) != 0 ||
	    append_alarm_count(buffer, size, &used, "🟡 Minor",
			       &sample->values[alarms + ALARM_MINOR]) != 0) {
		return -1;
	}
	return 0;
}

static int format_live_view(char *buffer, size_t size, dashboard_view_t view,
			    const dashboard_sample_t *sample, int have_sample)
{
	size_t used = 0;
	if (!have_sample) {
		return append_text(buffer, size, &used,
				   "⌛ Campione non ancora disponibile; la vista si aggiornera automaticamente.");
	}
	if (append_text(buffer, size, &used, "📊 FUSIONMODULE 800\nCampione: %s\n\n",
			sample->timestamp) != 0) {
		return -1;
	}
	if (view == VIEW_TEMPERATURE) {
		return append_temperatures(buffer, size, &used, sample);
	}
	if (view == VIEW_POWER) {
		return append_power(buffer, size, &used, sample);
	}
	if (view == VIEW_SYSTEM) {
		return append_system(buffer, size, &used, sample);
	}
	fprintf(stderr, "Vista dashboard non valida.\n");
	return -1;
}

static size_t receive_response(char *data, size_t size, size_t count, void *context)
{
	response_t *response = context;
	if (size != 0 && count > SIZE_MAX / size) {
		return 0;
	}
	size_t bytes = size * count;
	if (bytes >= sizeof(response->data) - response->length) {
		return 0;
	}
	memcpy(response->data + response->length, data, bytes);
	response->length += bytes;
	response->data[response->length] = '\0';
	return bytes;
}

static int add_form_field(curl_mime *form, const char *name, const char *value)
{
	curl_mimepart *part = curl_mime_addpart(form);
	if (part == NULL) {
		return -1;
	}
	CURLcode status = curl_mime_name(part, name);
	if (status != CURLE_OK) {
		return -1;
	}
	status = curl_mime_data(part, value, CURL_ZERO_TERMINATED);
	if (status != CURLE_OK) {
		return -1;
	}
	return 0;
}

static telegram_result_t parse_telegram_response(const char *text, long status,
						 int64_t *message_id,
						 unsigned int *retry_seconds)
{
	struct json_object *root = json_tokener_parse(text);
	struct json_object *ok = NULL, *result = NULL, *value = NULL;
	telegram_result_t outcome = TELEGRAM_ERROR;
	int root_is_object = root != NULL && json_object_is_type(root, json_type_object);
	if (!root_is_object) {
		fprintf(stderr, "Telegram: risposta JSON non valida (HTTP %ld).\n", status);
		if (root != NULL) {
			json_object_put(root);
		}
		return TELEGRAM_ERROR;
	}
	int request_accepted = status == 200 &&
		json_object_object_get_ex(root, "ok", &ok) &&
		json_object_is_type(ok, json_type_boolean) &&
		json_object_get_boolean(ok);

	if (request_accepted) {
		if (*message_id != 0) {
			outcome = TELEGRAM_ACCEPTED;
		} else {
			int has_message_id = json_object_object_get_ex(root, "result", &result) &&
				json_object_object_get_ex(result, "message_id", &value) &&
				json_object_is_type(value, json_type_int) &&
				json_object_get_int64(value) > 0;
			if (has_message_id) {
				*message_id = json_object_get_int64(value);
				outcome = TELEGRAM_ACCEPTED;
			}
		}
	} else {
		struct json_object *description = NULL;
		const char *message = "";
		int has_description = json_object_object_get_ex(root, "description", &description) &&
			json_object_is_type(description, json_type_string);
		if (has_description) {
			message = json_object_get_string(description);
		}
		int edit_rejected = *message_id != 0 && status == 400;
		int message_unchanged = edit_rejected &&
			strstr(message, "message is not modified") != NULL;
		int message_not_found = edit_rejected &&
			strstr(message, "message to edit not found") != NULL;
		if (message_unchanged) {
			outcome = TELEGRAM_ACCEPTED;
		} else if (message_not_found) {
			outcome = TELEGRAM_MESSAGE_NOT_FOUND;
		}
		int has_retry_delay = status == 429 &&
			json_object_object_get_ex(root, "parameters", &result) &&
			json_object_object_get_ex(result, "retry_after", &value) &&
			json_object_is_type(value, json_type_int);
		if (has_retry_delay) {
			int64_t delay = json_object_get_int64(value);
			if (delay > 0 && delay <= UINT32_MAX) {
				*retry_seconds = (unsigned int)delay;
			}
		}
	}
	if (outcome == TELEGRAM_ERROR) {
		fprintf(stderr, "Telegram: richiesta non riuscita (HTTP %ld); nuovo tentativo tra %u secondi.\n",
			status, *retry_seconds);
	}
	json_object_put(root);
	return outcome;
}

static int prepare_telegram_form(curl_mime *form, const char *chat_id,
				 const char *text, const char *message_id)
{
	int status = add_form_field(form, "chat_id", chat_id);
	if (status != 0) {
		return -1;
	}
	status = add_form_field(form, "text", text);
	if (status != 0) {
		return -1;
	}
	if (message_id != NULL) {
		status = add_form_field(form, "message_id", message_id);
		if (status != 0) {
			return -1;
		}
	}
	return 0;
}

static CURLcode configure_curl(CURL *curl, const char *url, curl_mime *form,
			       response_t *response)
{
	CURLcode status = curl_easy_setopt(curl, CURLOPT_URL, url);
	if (status != CURLE_OK) {
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_MIMEPOST, form);
	if (status != CURLE_OK) {
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_response);
	if (status != CURLE_OK) {
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
	if (status != CURLE_OK) {
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
	if (status != CURLE_OK) {
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
	if (status != CURLE_OK) {
		return status;
	}
	return curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
}

static void record_telegram_transport(telegram_connection_t *connection, CURLcode status)
{
	if (status == CURLE_OK) {
		if (connection->connected < 0 && connection->announced) {
			fprintf(stderr, "Telegram: comunicazione ripristinata.\n");
		}
		connection->connected = 1;
		return;
	}
	if (connection->connected >= 0) {
		const char *reason = curl_easy_strerror(status);
		fprintf(stderr, "Telegram: comunicazione interrotta: %s\n", reason);
		if (!connection->outage_pending) {
			snprintf(connection->failure_reason, sizeof(connection->failure_reason),
				 "%s", reason);
			connection->outage_pending = 1;
		}
	}
	connection->connected = -1;
}

static int defer_rate_limited_request(telegram_connection_t *connection,
				      unsigned int *retry_seconds)
{
	if (connection->retry_after_until <= 0) {
		return 0;
	}
	double now;
	if (monotonic_seconds(&now) != 0) {
		perror("Orologio monotono");
		return -1;
	}
	double remaining = connection->retry_after_until - now;
	if (remaining <= 0) {
		return 0;
	}
	if (remaining >= UINT32_MAX) {
		*retry_seconds = UINT32_MAX;
	} else {
		*retry_seconds = (unsigned int)remaining;
		if ((double)*retry_seconds < remaining) {
			(*retry_seconds)++;
		}
	}
	return 1;
}

static int remember_rate_limit(telegram_connection_t *connection,
			       unsigned int retry_seconds)
{
	double now;
	if (monotonic_seconds(&now) != 0) {
		perror("Orologio monotono");
		return -1;
	}
	double deadline = now + retry_seconds;
	if (deadline > connection->retry_after_until) {
		connection->retry_after_until = deadline;
	}
	return 0;
}

static telegram_result_t perform_telegram_request(CURL *curl, response_t *response,
						  int64_t *message_id,
						  unsigned int *retry_seconds,
						  telegram_connection_t *connection)
{
	CURLcode status = curl_easy_perform(curl);
	record_telegram_transport(connection, status);
	if (status != CURLE_OK) {
		fprintf(stderr, "Telegram: errore rete: %s\n", curl_easy_strerror(status));
		return TELEGRAM_ERROR;
	}

	long http_status = 0;
	status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
	if (status != CURLE_OK) {
		fprintf(stderr, "Telegram: impossibile leggere lo stato HTTP.\n");
		return TELEGRAM_ERROR;
	}

	telegram_result_t result = parse_telegram_response(response->data, http_status,
							   message_id, retry_seconds);
	if (http_status == 429 && remember_rate_limit(connection, *retry_seconds) != 0) {
		return TELEGRAM_ERROR;
	}
	return result;
}

static telegram_result_t send_dashboard(const char *api_base, const char *token,
					const char *chat_id, const char *text,
					int64_t *message_id, unsigned int *retry_seconds,
					telegram_connection_t *connection)
{
	if (defer_rate_limited_request(connection, retry_seconds) != 0) {
		return TELEGRAM_ERROR;
	}
	char url[512], id[32];
	const char *method = *message_id == 0 ? "sendMessage" : "editMessageText";
	int length = snprintf(url, sizeof(url), "%s/bot%s/%s", api_base, token, method);
	if (length < 0 || (size_t)length >= sizeof(url)) {
		fprintf(stderr, "Telegram: token troppo lungo.\n");
		return TELEGRAM_ERROR;
	}
	snprintf(id, sizeof(id), "%" PRId64, *message_id);
	CURL *curl = curl_easy_init();
	if (curl == NULL) {
		fprintf(stderr, "Telegram: inizializzazione libcurl fallita.\n");
		return TELEGRAM_ERROR;
	}
	curl_mime *form = curl_mime_init(curl);
	if (form == NULL) {
		fprintf(stderr, "Telegram: preparazione richiesta fallita.\n");
		curl_easy_cleanup(curl);
		return TELEGRAM_ERROR;
	}
	response_t response = {0};
	telegram_result_t outcome = TELEGRAM_ERROR;
	const char *edit_message_id = *message_id != 0 ? id : NULL;
	int form_status = prepare_telegram_form(form, chat_id, text, edit_message_id);
	if (form_status != 0) {
		fprintf(stderr, "Telegram: preparazione richiesta fallita.\n");
	} else {
		CURLcode status = configure_curl(curl, url, form, &response);
		if (status != CURLE_OK) {
			fprintf(stderr, "Telegram: configurazione richiesta fallita.\n");
		} else {
			outcome = perform_telegram_request(curl, &response, message_id,
							   retry_seconds, connection);
		}
	}
	curl_mime_free(form);
	curl_easy_cleanup(curl);
	return outcome;
}

static int send_alarm_history(const char *api_base, const char *token,
			      const char *chat_id, history_delivery_t *history,
			      unsigned int *retry_seconds,
			      telegram_connection_t *connection)
{
	const char *cursor = history->text + history->position;
	size_t remaining = strlen(cursor);
	while (remaining > 0) {
		if (daemon_control_pending()) {
			return -1;
		}
		size_t length = remaining;
		const char *next = cursor + remaining;
		if (length >= DASHBOARD_SIZE) {
			const char *boundary = NULL;
			for (const char *match = strstr(cursor, "\n\n");
			     match != NULL && (size_t)(match - cursor) < DASHBOARD_SIZE;
			     match = strstr(match + 2, "\n\n")) {
				boundary = match;
			}
			if (boundary == NULL || boundary == cursor) {
				fprintf(stderr, "Telegram: evento di allarme troppo lungo.\n");
				return -2;
			}
			length = (size_t)(boundary - cursor);
			next = boundary + 2;
		}
		char message[DASHBOARD_SIZE];
		memcpy(message, cursor, length);
		message[length] = '\0';
		int64_t message_id = 0;
		if (send_dashboard(api_base, token, chat_id, message, &message_id,
				   retry_seconds, connection) != TELEGRAM_ACCEPTED) {
			return -1;
		}
		cursor = next;
		history->position = (size_t)(cursor - history->text);
		remaining = strlen(cursor);
	}
	return 0;
}

static int is_command(const char *text, const char *command)
{
	size_t command_length = strlen(command);
	if (strncmp(text, command, command_length) != 0) {
		return 0;
	}
	char next = text[command_length];
	return next == '\0' || next == '@' || next == ' ' || next == '\t';
}

static void read_retry_delay(struct json_object *root, unsigned int *retry_seconds)
{
	struct json_object *parameters = NULL;
	struct json_object *retry_after = NULL;
	if (json_object_object_get_ex(root, "parameters", &parameters) &&
	    json_object_object_get_ex(parameters, "retry_after", &retry_after) &&
	    json_object_is_type(retry_after, json_type_int)) {
		int64_t delay = json_object_get_int64(retry_after);
		if (delay > 0 && delay <= UINT32_MAX) {
			*retry_seconds = (unsigned int)delay;
		}
	}
}

static int process_telegram_updates(const char *body, long http_status,
				    const char *api_base, const char *token,
				    const char *chat_id, int64_t authorized_chat_id,
				    const char *csv_path, int64_t *offset,
				    unsigned int *retry_seconds,
				    telegram_connection_t *connection,
				    const dashboard_sample_t *latest, int have_sample,
				    live_view_t *live_view,
				    history_delivery_t *history, double now)
{
	struct json_object *root = json_tokener_parse(body);
	struct json_object *ok = NULL;
	struct json_object *updates = NULL;
	if (root == NULL || !json_object_is_type(root, json_type_object)) {
		fprintf(stderr, "Telegram: risposta getUpdates non valida.\n");
		if (root != NULL) {
			json_object_put(root);
		}
		return -1;
	}
	if (http_status != 200 ||
	    !json_object_object_get_ex(root, "ok", &ok) ||
	    !json_object_is_type(ok, json_type_boolean) ||
	    !json_object_get_boolean(ok) ||
	    !json_object_object_get_ex(root, "result", &updates) ||
	    !json_object_is_type(updates, json_type_array)) {
		read_retry_delay(root, retry_seconds);
		fprintf(stderr, "Telegram: getUpdates non riuscito (HTTP %ld).\n",
			http_status);
		json_object_put(root);
		return -1;
	}

	size_t update_count = json_object_array_length(updates);
	for (size_t i = 0; i < update_count; i++) {
		if (daemon_control_pending()) {
			json_object_put(root);
			return 0;
		}
		struct json_object *update = json_object_array_get_idx(updates, i);
		struct json_object *update_id_value = NULL;
		int update_is_object = update != NULL &&
			json_object_is_type(update, json_type_object);
		int has_id = update_is_object &&
			json_object_object_get_ex(update, "update_id", &update_id_value) &&
			json_object_is_type(update_id_value, json_type_int);
		if (!has_id) {
			fprintf(stderr, "Telegram: update privo di update_id valido.\n");
			json_object_put(root);
			return -1;
		}
		int64_t update_id = json_object_get_int64(update_id_value);
		if (update_id < 0) {
			fprintf(stderr, "Telegram: update_id negativo.\n");
			json_object_put(root);
			return -1;
		}
		if (update_id < *offset) {
			continue;
		}

		struct json_object *message = NULL;
		struct json_object *chat = NULL;
		struct json_object *chat_id_value = NULL;
		struct json_object *text_value = NULL;
		int has_message = json_object_object_get_ex(update, "message", &message) &&
			message != NULL && json_object_is_type(message, json_type_object) &&
			json_object_object_get_ex(message, "chat", &chat) &&
			chat != NULL && json_object_is_type(chat, json_type_object) &&
			json_object_object_get_ex(chat, "id", &chat_id_value) &&
			json_object_is_type(chat_id_value, json_type_int) &&
			json_object_object_get_ex(message, "text", &text_value) &&
			json_object_is_type(text_value, json_type_string);
		const char *message_text = has_message
			? json_object_get_string(text_value) : NULL;
		if (has_message && json_object_get_int64(chat_id_value) == authorized_chat_id &&
		    message_text != NULL && message_text[0] == '/') {
			char reply[DASHBOARD_SIZE];
			dashboard_view_t requested_view = VIEW_NONE;
			int format_status = 0;
			int is_history = 0;
			if (is_command(message_text, "/temperatura")) {
				requested_view = VIEW_TEMPERATURE;
			} else if (is_command(message_text, "/alimentazione")) {
				requested_view = VIEW_POWER;
			} else if (is_command(message_text, "/sistema")) {
				requested_view = VIEW_SYSTEM;
			}
			if (requested_view != VIEW_NONE) {
				format_status = format_live_view(reply, sizeof(reply), requested_view,
								 latest, have_sample);
			} else if (is_command(message_text, "/allarmi")) {
				is_history = 1;
				if (history->active && history->update_id != update_id) {
					fprintf(stderr, "Telegram: storico precedente ancora in attesa.\n");
					json_object_put(root);
					return -2;
				}
				if (!history->active) {
					format_status = format_alarm_history(csv_path, history->text,
									     sizeof(history->text));
					if (format_status == 0) {
						history->active = 1;
						history->update_id = update_id;
						history->position = 0;
					}
				}
			} else if (is_command(message_text, "/dashboard")) {
				if (have_sample) {
					format_status = format_dashboard(reply, sizeof(reply), latest);
				} else {
					format_status = copy_text(reply, sizeof(reply),
								  "Campione non ancora disponibile.");
				}
			} else if (is_command(message_text, "/aiuto") ||
				   is_command(message_text, "/start")) {
				format_status = copy_text(reply, sizeof(reply), command_help);
			} else {
				int written = snprintf(reply, sizeof(reply),
						       "❔ Comando non riconosciuto.\n\n%s", command_help);
				format_status = written < 0 || (size_t)written >= sizeof(reply) ? -1 : 0;
			}
			if (format_status != 0) {
				fprintf(stderr, "Telegram: impossibile preparare la risposta al comando.\n");
				json_object_put(root);
				return -2;
			}
			int64_t response_message_id = 0;
			int send_status = 0;
			if (is_history) {
				send_status = send_alarm_history(api_base, token, chat_id, history,
								 retry_seconds, connection);
			} else if (send_dashboard(api_base, token, chat_id, reply,
						&response_message_id, retry_seconds,
						connection) != TELEGRAM_ACCEPTED) {
				send_status = -1;
			}
			if (send_status != 0) {
				json_object_put(root);
				return send_status;
			}
			if (is_history) {
				history->active = 0;
			}
			if (requested_view != VIEW_NONE) {
				live_view->view = requested_view;
				live_view->message_id = response_message_id;
				live_view->pending = 0;
				live_view->next_send = now + 2;
			}
		}
		if (update_id == INT64_MAX) {
			fprintf(stderr, "Telegram: update_id fuori intervallo.\n");
			json_object_put(root);
			return -1;
		}
		*offset = update_id + 1;
	}
	json_object_put(root);
	return 0;
}

static int poll_telegram_updates(const char *api_base, const char *token,
				const char *chat_id, int64_t authorized_chat_id,
				const char *csv_path, int64_t *offset,
				unsigned int *retry_seconds,
				telegram_connection_t *connection,
				const dashboard_sample_t *latest, int have_sample,
				live_view_t *live_view, history_delivery_t *history,
				double now)
{
	if (defer_rate_limited_request(connection, retry_seconds) != 0) {
		return -1;
	}
	char url[512];
	int length = snprintf(url, sizeof(url),
			      "%s/bot%s/getUpdates?offset=%" PRId64 "&timeout=0",
			      api_base, token, *offset);
	if (length < 0 || (size_t)length >= sizeof(url)) {
		fprintf(stderr, "Telegram: token troppo lungo.\n");
		return -1;
	}
	CURL *curl = curl_easy_init();
	if (curl == NULL) {
		fprintf(stderr, "Telegram: inizializzazione libcurl fallita.\n");
		return -1;
	}
	response_t response = {0};
	CURLcode curl_status = curl_easy_setopt(curl, CURLOPT_URL, url);
	if (curl_status == CURLE_OK) {
		curl_status = curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_response);
	}
	if (curl_status == CURLE_OK) {
		curl_status = curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
	}
	if (curl_status == CURLE_OK) {
		curl_status = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
	}
	if (curl_status == CURLE_OK) {
		curl_status = curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
	}
	if (curl_status == CURLE_OK) {
		curl_status = curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	}
	if (curl_status != CURLE_OK) {
		fprintf(stderr, "Telegram: configurazione getUpdates fallita: %s\n",
			curl_easy_strerror(curl_status));
		curl_easy_cleanup(curl);
		return -1;
	}
	curl_status = curl_easy_perform(curl);
	record_telegram_transport(connection, curl_status);
	if (curl_status != CURLE_OK) {
		fprintf(stderr, "Telegram: errore getUpdates: %s\n",
			curl_easy_strerror(curl_status));
		curl_easy_cleanup(curl);
		return -1;
	}
	long http_status = 0;
	curl_status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
	curl_easy_cleanup(curl);
	if (curl_status != CURLE_OK) {
		fprintf(stderr, "Telegram: impossibile leggere lo stato di getUpdates.\n");
		return -1;
	}
	int result = process_telegram_updates(response.data, http_status, api_base, token,
					      chat_id, authorized_chat_id, csv_path,
					      offset, retry_seconds, connection, latest,
					      have_sample, live_view, history, now);
	if (http_status == 429 && remember_rate_limit(connection, *retry_seconds) != 0) {
		return -1;
	}
	return result;
}

static int format_legacy_alarm_event(char *line, const char *csv_path,
				     char *text, size_t size)
{
	char *event = strstr(line, " | ");
	char *level = event != NULL ? strstr(event + 3, " | ") : NULL;
	char *index = level != NULL ? strstr(level + 3, " | ") : NULL;
	char *index_end = index != NULL ? strstr(index + 3, " | ") : NULL;
	if (event == NULL || level == NULL || index == NULL || index_end == NULL) {
		fprintf(stderr, "Formato evento allarme precedente non valido.\n");
		return -1;
	}
	*event = '\0';
	*level = '\0';
	index += 3;
	*index_end = '\0';
	event += 3;
	if ((strcmp(event, "NUOVO") != 0 && strcmp(event, "RIENTRATO") != 0) ||
	    index[0] != '#' || index[1] == '\0') {
		fprintf(stderr, "Evento allarme precedente non valido.\n");
		return -1;
	}
	for (const char *p = index + 1; *p != '\0'; p++) {
		if (*p < '0' || *p > '9') {
			fprintf(stderr, "Indice evento allarme non valido.\n");
			return -1;
		}
	}

	FILE *csv = fopen(csv_path, "r");
	if (csv == NULL) {
		perror("Apertura CSV per evento allarme");
		return -1;
	}
	char *row = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&row, &capacity, csv);
	int status = 0;
	int found = 0;
	if (length < 0 ||
	    strcmp(row, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") != 0) {
		status = -1;
	} else {
		length = getline(&row, &capacity, csv);
		while (length >= 0) {
			if (length == 0 || row[length - 1] != '\n') {
				break;
			}
			char *fields[CSV_FIELDS];
			if (parse_csv_line(row, fields) != 0) {
				status = -1;
				break;
			}
			size_t index_length = strlen(index);
			if (strcmp(fields[CSV_SOURCE], "alarm") == 0 &&
			    strcmp(fields[CSV_TIMESTAMP], line) == 0 &&
			    strcmp(fields[CSV_METRIC], event) == 0 &&
			    strncmp(fields[CSV_VALUE], index, index_length) == 0 &&
			    strncmp(fields[CSV_VALUE] + index_length, " | ", 3) == 0) {
				status = format_alarm_entry(text, size, fields);
				found = 1;
				break;
			}
			length = getline(&row, &capacity, csv);
		}
	}
	if (ferror(csv)) {
		status = -1;
	}
	if (fclose(csv) != 0) {
		status = -1;
	}
	free(row);
	if (status != 0 || !found) {
		fprintf(stderr, "Impossibile associare l'evento precedente al CSV.\n");
		return -1;
	}
	return 0;
}

static int format_current_alarm_event(char *line, char *text, size_t size)
{
	char *start = line + strlen("Inizio ECC800: ");
	char *event = strstr(start, " | ");
	char *level = event != NULL ? strstr(event + 3, " | ") : NULL;
	char *index = level != NULL ? strstr(level + 3, " | ") : NULL;
	char *description = index != NULL ? strstr(index + 3, " | ") : NULL;
	if (event == NULL || level == NULL || index == NULL || description == NULL ||
	    index[3] != '#' ||
	    !((level - (event + 3) == 5 && strncmp(event + 3, "NUOVO", 5) == 0) ||
	      (level - (event + 3) == 9 && strncmp(event + 3, "RIENTRATO", 9) == 0))) {
		fprintf(stderr, "Telegram: formato evento allarme non riconosciuto; testo originale conservato.\n");
		return copy_text(text, size, line);
	}
	*event = '\0';
	*level = '\0';
	*index = '\0';
	*description = '\0';
	event += 3;
	level += 3;
	index += 3;
	description += 3;

	char *position = NULL;
	for (char *match = strstr(description, " | posizione "); match != NULL;
	     match = strstr(match + 1, " | posizione ")) {
		position = match;
	}
	const char *detection_marker = strcmp(event, "RIENTRATO") == 0 ?
		" | Rientro rilevato: " : " | Rilevato: ";
	char *detected = position != NULL ? strstr(position, detection_marker) : NULL;
	char missing[] = "non disponibile";
	char *detection_time = missing;
	if (detected != NULL) {
		*detected = '\0';
		detection_time = detected + strlen(detection_marker);
	}
	char value[DASHBOARD_SIZE];
	int written = snprintf(value, sizeof(value), "%s | %s | %s | ora ECC800: %s",
			       index, level, description, start);
	if (written < 0 || (size_t)written >= sizeof(value)) {
		return -1;
	}
	char *fields[CSV_FIELDS] = {0};
	fields[CSV_TIMESTAMP] = detection_time;
	fields[CSV_METRIC] = event;
	fields[CSV_VALUE] = value;
	return format_alarm_entry(text, size, fields);
}

static int read_alarm_event(FILE *events, const char *csv_path, char *text, size_t size)
{
	if (events == NULL) {
		return 0;
	}
	clearerr(events);
	char *line = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&line, &capacity, events);
	if (length < 0) {
		int read_error = ferror(events);
		free(line);
		if (read_error) {
			perror("Lettura log eventi allarmi");
			return -1;
		}
		return 0;
	}
	while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r')) {
		line[--length] = '\0';
	}
	if (length == 0 || (size_t)length >= size) {
		free(line);
		fprintf(stderr, "Evento allarme vuoto o troppo lungo.\n");
		return -1;
	}
	int status;
	if (strncmp(line, "Inizio ECC800: ", 15) == 0) {
		status = format_current_alarm_event(line, text, size);
	} else {
		status = format_legacy_alarm_event(line, csv_path, text, size);
	}
	free(line);
	return status == 0 ? 1 : -1;
}

static int monotonic_seconds(double *seconds)
{
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
		return -1;
	}
	*seconds = (double)now.tv_sec + (double)now.tv_nsec / 1000000000.0;
	return 0;
}

static int receive_daemon_stop(int control_fd, char *reason)
{
	ssize_t received = recv(control_fd, reason, 1, MSG_DONTWAIT);
	if (received == 1) {
		if (*reason == TELEGRAM_STOP_USER || *reason == TELEGRAM_STOP_COMPLETE ||
		    *reason == TELEGRAM_STOP_SIGNAL || *reason == TELEGRAM_STOP_ERROR) {
			return 1;
		}
		fprintf(stderr, "Motivo di arresto del daemon non valido.\n");
		return -1;
	}
	if (received == 0) {
		fprintf(stderr, "Canale del daemon chiuso senza notifica di arresto.\n");
		return -1;
	}
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
		return 0;
	}
	perror("Lettura canale daemon");
	return -1;
}

static int send_shutdown_notification(const char *api_base, const char *token,
				      const char *chat_id, const char *text,
				      telegram_connection_t *connection)
{
	double now;
	if (monotonic_seconds(&now) != 0) {
		perror("Orologio notifica arresto");
		return -1;
	}
	double deadline = now + TELEGRAM_NOTIFICATION_WAIT_SECONDS;
	for (;;) {
		unsigned int retry_seconds = 5;
		int deferred = defer_rate_limited_request(connection, &retry_seconds);
		if (deferred < 0) {
			return -1;
		}
		if (deferred > 0) {
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio notifica arresto");
				return -1;
			}
			if (now + retry_seconds + 5 > deadline) {
				fprintf(stderr, "Telegram: limite attivo oltre il tempo di arresto.\n");
				return -1;
			}
			struct timespec pause = {.tv_sec = retry_seconds};
			int sleep_status = nanosleep(&pause, &pause);
			while (sleep_status != 0 && errno == EINTR) {
				sleep_status = nanosleep(&pause, &pause);
			}
			if (sleep_status != 0) {
				perror("Attesa limite Telegram");
				return -1;
			}
			continue;
		}
		if (monotonic_seconds(&now) != 0) {
			perror("Orologio notifica arresto");
			return -1;
		}
		if (now + 5 > deadline) {
			fprintf(stderr, "Telegram: tempo per l'avviso di arresto esaurito.\n");
			return -1;
		}
		int64_t message_id = 0;
		telegram_result_t sent = send_dashboard(api_base, token, chat_id, text,
							&message_id, &retry_seconds, connection);
		if (sent == TELEGRAM_ACCEPTED) {
			return 0;
		}
		if (monotonic_seconds(&now) != 0) {
			perror("Orologio notifica arresto");
			return -1;
		}
		if (connection->retry_after_until <= now) {
			return -1;
		}
	}
}

static int run_dashboard(FILE *csv, FILE *events, const char *csv_path,
			 const char *api_base, const char *token,
			 const char *chat_id, int64_t authorized_chat_id,
			 int control_fd)
{

	if (validate_sensor_labels() != 0) {
		return -1;
	}

	char *header = NULL; // Buffer per l'intestazione del CSV.
	size_t capacity = 0;// Capacità iniziale del buffer per l'intestazione del CSV.
	ssize_t length = getline(&header, &capacity, csv);// Legge la prima riga del CSV per ottenere l'intestazione.
	int valid_header = length >= 0 &&
		strcmp(header, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") == 0;
	free(header);
	if (!valid_header) 
	{
		fprintf(stderr, "Intestazione CSV non valida o non ancora disponibile.\n");
		return -1;
	}
	shutdown_control_fd = control_fd;

	csv_reader_t reader = {0};// Struttura per leggere i campioni dal CSV.
	dashboard_sample_t latest = {0}; // Ultimo campione letto dal CSV.
	int have_sample = 0;
	live_view_t live_view = {0};
	history_delivery_t history = {0};
	int pending = 0;
	int64_t message_id = 0;
	double next_send = 0;
	char pending_alarm[DASHBOARD_SIZE] = {0};
	int alarm_pending = 0;
	double next_alarm_send = 0;
	int64_t update_offset = 0;
	double next_update_poll = 0;
	double next_status_send = -1;  /* Send initial status immediately (< 0 means send on first loop). */
	telegram_connection_t connection = {0};
	const char *stop_reason = "errore della dashboard";
	char daemon_stop = 0;
	int result = -1;

	while (!stopping) 
	{
		if (control_fd >= 0) {
			int control_status = receive_daemon_stop(control_fd, &daemon_stop);
			if (control_status < 0) {
				stop_reason = "comunicazione con il daemon interrotta";
				goto finish;
			}
			if (control_status > 0) {
				result = 0;
				stop_reason = daemon_stop == TELEGRAM_STOP_USER ?
					"raccolta terminata correttamente su richiesta dell'utente (Ctrl+C)" :
					daemon_stop == TELEGRAM_STOP_COMPLETE ?
					"raccolta completata" :
					daemon_stop == TELEGRAM_STOP_SIGNAL ?
					"raccolta arrestata su richiesta (SIGTERM)" :
					"raccolta terminata con errore";
				goto finish;
			}
		}
		int updated; // Indica se ci sono nuovi campioni disponibili.
		int read_status = read_available_samples(csv, &reader, &latest, &updated);
		if (read_status != 0) {
			stop_reason = "errore di lettura del CSV";
			goto finish;
		}
		if (updated) {
			have_sample = 1;
			pending = 1;
			if (live_view.view != VIEW_NONE) {
				live_view.pending = 1;
			}
		}
		if (!alarm_pending) {
			int event_status = read_alarm_event(events, csv_path, pending_alarm,
						    sizeof(pending_alarm));
			if (event_status < 0) {
				stop_reason = "errore di lettura degli eventi di allarme";
				goto finish;
			}
			alarm_pending = event_status == 1;
		}

		double now;
		if (monotonic_seconds(&now) != 0) {
			perror("Orologio monotono");
			stop_reason = "errore dell'orologio monotono";
			goto finish;
		}
		if (now >= next_status_send &&
		    (!connection.announced ||
		     (connection.outage_pending && connection.connected > 0))) {
			char status_text[1024];
			if (!connection.announced && connection.outage_pending) {
				snprintf(status_text, sizeof(status_text),
					 "🟢 Connessione Telegram riuscita. Tentativo precedente non riuscito: %s.\n\n%s",
					 connection.failure_reason, command_help);
			} else if (!connection.announced) {
				snprintf(status_text, sizeof(status_text),
					 "🟢 Connessione Telegram riuscita.\n\n%s", command_help);
			} else {
				snprintf(status_text, sizeof(status_text),
					 "⚠️ Comunicazione Telegram interrotta: %s. Comunicazione ripristinata.",
					 connection.failure_reason);
			}
			int64_t status_message_id = 0;
			unsigned int retry_seconds = 5;
			telegram_result_t status_result = send_dashboard(
				api_base, token, chat_id, status_text, &status_message_id,
				&retry_seconds, &connection);
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio monotono");
				stop_reason = "errore dell'orologio monotono";
				goto finish;
			}
			if (status_result == TELEGRAM_ACCEPTED) {
				if (!connection.announced) {
					fprintf(stderr, "Connessione Telegram riuscita.\n");
				}
				connection.announced = 1;
				connection.outage_pending = 0;
				next_status_send = now + 1;
			} else {
				next_status_send = now + retry_seconds;
			}
		}
		if (daemon_control_pending()) {
			continue;
		}
		if (pending && now >= next_send) {
			char text[DASHBOARD_SIZE];
			int format_status = format_dashboard(text, sizeof(text), &latest);
			if (format_status != 0) {
				fprintf(stderr, "Dashboard troppo grande.\n");
				stop_reason = "dashboard troppo grande";
				goto finish;
			}
			unsigned int retry_seconds = 5;
			int was_new = message_id == 0;
			telegram_result_t result = send_dashboard(api_base, token, chat_id, text,
								 &message_id, &retry_seconds,
								 &connection);
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio monotono");
				stop_reason = "errore dell'orologio monotono";
				goto finish;
			}
			if (result == TELEGRAM_ACCEPTED) {
				if (was_new) {
					fprintf(stderr, "Dashboard Telegram creata.\n");
				}
				pending = 0;
				next_send = now + (live_view.view != VIEW_NONE ? 2 : 1);
			} else if (result == TELEGRAM_MESSAGE_NOT_FOUND) {
				fprintf(stderr, "Telegram: messaggio non trovato; ne verra creato uno nuovo.\n");
				message_id = 0;
				next_send = now + 1;
			} else {
				next_send = now + retry_seconds;
			}
		}
		if (daemon_control_pending()) {
			continue;
		}
		if (live_view.pending && now >= live_view.next_send) {
			char text[DASHBOARD_SIZE];
			if (format_live_view(text, sizeof(text), live_view.view,
					     &latest, have_sample) != 0) {
				fprintf(stderr, "Telegram: impossibile formattare la vista.\n");
				stop_reason = "errore della vista dashboard";
				goto finish;
			}
			unsigned int retry_seconds = 5;
			telegram_result_t send_result = send_dashboard(
				api_base, token, chat_id, text, &live_view.message_id,
				&retry_seconds, &connection);
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio monotono");
				stop_reason = "errore dell'orologio monotono";
				goto finish;
			}
			if (send_result == TELEGRAM_ACCEPTED) {
				live_view.pending = 0;
				live_view.next_send = now + 2;
			} else if (send_result == TELEGRAM_MESSAGE_NOT_FOUND) {
				live_view.message_id = 0;
				live_view.next_send = now + 1;
			} else {
				live_view.next_send = now + retry_seconds;
			}
		}
		if (daemon_control_pending()) {
			continue;
		}
		if (alarm_pending && now >= next_alarm_send) {
			int64_t alarm_message_id = 0;
			unsigned int retry_seconds = 5;
			telegram_result_t result = send_dashboard(
				api_base, token, chat_id, pending_alarm,
				&alarm_message_id, &retry_seconds, &connection);
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio monotono");
				stop_reason = "errore dell'orologio monotono";
				goto finish;
			}
			if (result == TELEGRAM_ACCEPTED) {
				alarm_pending = 0;
				next_alarm_send = now + 1;
			} else {
				next_alarm_send = now + retry_seconds;
			}
		}
		if (daemon_control_pending()) {
			continue;
		}
		if (now >= next_update_poll) {
			unsigned int retry_seconds = 5;
			int update_status = poll_telegram_updates(
				api_base, token, chat_id, authorized_chat_id,
				csv_path, &update_offset, &retry_seconds, &connection,
				&latest, have_sample, &live_view, &history, now);
			if (update_status == -2) {
				stop_reason = "errore nella risposta a un comando";
				goto finish;
			}
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio monotono");
				stop_reason = "errore dell'orologio monotono";
				goto finish;
			}
			next_update_poll = now + (update_status == 0 ? 1 : retry_seconds);
		}
		if (daemon_control_pending()) {
			continue;
		}
		struct timespec pause = {.tv_sec = 1};
		nanosleep(&pause, NULL);
	}
	result = 0;
	stop_reason = stopping == SIGINT ? "interruzione dell'utente (SIGINT)" :
		stopping == SIGTERM ? "richiesta di arresto (SIGTERM)" : "arresto richiesto";

finish:
	shutdown_control_fd = -1;
	fprintf(stderr, "Dashboard Telegram disconnessa: %s.\n", stop_reason);
	if (connection.announced || daemon_stop != 0) {
		char text[384];
		if (connection.outage_pending) {
			snprintf(text, sizeof(text),
				 "🔌 Dashboard Telegram disconnessa: %s. Interruzione precedente: %s.",
				 stop_reason, connection.failure_reason);
		} else {
			snprintf(text, sizeof(text), "🔌 Dashboard Telegram disconnessa: %s.",
				 stop_reason);
		}
		int status_result;
		if (daemon_stop != 0) {
			status_result = send_shutdown_notification(api_base, token, chat_id,
								   text, &connection);
		} else {
			int64_t status_message_id = 0;
			unsigned int retry_seconds = 5;
			status_result = send_dashboard(api_base, token, chat_id, text,
						       &status_message_id, &retry_seconds,
						       &connection) == TELEGRAM_ACCEPTED ? 0 : -1;
		}
		if (status_result != 0) {
			fprintf(stderr, "Telegram: impossibile inviare l'avviso di disconnessione.\n");
			if (daemon_stop != 0) {
				result = -1;
			}
		}
	}
	return result;
}

static int make_alarm_events_path(const char *csv_path, char *path, size_t size)
{
	size_t length = strlen(csv_path);
	int written;
	if (length >= 4 && strcmp(csv_path + length - 4, ".csv") == 0) {
		written = snprintf(path, size, "%.*s.alarms.log", (int)(length - 4),
				   csv_path);
	} else {
		written = snprintf(path, size, "%s.alarms.log", csv_path);
	}
	return written < 0 || (size_t)written >= size ? -1 : 0;
}

int main(int argc, char **argv)
{
	if (argc != 2 && (argc != 4 || strcmp(argv[2], TELEGRAM_CONTROL_OPTION) != 0)) {
		fprintf(stderr, "Uso: %s percorso_del_csv\n", argv[0]);
		return EXIT_FAILURE;
	}
	int control_fd = -1;
	if (argc == 4) {
		char *end;
		errno = 0;
		long value = strtol(argv[3], &end, 10);
		if (errno != 0 || end == argv[3] || *end != '\0' ||
		    value < 0 || value > INT_MAX) {
			fprintf(stderr, "Descrittore di controllo daemon non valido.\n");
			return EXIT_FAILURE;
		}
		control_fd = (int)value;
	}
	//Leggi variabili di ambiente
	const char *token = getenv("TELEGRAM_BOT_TOKEN");
	const char *chat_id = getenv("TELEGRAM_BOT_ID");
	int token_missing = token == NULL || token[0] == '\0';
	int chat_id_missing = chat_id == NULL || chat_id[0] == '\0';
	if (token_missing || chat_id_missing) {
		fprintf(stderr, "Imposta TELEGRAM_BOT_TOKEN e TELEGRAM_BOT_ID (chat ID) come variabili di ambiente.\n");
		return EXIT_FAILURE;
	}

	char *end;
	errno = 0;
	//Copia chat_id in un numero intero
	long long chat_number = strtoll(chat_id, &end, 10);
	int invalid_chat_id = errno != 0 || end == chat_id || *end != '\0' || chat_number == 0;
	if (invalid_chat_id) {
		fprintf(stderr, "TELEGRAM_BOT_ID deve contenere il chat ID numerico, non il token.\n");
		return EXIT_FAILURE;
	}
	//Apri il file CSV in lettura
	FILE *csv = fopen(argv[1], "r");
	if (csv == NULL) {
		perror("Apertura CSV");
		return EXIT_FAILURE;
	}
	char events_path[4096];
	if (make_alarm_events_path(argv[1], events_path, sizeof(events_path)) != 0) {
		fprintf(stderr, "Percorso log eventi allarmi troppo lungo.\n");
		fclose(csv);
		return EXIT_FAILURE;
	}
	FILE *events = fopen(events_path, "r");
	if (events == NULL) {
		perror("Apertura log eventi allarmi");
		fclose(csv);
		return EXIT_FAILURE;
	}
	//Installa gestori per i segnali di interruzione e terminazione
	struct sigaction action = {0};
	action.sa_handler = handle_stop_signal; //Abbina la funzione da chiamare ai segnali di interruzione e terminazione
	sigemptyset(&action.sa_mask);// Inizializza sa_mask a vuoto
	int signal_status = control_fd < 0 ? sigaction(SIGINT, &action, NULL) : 0;
	if (signal_status == 0) {
		signal_status = sigaction(SIGTERM, &action, NULL); //A ogni SIGTERM chiama handle_stop_signal
	}
	if (signal_status != 0) {
		perror("Installazione gestori segnali");
		fclose(events);
		fclose(csv);
		return EXIT_FAILURE;
	}
	CURLcode curl_status = curl_global_init(CURL_GLOBAL_DEFAULT); // Inizializza libcurl per telegram
	if (curl_status != CURLE_OK) {
		fprintf(stderr, "Inizializzazione globale libcurl fallita.\n");
		fclose(events);
		fclose(csv);
		return EXIT_FAILURE;
	}
	int result = run_dashboard(csv, events, argv[1], "https://api.telegram.org",
				   token, chat_id, (int64_t)chat_number, control_fd);
	curl_global_cleanup();
	if (control_fd >= 0 && close(control_fd) != 0) {
		perror("Chiusura canale daemon");
		result = -1;
	}
	if (fclose(events) != 0) {
		perror("Chiusura log eventi allarmi");
		return EXIT_FAILURE;
	}
	if (fclose(csv) != 0) {
		perror("Chiusura CSV");
		return EXIT_FAILURE;
	}
	return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
