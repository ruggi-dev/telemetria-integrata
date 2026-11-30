#include <curl/curl.h>
#include <errno.h>
#include <inttypes.h>
#include <json-c/json.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include "fusion_sensors.h"

#define RESPONSE_SIZE 65536
#define DASHBOARD_SIZE 4096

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
	dashboard_value_t values[FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT];
} dashboard_sample_t;

typedef struct {
	dashboard_sample_t current;
	size_t next_row;
} csv_reader_t;

typedef struct {
	char data[RESPONSE_SIZE];
	size_t length;
} response_t;

static volatile sig_atomic_t stopping;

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
	(void)signal_number;
	stopping = 1;
}

static int parse_csv_line(char *line, char *fields[CSV_FIELDS])
{
	char *cursor = line;

	for (size_t i = 0; i < CSV_FIELDS; i++) {
		if (*cursor != '"')
			return -1;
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
		if (!closed)
			return -1;
		char delimiter = *cursor;
		char expected_delimiter = i + 1 == CSV_FIELDS ? '\n' : ',';
		if (delimiter != expected_delimiter)
			return -1;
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
	if (status != 0)
		return -1;

	int is_system = strcmp(fields[CSV_SOURCE], "system") == 0;
	int is_cpu = strcmp(fields[CSV_METRIC], "cpu_usage") == 0;
	if (is_system && is_cpu) {
		if (reader->next_row != 0)
			return -1;
		memset(&reader->current, 0, sizeof(reader->current));
		reader->next_row = 0;
		status = copy_text(reader->current.timestamp, sizeof(reader->current.timestamp),
				   fields[CSV_TIMESTAMP]);
		if (status != 0)
			return -1;
	}

	size_t row = reader->next_row;
	if (row >= FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT)
		return -1;
	int timestamp_matches = strcmp(fields[CSV_TIMESTAMP], reader->current.timestamp) == 0;
	if (!timestamp_matches)
		return -1;
	if (row == SYSTEM_CPU && (!is_system || !is_cpu))
		return -1;
	if (row == SYSTEM_IO) {
		int is_io = strcmp(fields[CSV_METRIC], "io_throughput") == 0;
		if (!is_system || !is_io)
			return -1;
	}
	if (row >= SYSTEM_METRIC_COUNT) {
		int is_snmp = strcmp(fields[CSV_SOURCE], "snmp") == 0;
		const char *expected_oid = sensor_oids[row - SYSTEM_METRIC_COUNT];
		int oid_matches = strcmp(fields[CSV_METRIC], expected_oid) == 0;
		if (!is_snmp || !oid_matches)
			return -1;
	}

	dashboard_value_t *value = &reader->current.values[row];
	if (fields[CSV_ERROR][0] == '\0') {
		char *end;
		errno = 0;
		double number = strtod(fields[CSV_VALUE], &end);
		int invalid_number = errno != 0 || end == fields[CSV_VALUE] ||
			*end != '\0' || !isfinite(number);
		if (invalid_number)
			return -1;
		status = copy_text(value->value, sizeof(value->value), fields[CSV_VALUE]);
		if (status != 0)
			return -1;
		status = copy_text(value->unit, sizeof(value->unit), fields[CSV_UNIT]);
		if (status != 0)
			return -1;
		value->available = 1;
	} else if (fields[CSV_VALUE][0] != '\0') {
		return -1;
	}

	reader->next_row++;
	if (reader->next_row == FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT) {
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
		if (result != 0)
			break;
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
	if (length < 0 || (size_t)length >= size - *used)
		return -1;
	*used += (size_t)length;
	return 0;
}

static int append_value(char *buffer, size_t size, size_t *used,
			const char *label, const dashboard_value_t *value)
{
	if (!value->available)
		return append_text(buffer, size, used, "%s: non disponibile\n", label);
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
		if (status != 0)
			return -1;
	}
	return 0;
}

static int format_dashboard(char *buffer, size_t size, const dashboard_sample_t *sample)
{
	size_t used = 0;
	int status = append_text(buffer, size, &used, "FUSIONMODULE 800\nCampione: %s\n\n"
				 "SISTEMA LOCALE\n", sample->timestamp);
	if (status != 0)
		return -1;
	status = append_value(buffer, size, &used, "CPU", &sample->values[SYSTEM_CPU]);
	if (status != 0)
		return -1;
	status = append_value(buffer, size, &used, "I/O dischi", &sample->values[SYSTEM_IO]);
	if (status != 0)
		return -1;
	status = append_text(buffer, size, &used, "\nTEMPERATURE\n");
	if (status != 0)
		return -1;
	status = append_sensors(buffer, size, &used, sample, 0, SENSOR_PSU_START);
	if (status != 0)
		return -1;
	status = append_sensors(buffer, size, &used, sample, SENSOR_ENVIRONMENT_START,
				SENSOR_UPS_START);
	if (status != 0)
		return -1;
	status = append_text(buffer, size, &used, "\nALIMENTAZIONE\n");
	if (status != 0)
		return -1;
	status = append_sensors(buffer, size, &used, sample, SENSOR_PSU_START,
				SENSOR_ENVIRONMENT_START);
	if (status != 0)
		return -1;
	status = append_sensors(buffer, size, &used, sample, SENSOR_UPS_START,
				FUSION_SENSOR_COUNT);
	if (status != 0)
		return -1;
	return 0;
}

static size_t receive_response(char *data, size_t size, size_t count, void *context)
{
	response_t *response = context;
	if (size != 0 && count > SIZE_MAX / size)
		return 0;
	size_t bytes = size * count;
	if (bytes >= sizeof(response->data) - response->length)
		return 0;
	memcpy(response->data + response->length, data, bytes);
	response->length += bytes;
	response->data[response->length] = '\0';
	return bytes;
}

static int add_form_field(curl_mime *form, const char *name, const char *value)
{
	curl_mimepart *part = curl_mime_addpart(form);
	if (part == NULL)
		return -1;
	CURLcode status = curl_mime_name(part, name);
	if (status != CURLE_OK)
		return -1;
	status = curl_mime_data(part, value, CURL_ZERO_TERMINATED);
	if (status != CURLE_OK)
		return -1;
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
		if (root != NULL)
			json_object_put(root);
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
		if (has_description)
			message = json_object_get_string(description);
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
			if (delay > 0 && delay <= UINT32_MAX)
				*retry_seconds = (unsigned int)delay;
		}
	}
	if (outcome == TELEGRAM_ERROR)
		fprintf(stderr, "Telegram: richiesta non riuscita (HTTP %ld); nuovo tentativo tra %u secondi.\n",
			status, *retry_seconds);
	json_object_put(root);
	return outcome;
}

static int prepare_telegram_form(curl_mime *form, const char *chat_id,
				 const char *text, const char *message_id)
{
	int status = add_form_field(form, "chat_id", chat_id);
	if (status != 0)
		return -1;
	status = add_form_field(form, "text", text);
	if (status != 0)
		return -1;
	if (message_id != NULL) {
		status = add_form_field(form, "message_id", message_id);
		if (status != 0)
			return -1;
	}
	return 0;
}

static CURLcode configure_curl(CURL *curl, const char *url, curl_mime *form,
			       response_t *response)
{
	CURLcode status = curl_easy_setopt(curl, CURLOPT_URL, url);
	if (status != CURLE_OK)
		return status;
	status = curl_easy_setopt(curl, CURLOPT_MIMEPOST, form);
	if (status != CURLE_OK)
		return status;
	status = curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_response);
	if (status != CURLE_OK)
		return status;
	status = curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
	if (status != CURLE_OK)
		return status;
	status = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 2L);
	if (status != CURLE_OK)
		return status;
	status = curl_easy_setopt(curl, CURLOPT_TIMEOUT, 5L);
	if (status != CURLE_OK)
		return status;
	return curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
}

static telegram_result_t perform_telegram_request(CURL *curl, response_t *response,
						  int64_t *message_id,
						  unsigned int *retry_seconds)
{
	CURLcode status = curl_easy_perform(curl);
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

	return parse_telegram_response(response->data, http_status, message_id, retry_seconds);
}

static telegram_result_t send_dashboard(const char *api_base, const char *token,
					const char *chat_id, const char *text,
					int64_t *message_id, unsigned int *retry_seconds)
{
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
			outcome = perform_telegram_request(curl, &response, message_id, retry_seconds);
		}
	}
	curl_mime_free(form);
	curl_easy_cleanup(curl);
	return outcome;
}

static int monotonic_seconds(double *seconds)
{
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return -1;
	*seconds = (double)now.tv_sec + (double)now.tv_nsec / 1000000000.0;
	return 0;
}

static int run_dashboard(FILE *csv, const char *api_base, const char *token,
			 const char *chat_id)
{

	if (validate_sensor_labels() != 0)
		return -1;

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

	csv_reader_t reader = {0};// Struttura per leggere i campioni dal CSV.
	dashboard_sample_t latest = {0}; // Ultimo campione letto dal CSV.
	int pending = 0;
	int64_t message_id = 0;
	double next_send = 0;

	while (!stopping) 
	{
		int updated; // Indica se ci sono nuovi campioni disponibili.
		int read_status = read_available_samples(csv, &reader, &latest, &updated);
		if (read_status != 0)
			return -1;
		if (updated)
			pending = 1;

		double now;
		if (monotonic_seconds(&now) != 0) {
			perror("Orologio monotono");
			return -1;
		}
		if (pending && now >= next_send) {
			char text[DASHBOARD_SIZE];
			int format_status = format_dashboard(text, sizeof(text), &latest);
			if (format_status != 0) {
				fprintf(stderr, "Dashboard troppo grande.\n");
				return -1;
			}
			unsigned int retry_seconds = 5;
			int was_new = message_id == 0;
			telegram_result_t result = send_dashboard(api_base, token, chat_id, text,
								 &message_id, &retry_seconds);
			if (monotonic_seconds(&now) != 0) {
				perror("Orologio monotono");
				return -1;
			}
			if (result == TELEGRAM_ACCEPTED) {
				if (was_new)
					fprintf(stderr, "Dashboard Telegram creata.\n");
				pending = 0;
				next_send = now + 1;
			} else if (result == TELEGRAM_MESSAGE_NOT_FOUND) {
				fprintf(stderr, "Telegram: messaggio non trovato; ne verra creato uno nuovo.\n");
				message_id = 0;
				next_send = now + 1;
			} else {
				next_send = now + retry_seconds;
			}
		}
		struct timespec pause = {.tv_sec = 1};
		nanosleep(&pause, NULL);
	}
	return 0;
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "Uso: %s percorso_del_csv\n", argv[0]);
		return EXIT_FAILURE;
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
	//Installa gestori per i segnali di interruzione e terminazione
	struct sigaction action = {0};
	action.sa_handler = handle_stop_signal; //Abbina la funzione da chiamare ai segnali di interruzione e terminazione
	sigemptyset(&action.sa_mask);// Inizializza sa_mask a vuoto
	int signal_status = sigaction(SIGINT, &action, NULL); //A ogni SIGINT chiama handle_stop_signal
	if (signal_status == 0) {
		signal_status = sigaction(SIGTERM, &action, NULL); //A ogni SIGTERM chiama handle_stop_signal
	}
	if (signal_status != 0) {
		perror("Installazione gestori segnali");
		fclose(csv);
		return EXIT_FAILURE;
	}
	CURLcode curl_status = curl_global_init(CURL_GLOBAL_DEFAULT); // Inizializza libcurl per telegram
	if (curl_status != CURLE_OK) {
		fprintf(stderr, "Inizializzazione globale libcurl fallita.\n");
		fclose(csv);
		return EXIT_FAILURE;
	}
	int result = run_dashboard(csv, "https://api.telegram.org", token, chat_id);
	curl_global_cleanup();
	if (fclose(csv) != 0) {
		perror("Chiusura CSV");
		return EXIT_FAILURE;
	}
	return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
