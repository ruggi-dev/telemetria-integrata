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
#include "fusion_thresholds.h"
#include "cgroup_limit.h"
#include "telegram_control.h"

#define RESPONSE_SIZE 65536
#define DASHBOARD_SIZE 4096
#define ALARM_HISTORY_LIMIT 10
#define ALARM_HISTORY_ENTRY_SIZE 768
#define ALARM_HISTORY_SIZE (ALARM_HISTORY_LIMIT * ALARM_HISTORY_ENTRY_SIZE + 128)
#define TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS 10
#define TELEGRAM_CONNECT_TIMEOUT_SECONDS 5L
#define TELEGRAM_REQUEST_TIMEOUT_SECONDS 10L
#define DAEMON_CONTROL_ERROR (-1)
#define DAEMON_CONTROL_NO_STOP 0
#define DAEMON_CONTROL_STOP_RECEIVED 1

static const char command_help[] =
	"📋 Comandi disponibili:\n"
	"/temperatura - temperature\n"
	"/alimentazione - alimentazione\n"
	"/sicurezza - sicurezza e UPS\n"
	"/sistema - CPU e I/O\n"
	"/limitazione - livello di limitazione CPU\n"
	"/allarmi - ultimi allarmi\n"
	"/dashboard - campione completo\n"
	"/aiuto - mostra questo elenco";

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

// Gruppi di sensori: ogni gruppo occupa un intervallo [START, prossimo START).
enum {
	SENSOR_PSU_START = 6,
	SENSOR_ENVIRONMENT_START = 8,
	SENSOR_UPS_START = 14,
	SENSOR_SECURITY_START = 19,
	SENSOR_UPS_STATE_START = 24,
	SENSOR_UPS_TEMPERATURE_START = 32,
	SENSOR_UPS_ELECTRICAL_START = 34,
	SENSOR_UPS_BATTERY_START = 42
};

typedef enum {
	TELEGRAM_ERROR = -1,
	TELEGRAM_ACCEPTED = 0,
	TELEGRAM_MESSAGE_NOT_FOUND = 1
} telegram_result_t;

static const char *sensor_oids[] = {
// Macro temporanea.
#define SENSOR_OID(name, unit, divisor, type) name,
// Intera lista di sensori.
	FUSION_SENSORS(SENSOR_OID)
#undef SENSOR_OID
};

/* Etichette brevi (max 15 caratteri) per le righe a colonne fisse dei messaggi. */
static const char *sensor_labels[] = {
	"Mandata 4121", "Mandata 4122",
	"Ritorno 4121", "Ritorno 4122",
	"Corr.fr. 4121", "Corr.fr. 4122",
	"PSU 4121", "PSU 4122",
	"Ambiente 4123", "Ambiente 4124",
	"Umidità 4123", "Umidità 4124",
	"Umid.min 4123", "Umid.min 4124",
	"UPS P.out 4118", "UPS P.out 4119",
	"UPS carico 4118", "UPS carico 4119",
	"Modulo DC 111",
	"Fumo", "Acqua", "Uscita DO ECC", "Relè DO1",
	"Relè DO2",
	"UPS comm 4118", "UPS comm 4119",
	"UPS modo 4118", "UPS modo 4119",
	"UPS avvio 4118", "UPS avvio 4119",
	"UPS parall 4118", "UPS parall 4119",
	"UPS temp 4118", "UPS temp 4119",
	"UPS V.in 4118", "UPS V.in 4119",
	"UPS Hz.in 4118", "UPS Hz.in 4119",
	"UPS V.byp 4118", "UPS V.byp 4119",
	"UPS V.out 4118", "UPS V.out 4119",
	"Batt stato 4118", "Batt stato 4119",
	"Batt car. 4118", "Batt car. 4119",
	"Batt V 4118", "Batt V 4119",
	"Batt A 4118", "Batt A 4119"
};

// Nomi brevi (max 8 caratteri) dei valori enumerati del MIB, indicizzati dal codice meno 1.
static const char *const open_closed_names[] = {"aperto", "chiuso"};
static const char *const relay_names[] = {"NC", "NO"};
static const char *const comm_names[] = {"normale", "anomala"};
static const char *const power_mode_names[] = {
	"nessuna", "bypass", "rete", "batteria", "rete eco", "batt.eco"
};
static const char *const startup_names[] = {"spento", "avvio", "fallito", "avviato"};
static const char *const parallel_names[] = {"singolo", "parall."};
static const char *const battery_names[] = {
	"no conn.", "attesa", "ibernaz.", "manten.",
	"equaliz.", "scarica"
};

typedef struct {
	size_t first;
	size_t end;
	const char *const *names;
	size_t count;
} state_group_t;

#define STATE_GROUP(first, end, names) {first, end, names, sizeof(names) / sizeof((names)[0])}

static const state_group_t state_groups[] = {
	STATE_GROUP(SENSOR_SECURITY_START, SENSOR_SECURITY_START + 3, open_closed_names),
	STATE_GROUP(SENSOR_SECURITY_START + 3, SENSOR_UPS_STATE_START, relay_names),
	STATE_GROUP(SENSOR_UPS_STATE_START, SENSOR_UPS_STATE_START + 2, comm_names),
	STATE_GROUP(SENSOR_UPS_STATE_START + 2, SENSOR_UPS_STATE_START + 4, power_mode_names),
	STATE_GROUP(SENSOR_UPS_STATE_START + 4, SENSOR_UPS_STATE_START + 6, startup_names),
	STATE_GROUP(SENSOR_UPS_STATE_START + 6, SENSOR_UPS_TEMPERATURE_START, parallel_names),
	STATE_GROUP(SENSOR_UPS_BATTERY_START, SENSOR_UPS_BATTERY_START + 2, battery_names)
};

typedef struct {
	// Valore e unità della metrica, se disponibile.
	char value[64];
	char unit[32];
	int available;
} dashboard_value_t;

typedef struct {
	// Ora e metriche del campione.
	char timestamp[64];
	dashboard_value_t values[FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT +
				 ALARM_COUNT_METRIC_COUNT];
} dashboard_sample_t;

// Tipo di vista attualmente mostrata.
typedef enum {
	VIEW_NONE,
	VIEW_TEMPERATURE,
	VIEW_POWER,
	VIEW_SECURITY,
	VIEW_SYSTEM
} dashboard_view_t;

typedef struct {
	// Stato del messaggio aggiornato in tempo reale.
	dashboard_view_t view;
	int64_t message_id;
	int pending;
	double next_send;
} live_view_t;

typedef struct {
	int64_t message_id;
	int pending;
	double next_send;
} dashboard_delivery_t;

typedef struct {
	// Stato dell'invio dello storico allarmi.
	int active;
	int64_t update_id;
	size_t position;
	char text[ALARM_HISTORY_SIZE];
} history_delivery_t;

typedef struct {
	// Campione corrente e prossima riga da leggere.
	dashboard_sample_t current;
	size_t next_row;
} csv_reader_t;

typedef struct {
	// Dati e lunghezza della risposta.
	char data[RESPONSE_SIZE];
	size_t length;
} response_t;

typedef struct {
	// Stato e tempi di recupero della connessione.
	int connected;
	int announced;
	int outage_pending;
	char failure_reason[128];
	double retry_after_until;
} telegram_connection_t;

// Flag di arresto del programma.
static volatile sig_atomic_t stopping;
// Socket per il controllo dell'arresto.
static int shutdown_control_fd = -1;
/* Sensore che determina lo stato CPU; predefinito quello delle soglie termiche. */
static const char *cpu_limit_sensor_oid = CPU_LIMIT_TEMPERATURE_SENSOR_OID;
// Legge il tempo monotono corrente.
static int monotonic_seconds(double *seconds);

// Permette di interrompere il lavoro tra una richiesta Telegram e la successiva.
/**
 * Controlla se è arrivata una richiesta di arresto o se il canale richiede attenzione.
 * @return 1 se è necessario interrompere il lavoro corrente, 0 altrimenti.
 */
static int daemon_control_pending(void)
{
	if (stopping)
	{
		return 1;
	}
	if (shutdown_control_fd < 0)
	{
		return 0;
	}
	char reason;
	ssize_t received = recv(shutdown_control_fd, &reason, 1, MSG_PEEK | MSG_DONTWAIT);
	if (received >= 0)
	{
		return 1;
	}
	return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
}

// Funzione per validare le etichette dei sensori prima di iniziare il ciclo principale.
/**
 * Verifica che le etichette coprano il catalogo dei sensori e i gruppi previsti.
 * @return 0 se il catalogo è valido, -1 se non corrisponde.
 */
static int validate_sensor_labels(void)
{
	size_t label_count = sizeof(sensor_labels) / sizeof(sensor_labels[0]);
	if (label_count != FUSION_SENSOR_COUNT)
	{
		fprintf(stderr, "Il numero di sensori e di etichette non corrisponde.\n");
		return -1;
	}
	if (label_count < SENSOR_UPS_BATTERY_START)
	{
		fprintf(stderr, "Il catalogo dei sensori non contiene tutti i gruppi previsti.\n");
		return -1;
	}
	return 0;
}

/**
 * Registra il segnale di arresto per consentire al ciclo di terminare.
 * @param signal_number Numero del segnale ricevuto.
 */
static void handle_stop_signal(int signal_number)
{
	stopping = signal_number;
}

// Il CSV viene letto progressivamente e i campioni incompleti restano in attesa.
/**
 * Separa i campi di una riga CSV, gestendo le virgolette raddoppiate.
 * La riga viene modificata e i puntatori risultanti rimangono al suo interno.
 * @param line Riga completa terminata da newline, modificata durante la lettura.
 * @param fields Array in cui salvare i puntatori ai campi.
 * @return 0 se la riga è valida, -1 se il formato non è riconosciuto.
 */
static int parse_csv_line(char *line, char *fields[CSV_FIELDS])
{
	char *cursor = line;

	for (size_t i = 0; i < CSV_FIELDS; i++)
	{
		if (*cursor != '"')
		{
			return -1;
		}
		cursor++;
		char *destination = cursor;
		fields[i] = destination;
		int closed = 0;
		while (*cursor != '\0')
		{
			if (*cursor == '"')
			{
				cursor++;
				if (*cursor != '"')
				{
					closed = 1;
					break;
				}
			}
			*destination++ = *cursor++;
		}
		if (!closed)
		{
			return -1;
		}
		char delimiter = *cursor;
		char expected_delimiter = i + 1 == CSV_FIELDS ? '\n' : ',';
		if (delimiter != expected_delimiter)
		{
			return -1;
		}
		*destination = '\0';
		cursor++;
	}
	return *cursor == '\0' ? 0 : -1;
}

/**
 * Copia una stringa in un buffer di dimensione limitata.
 * @param destination Buffer di destinazione.
 * @param size Capacità del buffer, incluso il terminatore.
 * @param source Stringa da copiare.
 * @return 0 se la copia riesce, -1 in caso di errore o troncamento.
 */
static int copy_text(char *destination, size_t size, const char *source)
{
	int length = snprintf(destination, size, "%s", source);
	return length < 0 || (size_t)length >= size ? -1 : 0;
}

static int validate_alarm_row(char *fields[CSV_FIELDS])
{
	int valid_event = strcmp(fields[CSV_METRIC], "NUOVO") == 0 ||
			  strcmp(fields[CSV_METRIC], "RIENTRATO") == 0;
	int has_value = fields[CSV_VALUE][0] != '\0';
	int has_error = fields[CSV_ERROR][0] != '\0';
	if (!valid_event || !has_value || has_error)
	{
		return -1;
	}
	return 0;
}

static int validate_sample_row(char *fields[CSV_FIELDS], const csv_reader_t *reader,
			       int is_system, int is_cpu)
{
	size_t row = reader->next_row;
	// calcola il numero totale di righe attese nel CSV
	const size_t total_rows = FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT + ALARM_COUNT_METRIC_COUNT;
	if (row >= total_rows) // se il numero di righe supera il totale atteso
	{
		return -1;
	}
	// se il timestamp della riga non corrisponde a quello atteso
	if (strcmp(fields[CSV_TIMESTAMP], reader->current.timestamp) != 0)
	{
		return -1;
	}
	// se la riga corrisponde alla metrica CPU del sistema e non è una riga di sistema o CPU
	if (row == SYSTEM_CPU && (!is_system || !is_cpu))
	{
		return -1;
	}
	// se la riga corrisponde alla metrica IO del sistema e non è una riga di sistema o IO
	if (row == SYSTEM_IO &&
	    (!is_system || strcmp(fields[CSV_METRIC], "io_throughput") != 0))
	{
		return -1;
	}
	// se la riga si trova oltre le metriche di sistema ma prima dei sensori Fusion
	if (row >= SYSTEM_METRIC_COUNT && row < SYSTEM_METRIC_COUNT + FUSION_SENSOR_COUNT)
	{
		// Controlla che il sensore provenga da SNMP e corrisponda all'OID atteso.
		size_t sensor_index = row - SYSTEM_METRIC_COUNT;
		
		if (strcmp(fields[CSV_SOURCE], "snmp") != 0 ||
		    strcmp(fields[CSV_METRIC], sensor_oids[sensor_index]) != 0)
		{
			return -1;
		}
	}
	// se la riga si trova oltre le metriche di sistema e i sensori Fusion, deve essere una riga di allarme
	if (row >= SYSTEM_METRIC_COUNT + FUSION_SENSOR_COUNT)
	{
		size_t alarm_index = row - SYSTEM_METRIC_COUNT - FUSION_SENSOR_COUNT;
		if (!is_system ||
		    strcmp(fields[CSV_METRIC], alarm_count_metrics[alarm_index]) != 0)
		{
			return -1;
		}
	}
	return 0;
}

static int read_sample_value(char *fields[CSV_FIELDS], dashboard_value_t *value)
{
	if (fields[CSV_ERROR][0] != '\0')
	{
		if (fields[CSV_VALUE][0] != '\0')
		{
			return -1;
		}
		return 0;
	}

	char *end;
	errno = 0;
	double number = strtod(fields[CSV_VALUE], &end);
	int invalid_number =
	    errno != 0 || end == fields[CSV_VALUE] || *end != '\0' || !isfinite(number);
	if (invalid_number)
	{
		return -1;
	}
	int status = copy_text(value->value, sizeof(value->value), fields[CSV_VALUE]);
	if (status != 0)
	{
		return -1;
	}
	status = copy_text(value->unit, sizeof(value->unit), fields[CSV_UNIT]);
	if (status != 0)
	{
		return -1;
	}
	value->available = 1;
	return 0;
}

/**
 * Valida una riga e aggiorna il campione progressivamente; le righe degli
 * eventi di allarme vengono validate senza aggiungerle al campione.
 * @param reader Stato del campione in costruzione.
 * @param line Riga CSV modificabile.
 * @param sample Destinazione del campione completato.
 * @return 1 se il campione è completo, 0 se non lo è ancora, -1 se la riga è invalida.
 */
static int read_csv_row(csv_reader_t *reader, char *line, dashboard_sample_t *sample)
{
	char *fields[CSV_FIELDS];
	int status = parse_csv_line(line, fields);
	if (status != 0)
	{
		return -1;
	}

	int is_alarm = strcmp(fields[CSV_SOURCE], "alarm") == 0;
	if (is_alarm)
	{
		return validate_alarm_row(fields);
	}

	int is_system = strcmp(fields[CSV_SOURCE], "system") == 0;
	int is_cpu = strcmp(fields[CSV_METRIC], "cpu_usage") == 0;
	if (is_system && is_cpu)
	{
		if (reader->next_row != 0)
		{
			return -1;
		}
		memset(&reader->current, 0, sizeof(reader->current));
		reader->next_row = 0;
		status = copy_text(reader->current.timestamp, sizeof(reader->current.timestamp),
				   fields[CSV_TIMESTAMP]);
		if (status != 0)
		{
			return -1;
		}
	}

	const size_t total_rows =
	    FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT + ALARM_COUNT_METRIC_COUNT;

	// controlla se la riga corrente è valida per il campione in costruzione
	status = validate_sample_row(fields, reader, is_system, is_cpu);
	if (status != 0)
	{
		return -1;
	}
	dashboard_value_t *value = &reader->current.values[reader->next_row];
	status = read_sample_value(fields, value);
	if (status != 0)
	{
		return -1;
	}

	reader->next_row++;
	if (reader->next_row == total_rows)
	{
		*sample = reader->current;
		reader->next_row = 0;
		return 1;
	}
	return 0;
}

/* Rilegge le righe incomplete dopo il prossimo flush del daemon. */
/**
 * Legge le righe disponibili e conserva l'ultimo campione completo.
 * @param csv File CSV aperto in lettura alla posizione corrente.
 * @param reader Stato della lettura, mantenuto tra chiamate successive.
 * @param latest Destinazione dell'ultimo campione completo.
 * @param updated Impostato a 1 se è stato letto almeno un nuovo campione, altrimenti 0.
 * @return 0 se la lettura riesce, -1 per errore, dati invalidi o troncamento del file.
 */
static int read_available_samples(FILE *csv, csv_reader_t *reader, dashboard_sample_t *latest,
				  int *updated)
{
	char *line = NULL;   // Buffer per leggere le righe del CSV.
	size_t capacity = 0; // Capacità iniziale del buffer per le righe del CSV.
	int result = 0;
	*updated = 0;
	clearerr(csv); // Pulisce eventuali errori precedenti sul file CSV.

	off_t position = ftello(csv); // Salva la posizione corrente nel file CSV
	struct stat file_info;
	if (position < 0)
	{
		perror("Controllo CSV");
		return -1;
	}

	// Ottiene informazioni sul file e le salva in file_info.
	int descriptor = fileno(csv);
	int file_status = fstat(descriptor, &file_info);
	if (file_status != 0)
	{
		perror("Controllo CSV");
		return -1;
	}
	// Controlla se il file regolare è stato troncato rispetto alla posizione salvata.
	int csv_was_truncated = S_ISREG(file_info.st_mode) && file_info.st_size < position;
	if (csv_was_truncated)
	{
		fprintf(stderr, "Il CSV e stato troncato: riavvia la dashboard.\n");
		return -1;
	}
	ssize_t length = getline(&line, &capacity, csv); // Legge la prima riga disponibile del CSV.
	while (length >= 0)
	{
		if (length == 0 || line[length - 1] != '\n')
		{
			// in caso di errore riporta la posizione del file CSV a quella salvata in precedenza.
			int restore_status = fseeko(csv, position, SEEK_SET);
			if (restore_status != 0)
			{
				perror("Ripristino posizione CSV");
				result = -1;
			}
			break;
		}
		int row_result = read_csv_row(reader, line, latest);
		switch (row_result)
		{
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
		{
			break;
		}
		position = ftello(csv);
		if (position < 0)
		{
			perror("Posizione CSV");
			result = -1;
			break;
		}
		length = getline(&line, &capacity, csv);
	}
	int read_error = ferror(csv);
	if (read_error)
	{
		perror("Lettura CSV");
		result = -1;
	}
	free(line);
	return result;
}

// Le funzioni di formattazione condividono il controllo dello spazio disponibile.
/**
 * Aggiunge testo formattato a un buffer e aggiorna la posizione utilizzata.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Numero di byte già utilizzati, aggiornato dopo la scrittura.
 * @param format Formato compatibile con printf.
 * @param ... Argomenti richiesti dal formato.
 * @return 0 se il testo è stato aggiunto, -1 in caso di errore o spazio insufficiente.
 */
static int append_text(char *buffer, size_t size, size_t *used, const char *format, ...)
{
	va_list args;
	va_start(args, format);
	int length = vsnprintf(buffer + *used, size - *used, format, args);
	va_end(args);
	if (length < 0 || (size_t)length >= size - *used)
	{
		return -1;
	}
	*used += (size_t)length;
	return 0;
}

/**
 * Aggiunge una riga "etichetta: valore unita" in testo normale.
 * @return 0 se la riga e stata aggiunta, -1 se lo spazio non e sufficiente.
 */
static int append_row(char *buffer, size_t size, size_t *used, const char *label,
		      const char *value, const char *unit)
{
	if (append_text(buffer, size, used, "%s: %s", label, value) != 0)
	{
		return -1;
	}
	if (unit != NULL && unit[0] != '\0' && append_text(buffer, size, used, " %s", unit) != 0)
	{
		return -1;
	}
	return append_text(buffer, size, used, "\n");
}

/** Aggiunge il titolo di una sezione. */
static int append_section(char *buffer, size_t size, size_t *used, const char *title)
{
	return append_text(buffer, size, used, "%s\n", title);
}


/**
 * Formatta un evento di allarme con gravità, descrizione e orari disponibili.
 * @param buffer Buffer che riceve il testo dell'evento.
 * @param size Capacità del buffer.
 * @param fields Campi della riga di allarme già separati.
 * @return 0 se la formattazione riesce, -1 se vengono superate le dimensioni consentite.
 */
static int format_alarm_entry(char *buffer, size_t size, char *fields[CSV_FIELDS])
{
	const char marker[] = " | ora ECC800: ";
	const char *time_marker = NULL;
	for (const char *match = strstr(fields[CSV_VALUE], marker); match != NULL;
	     match = strstr(match + 1, marker))
	{
		time_marker = match;
	}
	int is_returned = strcmp(fields[CSV_METRIC], "RIENTRATO") == 0;
	const char *start = "n.d.";
	const char *description_end = fields[CSV_VALUE] + strlen(fields[CSV_VALUE]);
	if (time_marker != NULL)
	{
		start = time_marker + sizeof(marker) - 1;
		description_end = time_marker;
		const char *position = NULL;
		for (const char *match = strstr(fields[CSV_VALUE], " | posizione ");
		     match != NULL && match < time_marker;
		     match = strstr(match + 1, " | posizione "))
		{
			position = match;
		}
		if (!is_returned && position != NULL)
		{
			const char *detected = strstr(position, " | rilevato: ");
			if (detected != NULL && detected < time_marker)
			{
				description_end = detected;
			}
		}
		if (*start == '\0')
		{
			start = "n.d.";
		}
	}
	char description[ALARM_HISTORY_ENTRY_SIZE];
	size_t description_length = (size_t)(description_end - fields[CSV_VALUE]);
	if (description_length >= sizeof(description))
	{
		return -1;
	}
	memcpy(description, fields[CSV_VALUE], description_length);
	description[description_length] = '\0';

	char *index = description;
	char *level = strstr(index, " | ");
	char *text = level != NULL ? strstr(level + 3, " | ") : NULL;
	if (level != NULL && text != NULL && index[0] == '#')
	{
		*level = '\0';
		level += 3;
		*text = '\0';
		text += 3;
	}
	else
	{
		index = NULL;
		level = NULL;
		text = description;
	}

	char *position = NULL;
	for (char *match = strstr(text, " | posizione "); match != NULL;
	     match = strstr(match + 1, " | posizione "))
	{
		position = match;
	}
	if (position != NULL)
	{
		char *number = position + strlen(" | posizione ");
		int valid_position = *number != '\0';
		for (char *p = number; *p != '\0'; p++)
		{
			if (*p < '0' || *p > '9')
			{
				valid_position = 0;
			}
		}
		if (valid_position)
		{
			*position = '\0';
			position = number;
		}
		else
		{
			position = NULL;
		}
	}

	const char *indicator = "⚪";
	int is_critical = level != NULL && strcmp(level, "Critical") == 0;
	int is_major = level != NULL && strcmp(level, "Major") == 0;
	int is_minor = level != NULL && strcmp(level, "Minor") == 0;
	int is_warning = level != NULL && strcmp(level, "Warning") == 0;
	if (is_returned)
	{
		indicator = "🟢";
	}
	else if (is_critical)
	{
		indicator = "🔴";
	}
	else if (is_major)
	{
		indicator = "🟠";
	}
	else if (is_minor)
	{
		indicator = "🟡";
	}
	else if (is_warning)
	{
		indicator = "🔵";
	}

	size_t used = 0;
	int formatting_failed =
	    append_text(buffer, size, &used, "%s %s", indicator, fields[CSV_METRIC]) != 0 ||
	    (level != NULL && append_text(buffer, size, &used, " · %s", level) != 0) ||
	    (index != NULL && append_text(buffer, size, &used, " · %s", index) != 0) ||
	    append_text(buffer, size, &used, "\n%s\n%s: %s", text, "Inizio", start) != 0 ||
	    (position != NULL &&
	     append_text(buffer, size, &used, "\n%s: %s", "Posiz.", position) != 0) ||
	    (is_returned && append_text(buffer, size, &used, "\n%s: %s", "Rientro",
					fields[CSV_TIMESTAMP]) != 0) ||
	    (!is_returned && time_marker == NULL &&
	     append_text(buffer, size, &used, "\n%s: %s", "Rilevato", fields[CSV_TIMESTAMP]) != 0);
	if (formatting_failed)
	{
		return -1;
	}
	return 0;
}

/**
 * Legge dal CSV e formatta gli ultimi eventi di allarme in ordine di registrazione.
 * @param csv_path Percorso del CSV da consultare.
 * @param buffer Buffer che riceve lo storico.
 * @param size Capacità del buffer.
 * @return 0 se lo storico è pronto, -1 per errori di lettura o formattazione.
 */
static int format_alarm_history(const char *csv_path, char *buffer, size_t size)
{
	char entries[ALARM_HISTORY_LIMIT][ALARM_HISTORY_ENTRY_SIZE] = {{0}};
	size_t count = 0;
	size_t next = 0;
	FILE *csv = fopen(csv_path, "r");
	if (csv == NULL)
	{
		perror("Apertura CSV per storico allarmi");
		return -1;
	}

	char *line = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&line, &capacity, csv);
	int valid_header = length >= 0 &&
	    strcmp(line, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") == 0;
	if (!valid_header)
	{
		fprintf(stderr, "Intestazione CSV non valida per lo storico allarmi.\n");
		free(line);
		fclose(csv);
		return -1;
	}

	char *fields[CSV_FIELDS];
	int status = 0;
	length = getline(&line, &capacity, csv);
	while (length >= 0)
	{
		if (length == 0 || line[length - 1] != '\n')
		{
			break;
		}
		int row_status = parse_csv_line(line, fields);
		if (row_status != 0)
		{
			status = -1;
			break;
		}
		int is_alarm = strcmp(fields[CSV_SOURCE], "alarm") == 0;
		if (!is_alarm)
		{
			length = getline(&line, &capacity, csv);
			continue;
		}
		int event_status = validate_alarm_row(fields);
		if (event_status != 0)
		{
			status = -1;
			break;
		}
		int entry_status = format_alarm_entry(entries[next], sizeof(entries[next]), fields);
		if (entry_status != 0)
		{
			status = -1;
			break;
		}
		next = (next + 1) % ALARM_HISTORY_LIMIT;
		if (count < ALARM_HISTORY_LIMIT)
		{
			count++;
		}
		length = getline(&line, &capacity, csv);
	}
	int read_error = ferror(csv);
	if (read_error)
	{
		status = -1;
	}
	free(line);
	int close_status = fclose(csv);
	if (close_status != 0)
	{
		status = -1;
	}
	if (status != 0)
	{
		fprintf(stderr, "Lettura CSV non valida durante lo storico allarmi.\n");
		return -1;
	}

	size_t used = 0;
	if (count == 0)
	{
		return append_text(buffer, size, &used,
				   "📋 Storico allarmi\nNessun evento nel CSV.\n");
	}
	int append_status = append_text(buffer, size, &used, "📋 Storico allarmi · ultimi %zu\n", count);
	if (append_status != 0)
	{
		return -1;
	}
	size_t first = (next + ALARM_HISTORY_LIMIT - count) % ALARM_HISTORY_LIMIT;
	for (size_t i = 0; i < count; i++)
	{
		size_t index = (first + i) % ALARM_HISTORY_LIMIT;
		append_status = append_text(buffer, size, &used, i == 0 ? "\n%s" : "\n\n%s",
					    entries[index]);
		if (append_status != 0)
		{
			return -1;
		}
	}
	return 0;
}

/**
 * Aggiunge un valore con etichetta e unità, oppure lo segnala come non disponibile.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param label Etichetta da mostrare.
 * @param value Valore e unità del campione.
 * @return 0 se la formattazione riesce, -1 se lo spazio non è sufficiente.
 */
static int append_value(char *buffer, size_t size, size_t *used, const char *label,
			const dashboard_value_t *value)
{
	if (!value->available)
	{
		return append_row(buffer, size, used, label, "n.d.", "");
	}
	const char *unit = strcmp(value->unit, "C") == 0 ? "°C" : value->unit;
	char number[32];
	snprintf(number, sizeof(number), "%.2f", strtod(value->value, NULL));
	return append_row(buffer, size, used, label, number, unit);
}

/**
 * Aggiunge un sensore a stati mostrando il nome del codice MIB invece del numero.
 * @param sensor Indice del sensore nel catalogo.
 * @param value Valore del campione, con il codice numerico del MIB.
 * @return 0 se la formattazione riesce, -1 se lo spazio non è sufficiente.
 */
static int append_state(char *buffer, size_t size, size_t *used, size_t sensor,
			const dashboard_value_t *value)
{
	const char *name = "sconosciuto";
	long code = strtol(value->value, NULL, 10);
	for (size_t i = 0; i < sizeof(state_groups) / sizeof(state_groups[0]); i++)
	{
		const state_group_t *group = &state_groups[i];
		int in_group = sensor >= group->first && sensor < group->end;
		int known_code = code >= 1 && (size_t)code <= group->count;
		if (in_group && known_code)
		{
			name = group->names[code - 1];
		}
	}
	return append_row(buffer, size, used, sensor_labels[sensor], name, "");
}

/**
 * Aggiunge le etichette e i valori dei sensori nell'intervallo indicato.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param sample Campione da cui leggere i valori.
 * @param first Indice del primo sensore, incluso.
 * @param end Indice finale dei sensori, escluso.
 * @return 0 se tutti i valori sono stati aggiunti, -1 in caso di errore.
 */
static int append_sensors(char *buffer, size_t size, size_t *used, const dashboard_sample_t *sample,
			  size_t first, size_t end)
{
	for (size_t i = first; i < end; i++)
	{
		const dashboard_value_t *value = &sample->values[i + SYSTEM_METRIC_COUNT];
		int status;
		if (strcmp(value->unit, "state") == 0)
		{
			status = append_state(buffer, size, used, i, value);
		}
		else
		{
			status = append_value(buffer, size, used, sensor_labels[i], value);
		}
		if (status != 0)
		{
			return -1;
		}
	}
	return 0;
}

/**
 * Aggiunge la sezione delle metriche CPU e I/O locali.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param sample Campione da visualizzare.
 * @return 0 se la sezione è stata aggiunta, -1 in caso di errore.
 */
static int append_system(char *buffer, size_t size, size_t *used, const dashboard_sample_t *sample)
{
	int formatting_failed = append_section(buffer, size, used, "🖥 SISTEMA LOCALE") != 0 ||
	    append_value(buffer, size, used, "CPU", &sample->values[SYSTEM_CPU]) != 0 ||
	    append_value(buffer, size, used, "I/O dischi", &sample->values[SYSTEM_IO]) != 0;
	if (formatting_failed)
	{
		return -1;
	}
	return 0;
}

/**
 * Aggiunge la sezione delle temperature del modulo e dell'ambiente.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param sample Campione da visualizzare.
 * @return 0 se la sezione è stata aggiunta, -1 in caso di errore.
 */
static int append_temperatures(char *buffer, size_t size, size_t *used,
			       const dashboard_sample_t *sample)
{
	int formatting_failed = append_section(buffer, size, used, "🌡 TEMPERATURE") != 0 ||
	    append_sensors(buffer, size, used, sample, 0, SENSOR_PSU_START) != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_ENVIRONMENT_START,
			   SENSOR_UPS_START) != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_UPS_TEMPERATURE_START,
			   SENSOR_UPS_ELECTRICAL_START) != 0;
	if (formatting_failed)
	{
		return -1;
	}
	return 0;
}

/**
 * Aggiunge la sezione delle metriche di alimentazione.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param sample Campione da visualizzare.
 * @return 0 se la sezione è stata aggiunta, -1 in caso di errore.
 */
static int append_power(char *buffer, size_t size, size_t *used, const dashboard_sample_t *sample)
{
	int formatting_failed = append_section(buffer, size, used, "⚡ ALIMENTAZIONE") != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_PSU_START,
			   SENSOR_ENVIRONMENT_START) != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_UPS_START,
			   SENSOR_SECURITY_START) != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_UPS_ELECTRICAL_START,
			   FUSION_SENSOR_COUNT) != 0;
	if (formatting_failed)
	{
		return -1;
	}
	return 0;
}

/**
 * Aggiunge la sezione dei contatti di sicurezza e dello stato degli UPS.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param sample Campione da visualizzare.
 * @return 0 se la sezione è stata aggiunta, -1 in caso di errore.
 */
static int append_security(char *buffer, size_t size, size_t *used,
			   const dashboard_sample_t *sample)
{
	int formatting_failed = append_section(buffer, size, used, "🛡 SICUREZZA E UPS") != 0 ||
	    append_sensors(buffer, size, used, sample, SENSOR_SECURITY_START,
			   SENSOR_UPS_TEMPERATURE_START) != 0;
	if (formatting_failed)
	{
		return -1;
	}
	return 0;
}

/**
 * Aggiunge il conteggio di una categoria di allarme come numero intero.
 * @param buffer Buffer di destinazione.
 * @param size Capacità totale del buffer.
 * @param used Posizione di scrittura, aggiornata al termine.
 * @param label Etichetta della categoria.
 * @param value Conteggio o indicazione di valore non disponibile.
 * @return 0 se il conteggio è stato aggiunto, -1 in caso di errore.
 */
static int append_alarm_count(char *buffer, size_t size, size_t *used, const char *label,
			      const dashboard_value_t *value)
{
	if (!value->available)
	{
		return append_row(buffer, size, used, label, "n.d.", "");
	}
	char number[32];
	snprintf(number, sizeof(number), "%.0f", strtod(value->value, NULL));
	return append_row(buffer, size, used, label, number, "");
}

/**
 * Compone il messaggio completo della dashboard a partire da un campione.
 * @param buffer Buffer che riceve il messaggio.
 * @param size Capacità del buffer.
 * @param sample Campione con metriche e conteggi degli allarmi.
 * @return 0 se il messaggio è pronto, -1 in caso di errore di formattazione.
 */
static int format_dashboard(char *buffer, size_t size, const dashboard_sample_t *sample)
{
	size_t used = 0;
	int formatting_failed =
	    append_text(buffer, size, &used, "📊 FUSIONMODULE 800\nCampione: %s\n\n",
			sample->timestamp) != 0 ||
	    append_system(buffer, size, &used, sample) != 0 ||
	    append_text(buffer, size, &used, "\n") != 0 ||
	    append_temperatures(buffer, size, &used, sample) != 0 ||
	    append_text(buffer, size, &used, "\n") != 0 ||
	    append_power(buffer, size, &used, sample) != 0 ||
	    append_text(buffer, size, &used, "\n") != 0 ||
	    append_security(buffer, size, &used, sample) != 0;
	if (formatting_failed)
	{
		return -1;
	}
	size_t alarms = FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT;
	formatting_failed = append_text(buffer, size, &used, "\n") != 0 ||
	    append_section(buffer, size, &used, "🚨 ALLARMI ATTIVI") != 0 ||
	    append_alarm_count(buffer, size, &used, "Critical",
			       &sample->values[alarms + ALARM_CRITICAL]) != 0 ||
	    append_alarm_count(buffer, size, &used, "Major",
			       &sample->values[alarms + ALARM_MAJOR]) != 0 ||
	    append_alarm_count(buffer, size, &used, "Minor",
			       &sample->values[alarms + ALARM_MINOR]) != 0;
	if (formatting_failed)
	{
		return -1;
	}
	return 0;
}

/**
 * Compone il messaggio di una vista di categoria o un avviso se manca il campione.
 * @param buffer Buffer che riceve il messaggio.
 * @param size Capacità del buffer.
 * @param view Categoria da visualizzare.
 * @param sample Ultimo campione disponibile.
 * @param have_sample Indica se il campione è disponibile.
 * @return 0 se il messaggio è pronto, -1 se la vista o la formattazione non è valida.
 */
static int format_live_view(char *buffer, size_t size, dashboard_view_t view,
			    const dashboard_sample_t *sample, int have_sample)
{
	size_t used = 0;
	if (!have_sample)
	{
		return append_text(
		    buffer, size, &used,
		    "⌛ Campione non ancora disponibile; la vista si aggiornera automaticamente.");
	}
	int append_status = append_text(buffer, size, &used,
					"📊 FUSIONMODULE 800\nCampione: %s\n\n",
					sample->timestamp);
	if (append_status != 0)
	{
		return -1;
	}
	if (view == VIEW_TEMPERATURE)
	{
		return append_temperatures(buffer, size, &used, sample);
	}
	if (view == VIEW_POWER)
	{
		return append_power(buffer, size, &used, sample);
	}
	if (view == VIEW_SECURITY)
	{
		return append_security(buffer, size, &used, sample);
	}
	if (view == VIEW_SYSTEM)
	{
		return append_system(buffer, size, &used, sample);
	}
	fprintf(stderr, "Vista dashboard non valida.\n");
	return -1;
}

// Le richieste HTTP raccolgono la risposta prima di interpretare il JSON Telegram.
/**
 * Callback libcurl che aggiunge i dati ricevuti al buffer della risposta.
 * @param data Blocco di dati ricevuto.
 * @param size Dimensione di ciascun elemento.
 * @param count Numero di elementi ricevuti.
 * @param context Puntatore alla struttura response_t di destinazione.
 * @return Numero di byte copiati, oppure 0 se i dati non possono essere contenuti.
 */
static size_t receive_response(char *data, size_t size, size_t count, void *context)
{
	response_t *response = context;
	if (size != 0 && count > SIZE_MAX / size)
	{
		return 0;
	}
	size_t bytes = size * count;
	if (bytes >= sizeof(response->data) - response->length)
	{
		return 0;
	}
	memcpy(response->data + response->length, data, bytes);
	response->length += bytes;
	response->data[response->length] = '\0';
	return bytes;
}

/**
 * Aggiunge un campo testuale a un modulo MIME libcurl.
 * @param form Modulo da completare.
 * @param name Nome del campo.
 * @param value Valore del campo.
 * @return 0 se il campo è stato aggiunto, -1 in caso di errore libcurl.
 */
static int add_form_field(curl_mime *form, const char *name, const char *value)
{
	curl_mimepart *part = curl_mime_addpart(form);
	if (part == NULL)
	{
		return -1;
	}
	CURLcode status = curl_mime_name(part, name);
	if (status != CURLE_OK)
	{
		return -1;
	}
	status = curl_mime_data(part, value, CURL_ZERO_TERMINATED);
	if (status != CURLE_OK)
	{
		return -1;
	}
	return 0;
}

/**
 * Estrae parameters.retry_after da una risposta JSON, se presente e valido.
 * @param root Oggetto JSON della risposta Telegram.
 * @param retry_seconds Attesa aggiornata in secondi; resta invariata se non valida.
 */
static void read_retry_delay(struct json_object *root, unsigned int *retry_seconds)
{
	struct json_object *parameters = NULL;
	struct json_object *retry_after = NULL;
	int has_retry_delay = json_object_object_get_ex(root, "parameters", &parameters) &&
			      json_object_object_get_ex(parameters, "retry_after", &retry_after) &&
			      json_object_is_type(retry_after, json_type_int);
	if (has_retry_delay)
	{
		int64_t delay = json_object_get_int64(retry_after);
		if (delay > 0 && delay <= UINT32_MAX)
		{
			*retry_seconds = (unsigned int)delay;
		}
	}
}

/**
 * Interpreta la risposta all'invio o alla modifica di un messaggio Telegram.
 * @param text Corpo JSON della risposta.
 * @param status Codice HTTP ricevuto.
 * @param message_id Identificativo da modificare, oppure 0 per un nuovo messaggio;
 *                   viene aggiornato con l'identificativo creato.
 * @param retry_seconds Attesa aggiornata se Telegram comunica retry_after.
 * @return Esito della richiesta, inclusa l'eventuale assenza del messaggio da modificare.
 */
static telegram_result_t parse_telegram_response(const char *text, long status, int64_t *message_id,
						 unsigned int *retry_seconds)
{
	struct json_object *root = json_tokener_parse(text);
	struct json_object *ok = NULL, *result = NULL, *value = NULL;
	telegram_result_t outcome = TELEGRAM_ERROR;
	int root_is_object = root != NULL && json_object_is_type(root, json_type_object);
	if (!root_is_object)
	{
		fprintf(stderr, "Telegram: risposta JSON non valida (HTTP %ld).\n", status);
		if (root != NULL)
		{
			json_object_put(root);
		}
		return TELEGRAM_ERROR;
	}
	int request_accepted = status == 200 && json_object_object_get_ex(root, "ok", &ok) &&
			       json_object_is_type(ok, json_type_boolean) &&
			       json_object_get_boolean(ok);

	if (request_accepted)
	{
		if (*message_id != 0)
		{
			outcome = TELEGRAM_ACCEPTED;
		}
		else
		{
			int has_message_id =
			    json_object_object_get_ex(root, "result", &result) &&
			    json_object_object_get_ex(result, "message_id", &value) &&
			    json_object_is_type(value, json_type_int) &&
			    json_object_get_int64(value) > 0;
			if (has_message_id)
			{
				*message_id = json_object_get_int64(value);
				outcome = TELEGRAM_ACCEPTED;
			}
		}
	}
	else
	{
		struct json_object *description = NULL;
		const char *message = "";
		int has_description =
		    json_object_object_get_ex(root, "description", &description) &&
		    json_object_is_type(description, json_type_string);
		if (has_description)
		{
			message = json_object_get_string(description);
		}
		int edit_rejected = *message_id != 0 && status == 400;
		int message_unchanged =
		    edit_rejected && strstr(message, "message is not modified") != NULL;
		int message_not_found =
		    edit_rejected && strstr(message, "message to edit not found") != NULL;
		if (message_unchanged)
		{
			outcome = TELEGRAM_ACCEPTED;
		}
		else if (message_not_found)
		{
			outcome = TELEGRAM_MESSAGE_NOT_FOUND;
		}
		if (status == 429)
		{
			read_retry_delay(root, retry_seconds);
		}
	}
	if (outcome == TELEGRAM_ERROR)
	{
		fprintf(stderr,
			"Telegram: richiesta non riuscita (HTTP %ld); nuovo tentativo tra %u "
			"secondi.\n",
			status, *retry_seconds);
	}
	json_object_put(root);
	return outcome;
}

/**
 * Prepara i campi MIME necessari per inviare o modificare un messaggio.
 * @param form Modulo MIME da completare.
 * @param chat_id Identificativo testuale della chat.
 * @param text Testo del messaggio.
 * @param message_id Identificativo del messaggio da modificare, o NULL per crearne uno.
 * @return 0 se il modulo è pronto, -1 in caso di errore.
 */
static int prepare_telegram_form(curl_mime *form, const char *chat_id, const char *text,
				 const char *message_id)
{
	int status = add_form_field(form, "chat_id", chat_id);
	if (status != 0)
	{
		return -1;
	}
	status = add_form_field(form, "text", text);
	if (status != 0)
	{
		return -1;
	}
	if (message_id != NULL)
	{
		status = add_form_field(form, "message_id", message_id);
		if (status != 0)
		{
			return -1;
		}
	}
	return 0;
}

// Configura allo stesso modo i timeout per invii e ricezione dei comandi.
/**
 * Configura URL, risposta e timeout di una richiesta libcurl.
 * @param curl Handle della richiesta.
 * @param url Indirizzo completo del metodo Telegram.
 * @param form Modulo MIME per una richiesta POST, o NULL per GET.
 * @param response Buffer in cui raccogliere la risposta.
 * @return CURLE_OK se la configurazione riesce, altrimenti il codice libcurl.
 */
static CURLcode configure_curl(CURL *curl, const char *url, curl_mime *form, response_t *response)
{
	CURLcode status = curl_easy_setopt(curl, CURLOPT_URL, url);
	if (status != CURLE_OK)
	{
		return status;
	}
	if (form != NULL)
	{
		status = curl_easy_setopt(curl, CURLOPT_MIMEPOST, form);
		if (status != CURLE_OK)
		{
			return status;
		}
	}
	status = curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_response);
	if (status != CURLE_OK)
	{
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);
	if (status != CURLE_OK)
	{
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, TELEGRAM_CONNECT_TIMEOUT_SECONDS);
	if (status != CURLE_OK)
	{
		return status;
	}
	status = curl_easy_setopt(curl, CURLOPT_TIMEOUT, TELEGRAM_REQUEST_TIMEOUT_SECONDS);
	if (status != CURLE_OK)
	{
		return status;
	}
	return curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
}

/**
 * Aggiorna lo stato della comunicazione e registra eventuali interruzioni o ripristini.
 * Lo stato riguarda il trasporto libcurl, non l'esito HTTP della richiesta.
 * @param connection Stato della comunicazione Telegram.
 * @param status Esito libcurl della richiesta.
 */
static void record_telegram_transport(telegram_connection_t *connection, CURLcode status)
{
	if (status == CURLE_OK)
	{
		if (connection->connected < 0 && connection->announced)
		{
			fprintf(stderr, "Telegram: comunicazione ripristinata.\n");
		}
		connection->connected = 1;
		return;
	}
	if (connection->connected >= 0)
	{
		const char *reason = curl_easy_strerror(status);
		fprintf(stderr, "Telegram: comunicazione interrotta: %s\n", reason);
		if (!connection->outage_pending)
		{
			snprintf(connection->failure_reason, sizeof(connection->failure_reason),
				 "%s", reason);
			connection->outage_pending = 1;
		}
	}
	connection->connected = -1;
}

/**
 * Controlla se è ancora attivo un limite Telegram e calcola l'attesa residua.
 * @param connection Stato che contiene la scadenza del limite.
 * @param retry_seconds Destinazione dell'attesa residua, arrotondata per eccesso.
 * @return 1 se la richiesta va rinviata, 0 se può procedere, -1 se l'orologio fallisce.
 */
static int defer_rate_limited_request(telegram_connection_t *connection,
				      unsigned int *retry_seconds)
{
	if (connection->retry_after_until <= 0)
	{
		return 0;
	}
	double now;
	int clock_status = monotonic_seconds(&now);
	if (clock_status != 0)
	{
		perror("Orologio monotono");
		return -1;
	}
	double remaining = connection->retry_after_until - now;
	if (remaining <= 0)
	{
		return 0;
	}
	if (remaining >= UINT32_MAX)
	{
		*retry_seconds = UINT32_MAX;
	}
	else
	{
		*retry_seconds = (unsigned int)remaining;
		if ((double)*retry_seconds < remaining)
		{
			(*retry_seconds)++;
		}
	}
	return 1;
}

/**
 * Memorizza la scadenza del limite Telegram, senza abbreviare un limite già attivo.
 * @param connection Stato della comunicazione da aggiornare.
 * @param retry_seconds Durata dell'attesa richiesta, in secondi.
 * @return 0 se la scadenza è stata calcolata, -1 se l'orologio fallisce.
 */
static int remember_rate_limit(telegram_connection_t *connection, unsigned int retry_seconds)
{
	double now;
	int clock_status = monotonic_seconds(&now);
	if (clock_status != 0)
	{
		perror("Orologio monotono");
		return -1;
	}
	double deadline = now + retry_seconds;
	if (deadline > connection->retry_after_until)
	{
		connection->retry_after_until = deadline;
	}
	return 0;
}

/**
 * Esegue una richiesta di invio o modifica e interpreta la risposta Telegram.
 * @param curl Handle libcurl già configurato.
 * @param response Buffer che riceve il corpo della risposta.
 * @param message_id Identificativo del messaggio, aggiornato se viene creato.
 * @param retry_seconds Attesa aggiornata in caso di limite Telegram.
 * @param connection Stato della comunicazione e dei limiti.
 * @return Esito della richiesta Telegram.
 */
static telegram_result_t perform_telegram_request(CURL *curl, response_t *response,
						  int64_t *message_id, unsigned int *retry_seconds,
						  telegram_connection_t *connection)
{
	CURLcode status = curl_easy_perform(curl);
	record_telegram_transport(connection, status);
	if (status != CURLE_OK)
	{
		fprintf(stderr, "Telegram: errore rete: %s\n", curl_easy_strerror(status));
		return TELEGRAM_ERROR;
	}

	long http_status = 0;
	status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
	if (status != CURLE_OK)
	{
		fprintf(stderr, "Telegram: impossibile leggere lo stato HTTP.\n");
		return TELEGRAM_ERROR;
	}

	telegram_result_t result =
	    parse_telegram_response(response->data, http_status, message_id, retry_seconds);
	int rate_limit_status = 0;
	if (http_status == 429)
	{
		rate_limit_status = remember_rate_limit(connection, *retry_seconds);
	}
	if (rate_limit_status != 0)
	{
		return TELEGRAM_ERROR;
	}
	return result;
}

/**
 * Invia un nuovo messaggio o ne modifica uno esistente nella chat configurata.
 * @param api_base Indirizzo base dell'API Telegram.
 * @param token Token del bot.
 * @param chat_id Identificativo testuale della chat destinataria.
 * @param text Testo da inviare.
 * @param message_id 0 per creare il messaggio, altrimenti ID da modificare;
 *                   viene aggiornato dopo una creazione riuscita.
 * @param retry_seconds Attesa aggiornata quando la richiesta è soggetta a un limite.
 * @param connection Stato della comunicazione e dei limiti.
 * @return Esito della richiesta Telegram.
 */
static telegram_result_t send_dashboard(const char *api_base, const char *token,
					const char *chat_id, const char *text, int64_t *message_id,
					unsigned int *retry_seconds,
					telegram_connection_t *connection)
{
	int deferred = defer_rate_limited_request(connection, retry_seconds);
	if (deferred != 0)
	{
		return TELEGRAM_ERROR;
	}
	char url[512], id[32];
	const char *method = *message_id == 0 ? "sendMessage" : "editMessageText";
	int length = snprintf(url, sizeof(url), "%s/bot%s/%s", api_base, token, method);
	if (length < 0 || (size_t)length >= sizeof(url))
	{
		fprintf(stderr, "Telegram: token troppo lungo.\n");
		return TELEGRAM_ERROR;
	}
	snprintf(id, sizeof(id), "%" PRId64, *message_id);
	CURL *curl = curl_easy_init();
	if (curl == NULL)
	{
		fprintf(stderr, "Telegram: inizializzazione libcurl fallita.\n");
		return TELEGRAM_ERROR;
	}
	curl_mime *form = curl_mime_init(curl);
	if (form == NULL)
	{
		fprintf(stderr, "Telegram: preparazione richiesta fallita.\n");
		curl_easy_cleanup(curl);
		return TELEGRAM_ERROR;
	}
	response_t response = {0};
	telegram_result_t outcome = TELEGRAM_ERROR;
	const char *edit_message_id = *message_id != 0 ? id : NULL;
	int form_status = prepare_telegram_form(form, chat_id, text, edit_message_id);
	if (form_status != 0)
	{
		fprintf(stderr, "Telegram: preparazione richiesta fallita.\n");
	}
	else
	{
		CURLcode status = configure_curl(curl, url, form, &response);
		if (status != CURLE_OK)
		{
			fprintf(stderr, "Telegram: configurazione richiesta fallita.\n");
		}
		else
		{
			outcome = perform_telegram_request(curl, &response, message_id,
							   retry_seconds, connection);
		}
	}
	curl_mime_free(form);
	curl_easy_cleanup(curl);
	return outcome;
}

/**
 * Invia lo storico in uno o più messaggi, riprendendo dalla parte non ancora inviata.
 * @param api_base Indirizzo base dell'API Telegram.
 * @param token Token del bot.
 * @param chat_id Identificativo testuale della chat destinataria.
 * @param history Testo e posizione di avanzamento dello storico.
 * @param retry_seconds Attesa aggiornata in caso di limite Telegram.
 * @param connection Stato della comunicazione e dei limiti.
 * @return 0 se l'invio è completo, -1 se va interrotto o ritentato,
 *         -2 se un evento è troppo lungo per essere inviato.
 */
static int send_alarm_history(const char *api_base, const char *token, const char *chat_id,
			      history_delivery_t *history, unsigned int *retry_seconds,
			      telegram_connection_t *connection)
{
	const char *cursor = history->text + history->position;
	size_t remaining = strlen(cursor);
	while (remaining > 0)
	{
		int control_pending = daemon_control_pending();
		if (control_pending)
		{
			return -1;
		}
		size_t length = remaining;
		const char *next = cursor + remaining;
		if (length >= DASHBOARD_SIZE)
		{
			const char *boundary = NULL;
			for (const char *match = strstr(cursor, "\n\n");
			     match != NULL && (size_t)(match - cursor) < DASHBOARD_SIZE;
			     match = strstr(match + 2, "\n\n"))
			{
				boundary = match;
			}
			if (boundary == NULL || boundary == cursor)
			{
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
		telegram_result_t send_result = send_dashboard(api_base, token, chat_id, message,
							      &message_id, retry_seconds,
							      connection);
		if (send_result != TELEGRAM_ACCEPTED)
		{
			return -1;
		}
		cursor = next;
		// In caso di limite Telegram, il prossimo tentativo riparte da qui.
		history->position = (size_t)(cursor - history->text);
		remaining = strlen(cursor);
	}
	return 0;
}

/**
 * Verifica che il testo inizi con il comando, eventualmente seguito da destinatario o argomenti.
 * @param text Testo ricevuto dalla chat.
 * @param command Comando da confrontare, incluso il carattere iniziale '/'.
 * @return 1 se il comando corrisponde, 0 altrimenti.
 */
static int is_command(const char *text, const char *command)
{
	size_t command_length = strlen(command);
	int command_matches = strncmp(text, command, command_length) == 0;
	if (!command_matches)
	{
		return 0;
	}
	char next = text[command_length];
	return next == '\0' || next == '@' || next == ' ' || next == '\t';
}

/* File del cgroup letti da /limitazione; sostituibili nei test. */
static const char *cpu_limit_max_path = CGROUP_ROOT_DEFAULT "/" CGROUP_LIMITED_SLICE "/cpu.max";
static const char *cpu_limit_stat_path = CGROUP_ROOT_DEFAULT "/" CGROUP_LIMITED_SLICE "/cpu.stat";

/**
 * Legge il contenuto di un piccolo file di sistema.
 * @return 0 se il file e stato letto, -1 altrimenti.
 */
static int read_system_text(const char *path, char *buffer, size_t size)
{
	FILE *file = fopen(path, "r");
	if (file == NULL)
		return -1;
	size_t length = fread(buffer, 1, size - 1, file);
	int failed = ferror(file) != 0;
	fclose(file);
	buffer[length] = '\0';
	return failed ? -1 : 0;
}

/**
 * Converte una riga di cpu.max in percentuale della capacita totale della macchina.
 * @param text Riga "max <periodo>" oppure "<quota> <periodo>".
 * @param ncpu Numero di CPU online.
 * @param percent Destinazione della percentuale, arrotondata all'intero.
 * @return 0 se la riga e valida, -1 altrimenti.
 */
static int parse_cpu_max(const char *text, long ncpu, int *percent)
{
	char first[32];
	long period = 0;
	if (sscanf(text, "%31s %ld", first, &period) != 2 || period <= 0 || ncpu <= 0)
		return -1;
	if (strcmp(first, "max") == 0)
	{
		*percent = CGROUP_LIMIT_PCT_NORMAL;
		return 0;
	}
	char *end = NULL;
	long quota = strtol(first, &end, 10);
	if (quota <= 0 || end == first || *end != '\0')
		return -1;
	long long capacity = (long long)period * ncpu;
	*percent = (int)(((long long)quota * 100 + capacity / 2) / capacity);
	return 0;
}

/**
 * Legge i rallentamenti dal contenuto di user.slice/cpu.stat.
 * @param throttled Destinazione del numero di volte che i processi sono stati sospesi.
 * @param usec Destinazione del tempo totale di sospensione in microsecondi.
 */
static void parse_cpu_stat(const char *text, unsigned long long *throttled, unsigned long long *usec)
{
	const char *count = strstr(text, "nr_throttled ");
	const char *time = strstr(text, "throttled_usec ");
	*throttled = count != NULL ? strtoull(count + strlen("nr_throttled "), NULL, 10) : 0;
	*usec = time != NULL ? strtoull(time + strlen("throttled_usec "), NULL, 10) : 0;
}

/** Nome del livello di limitazione corrispondente a una percentuale. */
static const char *cpu_limit_level_name(int percent)
{
	if (percent >= CGROUP_LIMIT_PCT_NORMAL)
		return "nessun limite";
	if (percent >= CGROUP_LIMIT_PCT_LIGHT)
		return "limitazione leggera";
	if (percent >= CGROUP_LIMIT_PCT_MEDIUM)
		return "limitazione media";
	return "limitazione alta";
}

/** Indice, nel catalogo dei sensori, di quello che determina lo stato CPU; -1 se manca. */
static int cpu_state_sensor_index(void)
{
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
	{
		if (strcmp(sensor_oids[i], cpu_limit_sensor_oid) == 0)
			return (int)i;
	}
	return -1;
}

/**
 * Compone la risposta a /limitazione: livello di limitazione applicato ai
 * processi utente, rallentamenti effettivi e temperatura di riferimento.
 * @return 0 se il messaggio e pronto, -1 se lo spazio non e sufficiente.
 */
static int format_cpu_limit(char *buffer, size_t size, const dashboard_sample_t *sample,
			    int have_sample)
{
	char text[1024];
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	int percent = 0;
	int have_limit = read_system_text(cpu_limit_max_path, text, sizeof(text)) == 0 &&
	    parse_cpu_max(text, ncpu, &percent) == 0;
	size_t used = 0;
	char value[96];
	int failed = append_section(buffer, size, &used, "🚦 LIMITAZIONE CPU") != 0;
	if (!have_limit)
	{
		failed = failed || append_row(buffer, size, &used, "Livello", "n.d.", "") != 0;
	}
	else
	{
		snprintf(value, sizeof(value), "%d%% (%.2f CPU su %ld)", percent,
			 percent / 100.0 * ncpu, ncpu);
		failed = failed || append_row(buffer, size, &used, "Livello",
					      cpu_limit_level_name(percent), "") != 0 ||
		    append_row(buffer, size, &used, "Processi utente", value, "") != 0;
	}
	if (!failed && read_system_text(cpu_limit_stat_path, text, sizeof(text)) == 0)
	{
		unsigned long long throttled = 0;
		unsigned long long usec = 0;
		parse_cpu_stat(text, &throttled, &usec);
		snprintf(value, sizeof(value), "%llu volte, %.2f s", throttled, usec / 1000000.0);
		failed = append_row(buffer, size, &used, "Rallentamenti", value, "") != 0;
	}
	if (!failed && have_sample)
	{
		int sensor = cpu_state_sensor_index();
		if (sensor >= 0)
		{
			failed = append_value(buffer, size, &used, sensor_labels[sensor],
					      &sample->values[sensor + SYSTEM_METRIC_COUNT]) != 0;
		}
	}
	return failed ? -1 : 0;
}

typedef struct {
	const char *api_base;
	const char *token;
	const char *chat_id;
	const char *csv_path;
	unsigned int *retry_seconds;
	telegram_connection_t *connection;
	const dashboard_sample_t *latest;
	int have_sample;
	live_view_t *live_view;
	dashboard_delivery_t *dashboard;
	history_delivery_t *history;
	double now;
} command_context_t;

static int prepare_command_reply(command_context_t *context, const char *message_text,
				 int64_t update_id, char *reply, size_t reply_size,
				 dashboard_view_t *requested_view, int *is_history)
{
	int temperature_command = is_command(message_text, "/temperatura");
	int power_command = is_command(message_text, "/alimentazione");
	int security_command = is_command(message_text, "/sicurezza");
	int system_command = is_command(message_text, "/sistema");
	int history_command = is_command(message_text, "/allarmi");
	int dashboard_command = is_command(message_text, "/dashboard");
	int limit_command = is_command(message_text, "/limitazione");
	int help_command = is_command(message_text, "/aiuto") ||
			   is_command(message_text, "/start");
	if (temperature_command)
	{
		*requested_view = VIEW_TEMPERATURE;
	}
	else if (power_command)
	{
		*requested_view = VIEW_POWER;
	}
	else if (security_command)
	{
		*requested_view = VIEW_SECURITY;
	}
	else if (system_command)
	{
		*requested_view = VIEW_SYSTEM;
	}
	if (*requested_view != VIEW_NONE)
	{
		return format_live_view(reply, reply_size, *requested_view, context->latest,
					context->have_sample);
	}
	if (history_command)
	{
		*is_history = 1;
		history_delivery_t *history = context->history;
		if (history->active && history->update_id != update_id)
		{
			fprintf(stderr, "Telegram: storico precedente ancora in attesa.\n");
			return -2;
		}
		if (!history->active)
		{
			int status = format_alarm_history(context->csv_path, history->text,
							  sizeof(history->text));
			if (status != 0)
			{
				return status;
			}
			history->active = 1;
			history->update_id = update_id;
			history->position = 0;
		}
		return 0;
	}
	if (dashboard_command)
	{
		if (context->have_sample)
		{
			return format_dashboard(reply, reply_size, context->latest);
		}
		return copy_text(reply, reply_size, "Campione non ancora disponibile.");
	}
	if (limit_command)
	{
		return format_cpu_limit(reply, reply_size, context->latest, context->have_sample);
	}
	if (help_command)
	{
		return copy_text(reply, reply_size, command_help);
	}
	int written = snprintf(reply, reply_size, "❔ Comando non riconosciuto.\n\n%s",
			       command_help);
	if (written < 0 || (size_t)written >= reply_size)
	{
		return -1;
	}
	return 0;
}

static int respond_to_command(command_context_t *context, const char *message_text,
			      int64_t update_id)
{
	char reply[DASHBOARD_SIZE];
	dashboard_view_t requested_view = VIEW_NONE;
	int is_history = 0;
	int format_status = prepare_command_reply(context, message_text, update_id, reply,
						  sizeof(reply), &requested_view, &is_history);
	if (format_status != 0)
	{
		if (format_status != -2)
		{
			fprintf(stderr, "Telegram: impossibile preparare la risposta al comando.\n");
		}
		return -2;
	}
	int64_t response_message_id = 0;
	int send_status = 0;
	if (is_history)
	{
		send_status = send_alarm_history(context->api_base, context->token, context->chat_id,
						 context->history, context->retry_seconds,
						 context->connection);
	}
	else
	{
		telegram_result_t reply_result =
		    send_dashboard(context->api_base, context->token, context->chat_id, reply,
				   &response_message_id, context->retry_seconds,
				   context->connection);
		if (reply_result != TELEGRAM_ACCEPTED)
		{
			send_status = -1;
		}
	}
	if (send_status != 0)
	{
		return send_status;
	}
	if (is_history)
	{
		context->history->active = 0;
	}
	if (requested_view != VIEW_NONE)
	{
		context->live_view->view = requested_view;
		context->live_view->message_id = response_message_id;
		context->live_view->pending = 0;
		context->live_view->next_send = context->now + 2;
	}
	int dashboard_command = is_command(message_text, "/dashboard");
	if (dashboard_command)
	{
		context->dashboard->message_id = response_message_id;
		context->dashboard->pending = 0;
		context->dashboard->next_send =
		    context->now + TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS;
		context->live_view->view = VIEW_NONE;
		context->live_view->message_id = 0;
		context->live_view->pending = 0;
	}
	return 0;
}

// L'offset avanza solo dopo aver gestito correttamente ciascun aggiornamento.
/**
 * Elabora gli aggiornamenti ricevuti e risponde ai comandi della chat autorizzata.
 * @param body Corpo JSON restituito da getUpdates.
 * @param http_status Codice HTTP della risposta.
 * @param api_base Indirizzo base dell'API Telegram.
 * @param token Token del bot.
 * @param chat_id Identificativo testuale della chat destinataria.
 * @param authorized_chat_id Identificativo numerico della chat autorizzata.
 * @param csv_path Percorso del CSV usato per lo storico.
 * @param offset Prossimo update_id da ricevere, aggiornato dopo l'elaborazione.
 * @param retry_seconds Attesa aggiornata in caso di limite Telegram.
 * @param connection Stato della comunicazione e dei limiti.
 * @param latest Ultimo campione disponibile.
 * @param have_sample Indica se latest contiene un campione valido.
 * @param live_view Stato della vista di categoria, aggiornato dai comandi.
 * @param dashboard Stato della dashboard principale, aggiornato dai comandi.
 * @param history Stato dello storico eventualmente in corso di invio.
 * @param now Istante monotono usato per programmare la vista.
 * @return 0 se gli aggiornamenti sono stati gestiti o l'arresto è in attesa,
 *         -1 per errore ritentabile o risposta invalida, -2 per errore nella risposta a un comando.
 */
static int process_telegram_updates(const char *body, long http_status, const char *api_base,
				    const char *token, const char *chat_id,
				    int64_t authorized_chat_id, const char *csv_path,
				    int64_t *offset, unsigned int *retry_seconds,
				    telegram_connection_t *connection,
				    const dashboard_sample_t *latest, int have_sample,
				    live_view_t *live_view, dashboard_delivery_t *dashboard,
				    history_delivery_t *history, double now)
{
	struct json_object *root = json_tokener_parse(body);
	struct json_object *ok = NULL;
	struct json_object *updates = NULL;
	int root_is_object = root != NULL && json_object_is_type(root, json_type_object);
	if (!root_is_object)
	{
		fprintf(stderr, "Telegram: risposta getUpdates non valida.\n");
		if (root != NULL)
		{
			json_object_put(root);
		}
		return -1;
	}
	int valid_response = http_status == 200 && json_object_object_get_ex(root, "ok", &ok) &&
			     json_object_is_type(ok, json_type_boolean) &&
			     json_object_get_boolean(ok) &&
			     json_object_object_get_ex(root, "result", &updates) &&
			     json_object_is_type(updates, json_type_array);
	if (!valid_response)
	{
		read_retry_delay(root, retry_seconds);
		fprintf(stderr, "Telegram: getUpdates non riuscito (HTTP %ld).\n", http_status);
		json_object_put(root);
		return -1;
	}

	command_context_t command_context = {
	    .api_base = api_base,
	    .token = token,
	    .chat_id = chat_id,
	    .csv_path = csv_path,
	    .retry_seconds = retry_seconds,
	    .connection = connection,
	    .latest = latest,
	    .have_sample = have_sample,
	    .live_view = live_view,
	    .dashboard = dashboard,
	    .history = history,
	    .now = now
	};
	size_t update_count = json_object_array_length(updates);
	for (size_t i = 0; i < update_count; i++)
	{
		int control_pending = daemon_control_pending();
		if (control_pending)
		{
			json_object_put(root);
			return 0;
		}
		struct json_object *update = json_object_array_get_idx(updates, i);
		struct json_object *update_id_value = NULL;
		int update_is_object =
		    update != NULL && json_object_is_type(update, json_type_object);
		int has_id = update_is_object &&
			     json_object_object_get_ex(update, "update_id", &update_id_value) &&
			     json_object_is_type(update_id_value, json_type_int);
		if (!has_id)
		{
			fprintf(stderr, "Telegram: update privo di update_id valido.\n");
			json_object_put(root);
			return -1;
		}
		int64_t update_id = json_object_get_int64(update_id_value);
		if (update_id < 0)
		{
			fprintf(stderr, "Telegram: update_id negativo.\n");
			json_object_put(root);
			return -1;
		}
		if (update_id < *offset)
		{
			continue;
		}

		struct json_object *message = NULL;
		struct json_object *chat = NULL;
		struct json_object *chat_id_value = NULL;
		struct json_object *text_value = NULL;
		int has_message = json_object_object_get_ex(update, "message", &message) &&
				  message != NULL &&
				  json_object_is_type(message, json_type_object) &&
				  json_object_object_get_ex(message, "chat", &chat) &&
				  chat != NULL && json_object_is_type(chat, json_type_object) &&
				  json_object_object_get_ex(chat, "id", &chat_id_value) &&
				  json_object_is_type(chat_id_value, json_type_int) &&
				  json_object_object_get_ex(message, "text", &text_value) &&
				  json_object_is_type(text_value, json_type_string);
		const char *message_text = has_message ? json_object_get_string(text_value) : NULL;
		int authorized_command =
		    has_message && json_object_get_int64(chat_id_value) == authorized_chat_id &&
		    message_text != NULL && message_text[0] == '/';
		if (authorized_command)
		{
			int command_status =
			    respond_to_command(&command_context, message_text, update_id);
			if (command_status != 0)
			{
				json_object_put(root);
				return command_status;
			}
		}
		if (update_id == INT64_MAX)
		{
			fprintf(stderr, "Telegram: update_id fuori intervallo.\n");
			json_object_put(root);
			return -1;
		}
		*offset = update_id + 1;
	}
	json_object_put(root);
	return 0;
}

/**
 * Richiede gli aggiornamenti a Telegram e ne elabora i comandi.
 * @param api_base Indirizzo base dell'API Telegram.
 * @param token Token del bot.
 * @param chat_id Identificativo testuale della chat destinataria.
 * @param authorized_chat_id Identificativo numerico della chat autorizzata.
 * @param csv_path Percorso del CSV usato per lo storico.
 * @param offset Prossimo update_id da richiedere, aggiornato dopo l'elaborazione.
 * @param retry_seconds Attesa aggiornata in caso di limite Telegram.
 * @param connection Stato della comunicazione e dei limiti.
 * @param latest Ultimo campione disponibile.
 * @param have_sample Indica se latest contiene un campione valido.
 * @param live_view Stato della vista di categoria.
 * @param dashboard Stato della dashboard principale.
 * @param history Stato dello storico eventualmente in corso di invio.
 * @param now Istante monotono usato per programmare la vista.
 * @return 0 se la richiesta e l'elaborazione riescono, -1 per errore o rinvio,
 *         -2 per errore nella risposta a un comando.
 */
static int poll_telegram_updates(const char *api_base, const char *token, const char *chat_id,
				 int64_t authorized_chat_id, const char *csv_path, int64_t *offset,
				 unsigned int *retry_seconds, telegram_connection_t *connection,
				 const dashboard_sample_t *latest, int have_sample,
				 live_view_t *live_view, dashboard_delivery_t *dashboard,
				 history_delivery_t *history, double now)
{
	int deferred = defer_rate_limited_request(connection, retry_seconds);
	if (deferred != 0)
	{
		return -1;
	}
	char url[512];
	int length = snprintf(url, sizeof(url), "%s/bot%s/getUpdates?offset=%" PRId64 "&timeout=0",
			      api_base, token, *offset);
	if (length < 0 || (size_t)length >= sizeof(url))
	{
		fprintf(stderr, "Telegram: token troppo lungo.\n");
		return -1;
	}
	CURL *curl = curl_easy_init();
	if (curl == NULL)
	{
		fprintf(stderr, "Telegram: inizializzazione libcurl fallita.\n");
		return -1;
	}
	response_t response = {0};
	CURLcode curl_status = configure_curl(curl, url, NULL, &response);
	if (curl_status != CURLE_OK)
	{
		fprintf(stderr, "Telegram: configurazione getUpdates fallita: %s\n",
			curl_easy_strerror(curl_status));
		curl_easy_cleanup(curl);
		return -1;
	}
	curl_status = curl_easy_perform(curl);
	record_telegram_transport(connection, curl_status);
	if (curl_status != CURLE_OK)
	{
		fprintf(stderr, "Telegram: errore getUpdates: %s\n",
			curl_easy_strerror(curl_status));
		curl_easy_cleanup(curl);
		return -1;
	}
	long http_status = 0;
	curl_status = curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_status);
	curl_easy_cleanup(curl);
	if (curl_status != CURLE_OK)
	{
		fprintf(stderr, "Telegram: impossibile leggere lo stato di getUpdates.\n");
		return -1;
	}
	int result = process_telegram_updates(
	    response.data, http_status, api_base, token, chat_id, authorized_chat_id, csv_path,
	    offset, retry_seconds, connection, latest, have_sample, live_view, dashboard, history, now);
	int rate_limit_status = 0;
	if (http_status == 429)
	{
		rate_limit_status = remember_rate_limit(connection, *retry_seconds);
	}
	if (rate_limit_status != 0)
	{
		return -1;
	}
	return result;
}

// I log precedenti richiedono il CSV per recuperare i dettagli dell'evento.
/**
 * Associa un evento nel vecchio formato alla riga CSV corrispondente e lo formatta.
 * @param line Riga del log precedente, modificata durante l'analisi.
 * @param csv_path Percorso del CSV in cui cercare i dettagli.
 * @param text Buffer che riceve il messaggio.
 * @param size Capacità del buffer.
 * @return 0 se l'evento è stato formattato, -1 se non è valido o non viene trovato.
 */
static int format_legacy_alarm_event(char *line, const char *csv_path, char *text, size_t size)
{
	char *event = strstr(line, " | ");
	char *level = event != NULL ? strstr(event + 3, " | ") : NULL;
	char *index = level != NULL ? strstr(level + 3, " | ") : NULL;
	char *index_end = index != NULL ? strstr(index + 3, " | ") : NULL;
	if (event == NULL || level == NULL || index == NULL || index_end == NULL)
	{
		fprintf(stderr, "Formato evento allarme precedente non valido.\n");
		return -1;
	}
	*event = '\0';
	*level = '\0';
	index += 3;
	*index_end = '\0';
	event += 3;
	int valid_event = strcmp(event, "NUOVO") == 0 || strcmp(event, "RIENTRATO") == 0;
	if (!valid_event || index[0] != '#' || index[1] == '\0')
	{
		fprintf(stderr, "Evento allarme precedente non valido.\n");
		return -1;
	}
	for (const char *p = index + 1; *p != '\0'; p++)
	{
		if (*p < '0' || *p > '9')
		{
			fprintf(stderr, "Indice evento allarme non valido.\n");
			return -1;
		}
	}

	FILE *csv = fopen(csv_path, "r");
	if (csv == NULL)
	{
		perror("Apertura CSV per evento allarme");
		return -1;
	}
	char *row = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&row, &capacity, csv);
	int status = 0;
	int found = 0;
	int valid_header = length >= 0 &&
	    strcmp(row, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") == 0;
	if (!valid_header)
	{
		status = -1;
	}
	else
	{
		length = getline(&row, &capacity, csv);
		while (length >= 0)
		{
			if (length == 0 || row[length - 1] != '\n')
			{
				break;
			}
			char *fields[CSV_FIELDS];
			int row_status = parse_csv_line(row, fields);
			if (row_status != 0)
			{
				status = -1;
				break;
			}
			size_t index_length = strlen(index);
			int matching_event = strcmp(fields[CSV_SOURCE], "alarm") == 0 &&
			    strcmp(fields[CSV_TIMESTAMP], line) == 0 &&
			    strcmp(fields[CSV_METRIC], event) == 0 &&
			    strncmp(fields[CSV_VALUE], index, index_length) == 0 &&
			    strncmp(fields[CSV_VALUE] + index_length, " | ", 3) == 0;
			if (matching_event)
			{
				status = format_alarm_entry(text, size, fields);
				found = 1;
				break;
			}
			length = getline(&row, &capacity, csv);
		}
	}
	int read_error = ferror(csv);
	if (read_error)
	{
		status = -1;
	}
	int close_status = fclose(csv);
	if (close_status != 0)
	{
		status = -1;
	}
	free(row);
	if (status != 0 || !found)
	{
		fprintf(stderr, "Impossibile associare l'evento precedente al CSV.\n");
		return -1;
	}
	return 0;
}

/**
 * Formatta un evento nel formato corrente; se non è riconosciuto, copia il testo originale.
 * @param line Riga del log corrente, modificata durante l'analisi se riconosciuta.
 * @param text Buffer che riceve il messaggio.
 * @param size Capacità del buffer.
 * @return 0 se il testo è stato prodotto, -1 in caso di errore di formattazione.
 */
static int format_current_alarm_event(char *line, char *text, size_t size)
{
	char *start = line + strlen("Inizio ECC800: ");
	char *event = strstr(start, " | ");
	char *level = event != NULL ? strstr(event + 3, " | ") : NULL;
	char *index = level != NULL ? strstr(level + 3, " | ") : NULL;
	char *description = index != NULL ? strstr(index + 3, " | ") : NULL;
	int valid_event = event != NULL && level != NULL && index != NULL &&
	    description != NULL && index[3] == '#' &&
	    ((level - (event + 3) == 5 && strncmp(event + 3, "NUOVO", 5) == 0) ||
	     (level - (event + 3) == 9 && strncmp(event + 3, "RIENTRATO", 9) == 0));
	if (!valid_event)
	{
		fprintf(stderr, "Telegram: formato evento allarme non riconosciuto; testo "
				"originale conservato.\n");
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
	     match = strstr(match + 1, " | posizione "))
	{
		position = match;
	}
	const char *detection_marker =
	    strcmp(event, "RIENTRATO") == 0 ? " | Rientro rilevato: " : " | Rilevato: ";
	char *detected = position != NULL ? strstr(position, detection_marker) : NULL;
	char missing[] = "non disponibile";
	char *detection_time = missing;
	if (detected != NULL)
	{
		*detected = '\0';
		detection_time = detected + strlen(detection_marker);
	}
	char value[DASHBOARD_SIZE];
	int written = snprintf(value, sizeof(value), "%s | %s | %s | ora ECC800: %s", index, level,
			       description, start);
	if (written < 0 || (size_t)written >= sizeof(value))
	{
		return -1;
	}
	char *fields[CSV_FIELDS] = {0};
	fields[CSV_TIMESTAMP] = detection_time;
	fields[CSV_METRIC] = event;
	fields[CSV_VALUE] = value;
	return format_alarm_entry(text, size, fields);
}

/**
 * Formatta una riga "Monitoraggio ECC800: <ora> | CENTRALINA | <stato> | <dettaglio>".
 * @param line Riga del file eventi, non modificata.
 * @param text Buffer che riceve il messaggio.
 * @param size Capacità del buffer.
 * @return 0 se il testo è stato prodotto, -1 se la riga non ha il formato atteso.
 */
static int format_monitor_event(const char *line, char *text, size_t size)
{
	const char *body = line + strlen("Monitoraggio ECC800: ");
	const char *first = strstr(body, " | ");
	const char *second = first != NULL ? strstr(first + 3, " | ") : NULL;
	const char *third = second != NULL ? strstr(second + 3, " | ") : NULL;
	if (third == NULL)
	{
		return -1;
	}
	int written = snprintf(text, size, "🔌 ECC800 %.*s\n%s\n%s: %.*s",
			       (int)(third - (second + 3)), second + 3,
			       third + 3, "Ora",
			       (int)(first - body), body);
	if (written < 0 || (size_t)written >= size)
	{
		return -1;
	}
	return 0;
}

/**
 * Legge e formatta il prossimo evento disponibile nel log degli allarmi.
 * @param events Log aperto in lettura, oppure NULL se non disponibile.
 * @param csv_path Percorso del CSV usato per gli eventi nel formato precedente.
 * @param text Buffer che riceve il messaggio dell'evento.
 * @param size Capacità del buffer.
 * @return 1 se è stato letto un evento, 0 se non ce ne sono, -1 in caso di errore.
 */
static int read_alarm_event(FILE *events, const char *csv_path, char *text, size_t size)
{
	if (events == NULL)
	{
		return 0;
	}
	clearerr(events);
	char *line = NULL;
	size_t capacity = 0;
	ssize_t length = getline(&line, &capacity, events);
	if (length < 0)
	{
		int read_error = ferror(events);
		free(line);
		if (read_error)
		{
			perror("Lettura log eventi allarmi");
			return -1;
		}
		return 0;
	}
	while (length > 0 && (line[length - 1] == '\n' || line[length - 1] == '\r'))
	{
		line[--length] = '\0';
	}
	if (length == 0 || (size_t)length >= size)
	{
		free(line);
		fprintf(stderr, "Evento allarme vuoto o troppo lungo.\n");
		return -1;
	}
	int status;
	int is_current_format = strncmp(line, "Inizio ECC800: ", 15) == 0;
	int is_monitor_format = strncmp(line, "Monitoraggio ECC800: ", 21) == 0;
	if (is_current_format)
	{
		status = format_current_alarm_event(line, text, size);
	}
	else if (is_monitor_format)
	{
		status = format_monitor_event(line, text, size);
	}
	else
	{
		status = format_legacy_alarm_event(line, csv_path, text, size);
	}
	free(line);
	return status == 0 ? 1 : -1;
}

/**
 * Legge l'orologio monotono e lo converte in secondi con parte frazionaria.
 * @param seconds Destinazione dell'istante letto.
 * @return 0 se la lettura riesce, -1 in caso di errore.
 */
static int monotonic_seconds(double *seconds)
{
	struct timespec now;
	int clock_status = clock_gettime(CLOCK_MONOTONIC, &now);
	if (clock_status != 0)
	{
		return -1;
	}
	*seconds = (double)now.tv_sec + (double)now.tv_nsec / 1000000000.0;
	return 0;
}

/**
 * Legge senza attesa un'eventuale richiesta di arresto dal daemon.
 * @param control_fd Descrittore del canale di controllo.
 * @param reason Destinazione del codice di arresto ricevuto.
 * @return 1 se il motivo è valido, 0 se non è ancora disponibile, -1 in caso di errore.
 */
static int receive_daemon_stop(int control_fd, char *reason)
{
	ssize_t received = recv(control_fd, reason, 1, MSG_DONTWAIT);
	if (received == 1)
	{
		if (*reason == TELEGRAM_STOP_USER || *reason == TELEGRAM_STOP_COMPLETE ||
		    *reason == TELEGRAM_STOP_SIGNAL || *reason == TELEGRAM_STOP_ERROR)
		{
			return 1;
		}
		fprintf(stderr, "Motivo di arresto del daemon non valido.\n");
		return -1;
	}
	if (received == 0)
	{
		fprintf(stderr, "Canale del daemon chiuso senza notifica di arresto.\n");
		return -1;
	}
	if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
	{
		return 0;
	}
	perror("Lettura canale daemon");
	return -1;
}

/**
 * Traduce il codice di arresto del daemon in un testo da inviare alla chat.
 * @param reason Codice di arresto ricevuto.
 * @return Descrizione statica del motivo.
 */
static const char *describe_daemon_stop(char reason)
{
	switch (reason)
	{
	case TELEGRAM_STOP_USER:
		return "raccolta terminata correttamente da terminale (Ctrl+C)";
	case TELEGRAM_STOP_COMPLETE:
		return "raccolta completata";
	case TELEGRAM_STOP_SIGNAL:
		return "raccolta arrestata su richiesta (SIGTERM)";
	default:
		return "raccolta terminata con errore";
	}
}

/**
 * Tenta di inviare la notifica di arresto entro il tempo disponibile,
 * rispettando eventuali limiti Telegram.
 * @param api_base Indirizzo base dell'API Telegram.
 * @param token Token del bot.
 * @param chat_id Identificativo testuale della chat destinataria.
 * @param text Testo della notifica.
 * @param connection Stato della comunicazione e dei limiti.
 * @return 0 se la notifica è stata accettata, -1 se non può essere inviata.
 */
static int send_shutdown_notification(const char *api_base, const char *token, const char *chat_id,
				      const char *text, telegram_connection_t *connection)
{
	double now;
	int clock_status = monotonic_seconds(&now);
	if (clock_status != 0)
	{
		perror("Orologio notifica arresto");
		return -1;
	}
	double deadline = now + TELEGRAM_NOTIFICATION_WAIT_SECONDS;
	for (;;)
	{
		unsigned int retry_seconds = 5;
		int deferred = defer_rate_limited_request(connection, &retry_seconds);
		if (deferred < 0)
		{
			return -1;
		}
		if (deferred > 0)
		{
			clock_status = monotonic_seconds(&now);
			if (clock_status != 0)
			{
				perror("Orologio notifica arresto");
				return -1;
			}
			if (now + retry_seconds + TELEGRAM_REQUEST_TIMEOUT_SECONDS > deadline)
			{
				fprintf(stderr,
					"Telegram: limite attivo oltre il tempo di arresto.\n");
				return -1;
			}
			struct timespec pause = {.tv_sec = retry_seconds};
			int sleep_status = nanosleep(&pause, &pause);
			while (sleep_status != 0 && errno == EINTR)
			{
				sleep_status = nanosleep(&pause, &pause);
			}
			if (sleep_status != 0)
			{
				perror("Attesa limite Telegram");
				return -1;
			}
			continue;
		}
		clock_status = monotonic_seconds(&now);
		if (clock_status != 0)
		{
			perror("Orologio notifica arresto");
			return -1;
		}
		if (now + TELEGRAM_REQUEST_TIMEOUT_SECONDS > deadline)
		{
			fprintf(stderr, "Telegram: tempo per l'avviso di arresto esaurito.\n");
			return -1;
		}
		int64_t message_id = 0;
		telegram_result_t sent = send_dashboard(api_base, token, chat_id, text, &message_id,
							&retry_seconds, connection);
		if (sent == TELEGRAM_ACCEPTED)
		{
			return 0;
		}
		clock_status = monotonic_seconds(&now);
		if (clock_status != 0)
		{
			perror("Orologio notifica arresto");
			return -1;
		}
		if (connection->retry_after_until <= now)
		{
			return -1;
		}
	}
}

// Configurazione e stato della dashboard; gli istanti next_* usano l'orologio monotono.
typedef struct {
	FILE *csv;			 // File dei campioni aperto in lettura.
	FILE *events;			 // Log degli allarmi aperto in lettura, oppure NULL.
	const char *csv_path;		 // Percorso del CSV, usato anche per lo storico.
	const char *api_base;		 // Indirizzo base dell'API Telegram.
	const char *token;		 // Token del bot Telegram.
	const char *chat_id;		 // Identificativo testuale della chat destinataria.
	int64_t authorized_chat_id;	 // Identificativo numerico della chat autorizzata.
	int control_fd;			 // Canale di controllo del daemon, negativo se assente.
	csv_reader_t reader;		 // Stato della lettura progressiva del CSV.
	dashboard_sample_t latest;	 // Ultimo campione completo letto.
	int have_sample;		 // Indica se latest contiene un campione valido.
	live_view_t live_view;		 // Stato della vista dettagliata attiva.
	dashboard_delivery_t dashboard;	 // Stato della dashboard principale.
	history_delivery_t history;	 // Stato dell'invio dello storico allarmi.
	char pending_alarm[DASHBOARD_SIZE]; // Testo dell'allarme in attesa di invio.
	int alarm_pending;		 // Indica se pending_alarm contiene un allarme da inviare.
	double next_alarm_send;		 // Prossimo istante consentito per un allarme.
	int64_t update_offset;		 // Prossimo update_id Telegram da richiedere.
	double next_update_poll;		 // Prossimo istante per controllare i comandi.
	double next_status_send;	 // Prossimo istante per inviare lo stato di connessione.
	telegram_connection_t connection; // Stato della connessione e dei limiti Telegram.
	const char *stop_reason;	 // Motivo della disconnessione della dashboard.
	char daemon_stop;		 // Codice di arresto ricevuto dal daemon, 0 se assente.
	int result;			 // Risultato finale: 0 per successo, -1 per errore.
	int stop_requested;		 // Indica se il ciclo deve terminare.
} dashboard_context_t;

static int update_dashboard_clock(dashboard_context_t *context, double *now)
{
	int status = monotonic_seconds(now);
	if (status != 0)
	{
		perror("Orologio monotono");
		context->stop_reason = "errore dell'orologio monotono";
		return -1;
	}
	return 0;
}

// Legge gli input del dashboard, inclusi i comandi di controllo del daemon e i nuovi campioni CSV.
static int read_dashboard_inputs(dashboard_context_t *context)
{
	if (context->control_fd >= 0)
	{
		// Controlla se il daemon ha richiesto l'arresto.
		int control_status = receive_daemon_stop(context->control_fd, &context->daemon_stop);
		switch (control_status)
		{
		case DAEMON_CONTROL_ERROR:
			context->stop_reason = "comunicazione con il daemon interrotta";
			return -1;
		case DAEMON_CONTROL_NO_STOP:
			break;
		case DAEMON_CONTROL_STOP_RECEIVED:
			context->result = 0;
			context->stop_reason = describe_daemon_stop(context->daemon_stop);
			context->stop_requested = 1;
			return 0;
		default:
			context->stop_reason = "stato di controllo del daemon non valido";
			return -1;
		}
	}

	int updated = 0;
	int read_status = read_available_samples(context->csv, &context->reader, &context->latest, &updated);
	if (read_status != 0)
	{
		// Interrompe l'elaborazione se la lettura dei campioni CSV non riesce.
		context->stop_reason = "errore di lettura del CSV";
		return -1;
	}

	if (updated)
	{
		// Aggiorna il dashboard quando sono disponibili nuovi campioni.
		context->have_sample = 1;
		context->dashboard.pending = 1;

		if (context->live_view.view != VIEW_NONE)
		{
			context->live_view.pending = 1;
		}
	}

	if (!context->alarm_pending)
	{
		int event_status = read_alarm_event(context->events, context->csv_path,
						    context->pending_alarm,
						    sizeof(context->pending_alarm));
		if (event_status < 0)
		{
			// Interrompe l'elaborazione in caso di errore nella lettura degli eventi.
			context->stop_reason = "errore di lettura degli eventi di allarme";
			return -1;
		}

		context->alarm_pending = event_status == 1;
	}
	return 0;
}

static int send_connection_status(dashboard_context_t *context, double *now)
{
	
	telegram_connection_t *connection = &context->connection;
	/* Attende la prossima finestra di invio e, se la connessione è già stata
	 * annunciata, invia un aggiornamento solo dopo un'interruzione ripristinata. */
	if (*now < context->next_status_send) // Se non è ancora il momento di inviare lo stato della connessione
	{
		return 0;
	}

	int status_already_announced = connection->announced;
	// L'interruzione è stata risolta se era in corso e la connessione è ora attiva.
	int outage_has_recovered = connection->outage_pending && connection->connected > 0; 

	if (status_already_announced && !outage_has_recovered)
	{
		return 0;
	}

	char status_text[1024];
	if (!connection->announced && connection->outage_pending)
	{
		snprintf(status_text, sizeof(status_text),
			 "🟢 Connessione Telegram riuscita. Tentativo precedente "
			 "non riuscito: %s.\n\n%s",
			 connection->failure_reason, command_help);
	}
	else if (!connection->announced)
	{
		snprintf(status_text, sizeof(status_text),
			 "🟢 Connessione Telegram riuscita.\n\n%s", command_help);
	}
	else
	{
		snprintf(status_text, sizeof(status_text),
			 "⚠️ Comunicazione Telegram interrotta: %s. Comunicazione "
			 "ripristinata.",
			 connection->failure_reason);
	}
	int64_t message_id = 0;
	unsigned int retry_seconds = 5;
	telegram_result_t send_result =
	    send_dashboard(context->api_base, context->token, context->chat_id, status_text,
			   &message_id, &retry_seconds, connection);
	int clock_status = update_dashboard_clock(context, now);
	if (clock_status != 0)
	{
		return -1;
	}
	if (send_result == TELEGRAM_ACCEPTED)
	{
		if (!connection->announced)
		{
			fprintf(stderr, "Connessione Telegram riuscita.\n");
		}
		connection->announced = 1;
		connection->outage_pending = 0;
		context->next_status_send = *now + 1;
	}
	else
	{
		context->next_status_send = *now + retry_seconds;
	}
	return 0;
}

static int send_pending_dashboard(dashboard_context_t *context, double *now)
{
	if (!context->dashboard.pending || *now < context->dashboard.next_send)
	{
		return 0;
	}
	char text[DASHBOARD_SIZE];
	int format_status = format_dashboard(text, sizeof(text), &context->latest);
	if (format_status != 0)
	{
		fprintf(stderr, "Dashboard troppo grande.\n");
		context->stop_reason = "dashboard troppo grande";
		return -1;
	}
	unsigned int retry_seconds = 5;
	int was_new = context->dashboard.message_id == 0;
	telegram_result_t send_result =
	    send_dashboard(context->api_base, context->token, context->chat_id, text,
			   &context->dashboard.message_id, &retry_seconds, &context->connection);
	int clock_status = update_dashboard_clock(context, now);
	if (clock_status != 0)
	{
		return -1;
	}
	if (send_result == TELEGRAM_ACCEPTED)
	{
		if (was_new)
		{
			fprintf(stderr, "Dashboard Telegram creata.\n");
		}
		context->dashboard.pending = 0;
		context->dashboard.next_send = *now + TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS;
	}
	else if (send_result == TELEGRAM_MESSAGE_NOT_FOUND)
	{
		fprintf(stderr, "Telegram: messaggio non trovato; ne verra creato uno nuovo.\n");
		context->dashboard.message_id = 0;
		context->dashboard.next_send = *now + 1;
	}
	else
	{
		context->dashboard.next_send = *now + retry_seconds;
	}
	return 0;
}

static int send_pending_live_view(dashboard_context_t *context, double *now)
{
	live_view_t *view = &context->live_view;
	if (!view->pending || *now < view->next_send)
	{
		return 0;
	}
	char text[DASHBOARD_SIZE];
	int format_status = format_live_view(text, sizeof(text), view->view, &context->latest,
					     context->have_sample);
	if (format_status != 0)
	{
		fprintf(stderr, "Telegram: impossibile formattare la vista.\n");
		context->stop_reason = "errore della vista dashboard";
		return -1;
	}
	unsigned int retry_seconds = 5;
	telegram_result_t send_result =
	    send_dashboard(context->api_base, context->token, context->chat_id, text,
			   &view->message_id, &retry_seconds, &context->connection);
	int clock_status = update_dashboard_clock(context, now);
	if (clock_status != 0)
	{
		return -1;
	}
	if (send_result == TELEGRAM_ACCEPTED)
	{
		view->pending = 0;
		view->next_send = *now + 2;
	}
	else if (send_result == TELEGRAM_MESSAGE_NOT_FOUND)
	{
		view->message_id = 0;
		view->next_send = *now + 1;
	}
	else
	{
		view->next_send = *now + retry_seconds;
	}
	return 0;
}

static int send_pending_alarm(dashboard_context_t *context, double *now)
{
	if (!context->alarm_pending || *now < context->next_alarm_send)
	{
		return 0;
	}
	int64_t message_id = 0;
	unsigned int retry_seconds = 5;
	telegram_result_t send_result =
	    send_dashboard(context->api_base, context->token, context->chat_id,
			   context->pending_alarm, &message_id, &retry_seconds,
			   &context->connection);
	int clock_status = update_dashboard_clock(context, now);
	if (clock_status != 0)
	{
		return -1;
	}
	if (send_result == TELEGRAM_ACCEPTED)
	{
		context->alarm_pending = 0;
		context->next_alarm_send = *now + 1;
	}
	else
	{
		context->next_alarm_send = *now + retry_seconds;
	}
	return 0;
}

static int receive_dashboard_commands(dashboard_context_t *context, double *now)
{
	if (*now < context->next_update_poll)
	{
		return 0;
	}
	unsigned int retry_seconds = 5;
	int update_status = poll_telegram_updates(
	    context->api_base, context->token, context->chat_id, context->authorized_chat_id,
	    context->csv_path, &context->update_offset, &retry_seconds, &context->connection,
	    &context->latest, context->have_sample, &context->live_view, &context->dashboard,
	    &context->history, *now);
	if (update_status == -2)
	{
		context->stop_reason = "errore nella risposta a un comando";
		return -1;
	}
	int clock_status = update_dashboard_clock(context, now);
	if (clock_status != 0)
	{
		return -1;
	}
	context->next_update_poll = *now + (update_status == 0 ? 1 : retry_seconds);
	return 0;
}

typedef int (*dashboard_operation_t)(dashboard_context_t *context, double *now);

static int run_dashboard_iteration(dashboard_context_t *context)
{
	int status = read_dashboard_inputs(context);
	if (status != 0 || context->stop_requested)
	{
		return status;
	}
	double now;
	status = update_dashboard_clock(context, &now);
	if (status != 0)
	{
		return status;
	}
	const dashboard_operation_t operations[] = {
	    send_connection_status,
	    send_pending_dashboard,
	    send_pending_live_view,
	    send_pending_alarm,
	    receive_dashboard_commands
	};
	// Esegue tutte le operazioni della dashboard in sequenza, fermandosi 
	// se una di esse fallisce o se è richiesta la terminazione.
	// Vengono alternate le operazioni da eseguire e il controllo del daemon.
	size_t operation_count = sizeof(operations) / sizeof(operations[0]);
	for (size_t i = 0; i < operation_count; i++)
	{
		status = operations[i](context, &now);
		if (status != 0)
		{
			return status;
		}
		int control_pending = daemon_control_pending();
		if (control_pending)
		{
			return 0;
		}
	}
	struct timespec pause = {.tv_sec = 1};
	nanosleep(&pause, NULL);
	return 0;
}

static void finish_dashboard(dashboard_context_t *context)
{
	shutdown_control_fd = -1;
	fprintf(stderr, "Dashboard Telegram disconnessa: %s.\n", context->stop_reason);
	if (!context->connection.announced && context->daemon_stop == 0)
	{
		return;
	}

	char text[384];
	if (context->connection.outage_pending)
	{
		snprintf(text, sizeof(text),
			 "🔌 Dashboard Telegram disconnessa: %s. Interruzione precedente: %s.",
			 context->stop_reason, context->connection.failure_reason);
	}
	else
	{
		snprintf(text, sizeof(text), "🔌 Dashboard Telegram disconnessa: %s.",
			 context->stop_reason);
	}
	int status_result;
	if (context->daemon_stop != 0)
	{
		status_result = send_shutdown_notification(context->api_base, context->token,
							   context->chat_id, text,
							   &context->connection);
	}
	else
	{
		int64_t status_message_id = 0;
		unsigned int retry_seconds = 5;
		telegram_result_t send_result =
		    send_dashboard(context->api_base, context->token, context->chat_id, text,
				   &status_message_id, &retry_seconds, &context->connection);
		status_result = -1;
		if (send_result == TELEGRAM_ACCEPTED)
		{
			status_result = 0;
		}
	}
	if (status_result != 0)
	{
		fprintf(stderr, "Telegram: impossibile inviare l'avviso di disconnessione.\n");
		if (context->daemon_stop != 0)
		{
			context->result = -1;
		}
	}
}

/**
 * Gestisce il ciclo della dashboard: legge campioni ed eventi, invia messaggi
 * e riceve comandi fino all'arresto o a un errore.
 * @param csv CSV dei campioni aperto in lettura.
 * @param events Log degli eventi di allarme aperto in lettura, oppure NULL.
 * @param csv_path Percorso del CSV, usato anche per lo storico.
 * @param api_base Indirizzo base dell'API Telegram.
 * @param token Token del bot.
 * @param chat_id Identificativo testuale della chat destinataria.
 * @param authorized_chat_id Identificativo numerico della chat autorizzata ai comandi.
 * @param control_fd Canale di controllo del daemon, oppure un valore negativo in modalità autonoma.
 * @return 0 se la dashboard termina correttamente, -1 in caso di errore.
 */
static int run_dashboard(FILE *csv, FILE *events, const char *csv_path, const char *api_base,
			 const char *token, const char *chat_id, int64_t authorized_chat_id,
			 int control_fd)
{

	// controlla la validità delle etichette dei sensori
	int labels_status = validate_sensor_labels();
	if (labels_status != 0)
	{
		return -1;
	}

	/*LETTURA E CONTROLLO HEADER CSV*/

	char *header = NULL; // Buffer per l'intestazione del CSV.
	size_t capacity = 0; // Capacità iniziale del buffer per l'intestazione del CSV.
	ssize_t length = getline(&header, &capacity, csv); // Legge la prima riga del CSV per ottenere l'intestazione.
	int valid_header =
	    length >= 0 &&
	    strcmp(header,
		   "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") == 0;
	free(header);
	if (!valid_header)
	{
		fprintf(stderr, "Intestazione CSV non valida o non ancora disponibile.\n");
		//Ritorno per impedire interpreti colonne sbagliate
		return -1;
	}

	// Salva il descrittore di controllo del daemon in una variabile globale.
	shutdown_control_fd = control_fd;

	// Inizializza il contesto della dashboard con i parametri e lo stato iniziale.
	dashboard_context_t context =
	{
		.csv = csv, 
		.events = events, 
		.csv_path = csv_path,
		.api_base = api_base, // URL base dell'API Telegram
		.token = token, // Token di autenticazione del bot
		.chat_id = chat_id, // Chat Telegram destinatari
		.authorized_chat_id = authorized_chat_id, // Chat autorizzata a inviare comandi
		.control_fd = control_fd, // Descrittore per comunicare con il daemon
		// reader e latest sono inizializzati implicitamente a zero.
		.have_sample = 0, // Indica se è già disponibile un campione.
		.live_view = {0}, // Stato della visualizzazione in tempo reale.
		.dashboard = {0}, // Stato della dashboard principale.
		.history = {0}, // Stato e dati della visualizzazione storica.
		.pending_alarm = {0}, // Allarme in attesa di invio.
		.alarm_pending = 0, // Indica se un allarme è in attesa.
		.next_alarm_send = 0, // Istante del prossimo invio di un allarme.
		.update_offset = 0, // Offset di lettura degli aggiornamenti Telegram.
		.next_update_poll = 0, // Istante della prossima lettura degli aggiornamenti.
		.next_status_send = -1, // Stato successivo non ancora inviato.
		.connection = {0}, // Stato della connessione all'API.
		.stop_reason = "errore della dashboard", // Motivo predefinito dell'arresto.
		.daemon_stop = 0, // Indica se è stato richiesto l'arresto del daemon.
		.result = -1, // Esito predefinito dell'esecuzione.
		.stop_requested = 0 // Indica se è stato richiesto l'arresto della dashboard.
	};

	// stopping serve a rilevare segnali di interruzione esterni (SIGINT, SIGTERM)
	// stop_requested serve a rilevare richieste di arresto interne alla dashboard
	while (!stopping && !context.stop_requested)
	{
		int iteration_status = run_dashboard_iteration(&context);
		if (iteration_status != 0)
		{
			context.stop_requested = 1;
		}
	}
	// se non è stata richiesta l'interruzione interna, significa che l'arresto è dovuto
	// a un segnale esterno o a una richiesta del daemon
	if (!context.stop_requested)
	{
		context.result = 0;
		switch (stopping)
		{
		case SIGINT:
			context.stop_reason = "interruzione dell'utente (SIGINT)";
			break;
		case SIGTERM:
			context.stop_reason = "richiesta di arresto (SIGTERM)";
			break;
		default:
			context.stop_reason = "arresto richiesto";
			break;
		}
	}

	finish_dashboard(&context);
	return context.result;
}


/**
 * Costruisce il percorso del log eventi associato al CSV.
 * @param csv_path Percorso del CSV di partenza.
 * @param path Buffer che riceve il percorso del log.
 * @param size Capacità del buffer.
 * @return 0 se il percorso è stato costruito, -1 in caso di errore o troncamento.
 */
static int make_alarm_events_path(const char *csv_path, char *path, size_t size)
{
	size_t length = strlen(csv_path);
	int written;// Numero di caratteri scritti nel buffer path.
	//ricorda che csv_path è un puntatore alla prima lettera del percorso del CSV.
	int has_csv_extension = (length >= 4) && strcmp(csv_path + length - 4, ".csv") == 0;
	if (has_csv_extension)
	{
		written = snprintf(path, size, "%.*s.alarms.log", (int)(length - 4), csv_path);
	}
	else
	{
		written = snprintf(path, size, "%s.alarms.log", csv_path);
	}
	if (written < 0 || (size_t)written >= size)
	{
		return -1;
	}
	return 0;
}

/**
 * Avvia la dashboard Telegram associata a un CSV di raccolta.
 *
 * Verifica le variabili TELEGRAM_BOT_TOKEN e TELEGRAM_BOT_ID, apre il CSV
 * e il relativo log degli allarmi, configura i segnali e inizializza libcurl.
 * Al termine della dashboard chiude le risorse aperte.
 *
 * @param argc Numero di argomenti, incluso il nome del programma.
 * @param argv Argomenti: percorso del CSV e, quando avviata dal daemon,
 *             --daemon-control-fd seguito dal descrittore del canale di controllo.
 * @return EXIT_SUCCESS se la dashboard termina correttamente, EXIT_FAILURE
 *         in caso di errore di configurazione, esecuzione o chiusura.
 */
int main(int argc, char **argv)
{
	// controllo argomenti: percorso CSV e coppie opzione/valore
	int valid_arguments = argc >= 2 && (argc - 2) % 2 == 0;
	int control_fd = -1;
	const char *cpu_sensor = CPU_LIMIT_TEMPERATURE_SENSOR_OID;
	for (int i = 2; valid_arguments && i < argc; i += 2)
	{
		if (strcmp(argv[i], TELEGRAM_CONTROL_OPTION) == 0)
		{
			char *end;
			errno = 0;
			long value = strtol(argv[i + 1], &end, 10);
			if (errno != 0 || end == argv[i + 1] || *end != '\0' ||
			    value < 0 || value > INT_MAX)
			{
				fprintf(stderr, "Descrittore di controllo daemon non valido.\n");
				return EXIT_FAILURE;
			}
			control_fd = (int)value;
		}
		else if (strcmp(argv[i], TELEGRAM_CPU_SENSOR_OPTION) == 0)
		{
			cpu_sensor = argv[i + 1];
		}
		else
		{
			valid_arguments = 0;
		}
	}
	if (!valid_arguments)
	{
		fprintf(stderr, "Uso: %s percorso_del_csv [%s descrittore] [%s oid]\n",
			argv[0], TELEGRAM_CONTROL_OPTION, TELEGRAM_CPU_SENSOR_OPTION);
		return EXIT_FAILURE;
	}
	cpu_limit_sensor_oid = cpu_sensor;
	if (cpu_state_sensor_index() < 0)
	{
		fprintf(stderr, "Sensore per la limitazione CPU non valido: %s\n", cpu_sensor);
		return EXIT_FAILURE;
	}
	//Leggi variabili di ambiente
	const char *token = getenv("TELEGRAM_BOT_TOKEN");
	const char *chat_id = getenv("TELEGRAM_BOT_ID");

	// controlla validità delle variabili di ambiente
	int token_missing = token == NULL || token[0] == '\0';
	int chat_id_missing = chat_id == NULL || chat_id[0] == '\0';
	if (token_missing || chat_id_missing)
	{
		fprintf(stderr, "Imposta TELEGRAM_BOT_TOKEN e TELEGRAM_BOT_ID (chat ID) come "
				"variabili di ambiente.\n");
		return EXIT_FAILURE;
	}

	char *end;
	errno = 0;
	//Copia chat_id in un numero intero
	long long chat_number = strtoll(chat_id, &end, 10);
	// controlla validità del chat ID numerico
	int invalid_chat_id = errno != 0 || end == chat_id || *end != '\0' || chat_number == 0;
	if (invalid_chat_id)
	{
		fprintf(stderr,
			"TELEGRAM_BOT_ID deve contenere il chat ID numerico, non il token.\n");
		return EXIT_FAILURE;
	}
	//Apri il file CSV in lettura
	FILE *csv = fopen(argv[1], "r");
	if (csv == NULL)
	{
		perror("Apertura CSV");
		return EXIT_FAILURE;
	}
	char events_path[4096];
	// Costruisce il percorso del file di log degli allarmi associato al CSV e lo salva in events_path.
	int path_status = make_alarm_events_path(argv[1], events_path, sizeof(events_path));
	if (path_status != 0)
	{
		fprintf(stderr, "Percorso log eventi allarmi troppo lungo.\n");
		fclose(csv);
		return EXIT_FAILURE;
	}
	//Apri il file di log degli allarmi in lettura
	FILE *events = fopen(events_path, "r");
	if (events == NULL)
	{
		perror("Apertura log eventi allarmi");
		fclose(csv);
		return EXIT_FAILURE;
	}
	// Il gestore registra il segnale ricevuto per arrestare la dashboard.
	struct sigaction action = {0};
	action.sa_handler = handle_stop_signal;
	sigemptyset(&action.sa_mask); // Non aggiunge altri segnali da bloccare durante il gestore.

	int signal_status = 0; // Stato dell'installazione dei gestori dei segnali
	if (control_fd < 0)
	{
		// In modalità autonoma Ctrl+C viene gestito direttamente dalla dashboard.
		signal_status = sigaction(SIGINT, &action, NULL);
	}
	if (signal_status == 0)
	{
		// SIGTERM viene gestito sia in modalità autonoma sia con il daemon.
		signal_status = sigaction(SIGTERM, &action, NULL);
	}
	if (signal_status != 0)
	{
		perror("Installazione gestori segnali");
		fclose(events);
		fclose(csv);
		return EXIT_FAILURE;
	}
	CURLcode curl_status =
	    curl_global_init(CURL_GLOBAL_DEFAULT); // Inizializza libcurl per telegram
	if (curl_status != CURLE_OK)
	{
		fprintf(stderr, "Inizializzazione globale libcurl fallita.\n");
		fclose(events);
		fclose(csv);
		return EXIT_FAILURE;
	}
	int result = run_dashboard(csv, events, argv[1], "https://api.telegram.org", token, chat_id,
				   (int64_t)chat_number, control_fd);
	curl_global_cleanup();
	int control_close_status = 0;
	if (control_fd >= 0)
	{
		control_close_status = close(control_fd);
	}
	if (control_close_status != 0)
	{
		perror("Chiusura canale daemon");
		result = -1;
	}
	int events_close_status = fclose(events);
	if (events_close_status != 0)
	{
		perror("Chiusura log eventi allarmi");
		return EXIT_FAILURE;
	}
	int csv_close_status = fclose(csv);
	if (csv_close_status != 0)
	{
		perror("Chiusura CSV");
		return EXIT_FAILURE;
	}
	return result == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
