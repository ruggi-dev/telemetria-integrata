#define main telegram_dashboard_main
#include "../src/telegram_dashboard.c"
#undef main

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static const char *const sensor_units[] = {
#define SENSOR_UNIT(name, unit, divisor, type) unit,
	FUSION_SENSORS(SENSOR_UNIT)
#undef SENSOR_UNIT
};

static void write_sample(FILE *file, const char *timestamp, int unavailable)
{
	CHECK(fprintf(file, "\"%s\",\"alarm\",\"NUOVO\",\"#46136 | Critical | Test alarm | ora ECC800: 2026-01-01 01:02:03\",\"\",\"\"\n",
		      timestamp) > 0);
	CHECK(fprintf(file, "\"%s\",\"system\",\"cpu_usage\",\"30.500000\",\"%%\",\"\"\n",
		      timestamp) > 0);
	CHECK(fprintf(file, "\"%s\",\"system\",\"io_throughput\",\"0.125000\",\"MB/s\",\"\"\n",
		      timestamp) > 0);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		const char *unit = sensor_units[i];
		int is_state = strcmp(unit, "state") == 0;
		const char *value = unavailable && i == 1 ? "" : is_state ? "2" : "12.300000";
		const char *error = unavailable && i == 1 ? "Timeout SNMP" : "";
		CHECK(fprintf(file, "\"%s\",\"snmp\",\"%s\",\"%s\",\"%s\",\"%s\"\n",
			      timestamp, sensor_oids[i], value, unit, error) > 0);
	}
	CHECK(fprintf(file, "\"%s\",\"system\",\"alarms_critical\",\"1\",\"count\",\"\"\n",
		      timestamp) > 0);
	CHECK(fprintf(file, "\"%s\",\"system\",\"alarms_major\",\"2\",\"count\",\"\"\n",
		      timestamp) > 0);
	CHECK(fprintf(file, "\"%s\",\"system\",\"alarms_minor\",\"3\",\"count\",\"\"\n",
		      timestamp) > 0);
}

static void test_csv_escaping(void)
{
	char line[] = "\"time\",\"system\",\"cpu_usage\",\"12\",\"%\",\"a,\"\"b\"\"\"\n";
	char *fields[CSV_FIELDS];
	CHECK(parse_csv_line(line, fields) == 0);
	CHECK(strcmp(fields[CSV_ERROR], "a,\"b\"") == 0);
	char invalid[] = "\"time\",\"system\"\n";
	CHECK(parse_csv_line(invalid, fields) == -1);
}

static void test_latest_sample_and_partial_row(void)
{
	FILE *file = tmpfile();
	CHECK(file != NULL);
	write_sample(file, "first", 0);
	write_sample(file, "second", 1);
	CHECK(fputs("\"third\",\"system\",\"cpu_usage\",\"33", file) != EOF);
	CHECK(fflush(file) == 0);
	CHECK(fseek(file, 0, SEEK_SET) == 0);

	csv_reader_t reader = {0};
	dashboard_sample_t latest = {0};
	int updated = 0;
	CHECK(read_available_samples(file, &reader, &latest, &updated) == 0);
	CHECK(updated == 1);
	CHECK(strcmp(latest.timestamp, "second") == 0);
	CHECK(latest.values[3].available == 0);
	off_t partial_position = ftello(file);
	CHECK(partial_position >= 0);
	CHECK(fseek(file, 0, SEEK_END) == 0);
	CHECK(fputs(".000000\",\"%\",\"\"\n", file) != EOF);
	CHECK(fprintf(file, "\"third\",\"system\",\"io_throughput\",\"1\",\"MB/s\",\"\"\n") > 0);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
		CHECK(fprintf(file, "\"third\",\"snmp\",\"%s\",\"2\",\"C\",\"\"\n",
			      sensor_oids[i]) > 0);
	CHECK(fputs("\"third\",\"system\",\"alarms_critical\",\"0\",\"count\",\"\"\n"
		    "\"third\",\"system\",\"alarms_major\",\"0\",\"count\",\"\"\n"
		    "\"third\",\"system\",\"alarms_minor\",\"0\",\"count\",\"\"\n",
		    file) != EOF);
	CHECK(fflush(file) == 0);
	CHECK(fseeko(file, partial_position, SEEK_SET) == 0);
	CHECK(read_available_samples(file, &reader, &latest, &updated) == 0);
	CHECK(updated == 1);
	CHECK(strcmp(latest.timestamp, "third") == 0);
	CHECK(strcmp(latest.values[0].value, "33.000000") == 0);
	CHECK(read_available_samples(file, &reader, &latest, &updated) == 0);
	CHECK(updated == 0);
	CHECK(fclose(file) == 0);
}

static void test_incomplete_sample(void)
{
	csv_reader_t reader = {0};
	dashboard_sample_t sample;
	char alarm[] = "\"one\",\"alarm\",\"NUOVO\",\"#46136 | Major | Test alarm\",\"\",\"\"\n";
	char cpu[] = "\"one\",\"system\",\"cpu_usage\",\"1\",\"%\",\"\"\n";
	char next_cpu[] = "\"two\",\"system\",\"cpu_usage\",\"2\",\"%\",\"\"\n";
	CHECK(read_csv_row(&reader, alarm, &sample) == 0);
	CHECK(read_csv_row(&reader, cpu, &sample) == 0);
	CHECK(read_csv_row(&reader, next_cpu, &sample) == -1);
}

static void test_invalid_csv_row(void)
{
	FILE *file = tmpfile();
	CHECK(file != NULL);
	CHECK(fputs("riga non valida\n", file) != EOF);
	CHECK(fflush(file) == 0);
	CHECK(fseek(file, 0, SEEK_SET) == 0);

	csv_reader_t reader = {0};
	dashboard_sample_t sample;
	int updated = 1;
	CHECK(read_available_samples(file, &reader, &sample, &updated) == -1);
	CHECK(updated == 0);
	CHECK(fclose(file) == 0);
}

/* Vero se una riga inizia con label seguita da spazio e contiene value. */
static int has_row(const char *text, const char *label, const char *value)
{
	size_t label_length = strlen(label);
	const char *line = text;
	while (line != NULL && *line != '\0') {
		const char *end = strchr(line, '\n');
		size_t length = end != NULL ? (size_t)(end - line) : strlen(line);
		if (length > label_length && strncmp(line, label, label_length) == 0 &&
		    line[label_length] == ':') {
			char row[256];
			if (length < sizeof(row)) {
				memcpy(row, line, length);
				row[length] = '\0';
				if (strstr(row + label_length, value) != NULL)
					return 1;
			}
		}
		line = end != NULL ? end + 1 : NULL;
	}
	return 0;
}

static void test_dashboard_format(void)
{
	FILE *file = tmpfile();
	CHECK(file != NULL);
	write_sample(file, "2026-01-02 03:04:05.123", 1);
	CHECK(fflush(file) == 0);
	CHECK(fseek(file, 0, SEEK_SET) == 0);
	csv_reader_t reader = {0};
	dashboard_sample_t sample;
	int updated;
	CHECK(read_available_samples(file, &reader, &sample, &updated) == 0);
	CHECK(updated == 1);
	char text[DASHBOARD_SIZE];
	CHECK(format_dashboard(text, sizeof(text), &sample) == 0);
	CHECK(strstr(text, "Campione: 2026-01-02 03:04:05.123") != NULL);
	CHECK(strstr(text, "\nCPU: 30.50 %\n") != NULL);
	CHECK(has_row(text, "I/O dischi", "0.12 MB/s"));
	CHECK(has_row(text, "Mandata 4121", "12.30 °C"));
	CHECK(has_row(text, "Mandata 4122", "n.d."));
	CHECK(has_row(text, "Corr.fr. 4121", "12.30 °C"));
	CHECK(has_row(text, "UPS carico 4118", "12.30 %"));
	CHECK(has_row(text, "Fumo", "chiuso"));
	CHECK(has_row(text, "Relè DO1", "NO"));
	CHECK(has_row(text, "UPS modo 4118", "bypass"));
	CHECK(has_row(text, "Batt stato 4119", "attesa"));
	CHECK(has_row(text, "Batt V 4118", "12.30 V"));
	CHECK(has_row(text, "Modulo DC 111", "12.30 raw/10"));
	CHECK(strstr(text, "🚨 ALLARMI ATTIVI\n") != NULL);
	CHECK(has_row(text, "Critical", "1"));
	CHECK(has_row(text, "Major", "2"));
	CHECK(has_row(text, "Minor", "3"));
	/* Nessuna riga oltre 31 caratteri, tranne la riga del campione. */
	for (const char *line = text; line != NULL && *line != '\0';) {
		const char *end = strchr(line, '\n');
		size_t width = 0;
		for (const char *p = line; p < (end != NULL ? end : line + strlen(line)); p++)
			if (((unsigned char)*p & 0xC0) != 0x80)
				width++;
		CHECK(width <= 31 || strncmp(line, "Campione:", 9) == 0);
		line = end != NULL ? end + 1 : NULL;
	}
	char *temperatures = strstr(text, "🌡 TEMPERATURE\n");
	char *environment = strstr(text, "Ambiente 4124");
	char *power = strstr(text, "⚡ ALIMENTAZIONE\n");
	char *psu = strstr(text, "PSU 4121");
	char *ups = strstr(text, "UPS P.out 4118");
	CHECK(temperatures != NULL && environment != NULL && power != NULL);
	CHECK(psu != NULL && ups != NULL);
	CHECK(temperatures < environment && environment < power);
	CHECK(power < psu && psu < ups);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
		CHECK(strstr(text, sensor_labels[i]) != NULL);
	sample.values[FUSION_SENSOR_COUNT + SYSTEM_METRIC_COUNT + ALARM_CRITICAL].available = 0;
	CHECK(format_dashboard(text, sizeof(text), &sample) == 0);
	CHECK(has_row(text, "Critical", "n.d."));
	CHECK(format_live_view(text, sizeof(text), VIEW_TEMPERATURE, &sample, 1) == 0);
	CHECK(strstr(text, "Campione: 2026-01-02 03:04:05.123") != NULL);
	CHECK(has_row(text, "Mandata 4122", "n.d."));
	CHECK(strstr(text, "Ambiente 4124") != NULL);
	CHECK(strstr(text, "PSU 4121") == NULL);
	CHECK(format_live_view(text, sizeof(text), VIEW_POWER, &sample, 1) == 0);
	CHECK(strstr(text, "PSU 4121") != NULL);
	CHECK(strstr(text, "UPS P.out 4118") != NULL);
	CHECK(strstr(text, "Mandata") == NULL);
	CHECK(format_live_view(text, sizeof(text), VIEW_SECURITY, &sample, 1) == 0);
	CHECK(has_row(text, "Acqua", "chiuso"));
	CHECK(has_row(text, "UPS comm 4118", "anomala"));
	CHECK(strstr(text, "Mandata") == NULL);
	CHECK(format_live_view(text, sizeof(text), VIEW_SYSTEM, &sample, 1) == 0);
	CHECK(has_row(text, "CPU", "30.50 %"));
	CHECK(has_row(text, "I/O dischi", "0.12 MB/s"));
	CHECK(strstr(text, "Mandata") == NULL);
	CHECK(format_live_view(text, sizeof(text), VIEW_TEMPERATURE, &sample, 0) == 0);
	CHECK(strstr(text, "Campione non ancora disponibile") != NULL);
	char short_text[16];
	CHECK(format_dashboard(short_text, sizeof(short_text), &sample) == -1);
	CHECK(fclose(file) == 0);
}

static void test_api_response(void)
{
	int64_t message_id = 0;
	unsigned int retry = 5;
	CHECK(parse_telegram_response("{\"ok\":true,\"result\":{\"message_id\":42}}",
				      200, &message_id, &retry) == TELEGRAM_ACCEPTED);
	CHECK(message_id == 42);
	CHECK(parse_telegram_response("{\"ok\":true,\"result\":{\"message_id\":42}}",
				      200, &message_id, &retry) == TELEGRAM_ACCEPTED);
	CHECK(parse_telegram_response("{\"ok\":false,\"parameters\":{\"retry_after\":30}}",
				      429, &message_id, &retry) == TELEGRAM_ERROR);
	CHECK(retry == 30);
	CHECK(parse_telegram_response("{\"ok\":false,\"description\":\"Bad Request: message is not modified\"}",
				      400, &message_id, &retry) == TELEGRAM_ACCEPTED);
	CHECK(parse_telegram_response("{\"ok\":false,\"description\":\"Bad Request: message to edit not found\"}",
				      400, &message_id, &retry) == TELEGRAM_MESSAGE_NOT_FOUND);
	message_id = 0;
	CHECK(parse_telegram_response("{\"ok\":true,\"result\":{}}",
				      200, &message_id, &retry) == TELEGRAM_ERROR);
	CHECK(message_id == 0);
}

static void test_alarm_presentation(void)
{
	char timestamp[] = "2026-11-30 16:00:00";
	char event[] = "NUOVO";
	char value[] = "#7 | Critical | A | B <test> & \"quoted\" | posizione 2 | ora ECC800: 2026-11-25 17:51:15";
	char *fields[CSV_FIELDS] = {0};
	fields[CSV_TIMESTAMP] = timestamp;
	fields[CSV_METRIC] = event;
	fields[CSV_VALUE] = value;
	char text[DASHBOARD_SIZE];
	CHECK(format_alarm_entry(text, sizeof(text), fields) == 0);
	CHECK(strstr(text, "🔴 NUOVO · Critical · #7\nA | B <test> & \"quoted\"") != NULL);
	CHECK(strstr(text, "Inizio: 2026-11-25 17:51:15\nPosiz.: 2") != NULL);
	char short_text[16];
	CHECK(format_alarm_entry(short_text, sizeof(short_text), fields) == -1);
	char unknown[] = "#8 | Altro | evento";
	fields[CSV_VALUE] = unknown;
	CHECK(format_alarm_entry(text, sizeof(text), fields) == 0);
	CHECK(strstr(text, "⚪ NUOVO · Altro · #8") != NULL);
	CHECK(strstr(text, "Inizio: n.d.\nRilevato: 2026-11-30 16:00:00") != NULL);
}

static void serve_test_request(int listener, int editing, const char *expected_text);
static void serve_rate_limit(int listener, unsigned int delay, int control_fd);
static int open_test_listener(struct sockaddr_in *address);

static void test_legacy_alarm_notifications(void)
{
	char csv_path[] = "/tmp/alarm-legacy-test-XXXXXX";
	int csv_fd = mkstemp(csv_path);
	CHECK(csv_fd >= 0);
	FILE *csv = fdopen(csv_fd, "w");
	FILE *events = tmpfile();
	CHECK(csv != NULL && events != NULL);
	CHECK(fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n"
		    "\"2026-11-30 16:06:09.357\",\"alarm\",\"NUOVO\","
		    "\"#46136 | Minor | Abnormal bypass voltage(ID:0010-1) | posizione 0 | ora ECC800: 2026-11-25 17:51:15\",\"\",\"\"\n"
		    "\"2026-11-30 16:06:09.357\",\"alarm\",\"NUOVO\","
		    "\"#46160 | Major | Illegal open door | posizione 1 | ora ECC800: 2026-11-25 23:21:09\",\"\",\"\"\n"
		    "\"2026-11-30 16:06:09.357\",\"alarm\",\"NUOVO\","
		    "\"#46166 | Major | Door open time-out | posizione 1 | ora ECC800: 2026-11-26 15:43:14\",\"\",\"\"\n",
		    csv) != EOF);
	CHECK(fflush(csv) == 0);
	CHECK(fputs("2026-11-30 16:06:09.357 | NUOVO | Minor | #46136 | Abnormal bypass voltage(ID:0010-1) | posizione 0\n"
		    "2026-11-30 16:06:09.357 | NUOVO | Major | #46160 | Illegal open door | posizione 1\n"
		    "2026-11-30 16:06:09.357 | NUOVO | Major | #46166 | Door open time-out | posizione 1\n"
		    "Inizio ECC800: 2026-11-27 12:00:00 | NUOVO | Warning | #46167 | evento recente | posizione 1 | Rilevato: 2026-11-30 16:06:09.357\n"
		    "Inizio ECC800: 2026-11-25 23:21:09 | RIENTRATO | Major | #46160 | porta | posizione 1 | Rientro rilevato: 2026-11-30 17:00:00\n", events) != EOF);
	CHECK(fseek(events, 0, SEEK_SET) == 0);
	const char *expected[] = {
		"🟡 NUOVO · Minor · #46136\nAbnormal bypass voltage(ID:0010-1)\nInizio: 2026-11-25 17:51:15\nPosiz.: 0",
		"🟠 NUOVO · Major · #46160\nIllegal open door\nInizio: 2026-11-25 23:21:09\nPosiz.: 1",
		"🟠 NUOVO · Major · #46166\nDoor open time-out\nInizio: 2026-11-26 15:43:14\nPosiz.: 1",
		"🔵 NUOVO · Warning · #46167\nevento recente\nInizio: 2026-11-27 12:00:00\nPosiz.: 1",
		"🟢 RIENTRATO · Major · #46160\nporta\nInizio: 2026-11-25 23:21:09\nPosiz.: 1\nRientro: 2026-11-30 17:00:00"
	};
	char text[DASHBOARD_SIZE];
	for (size_t i = 0; i < 5; i++) {
		CHECK(read_alarm_event(events, csv_path, text, sizeof(text)) == 1);
		CHECK(strstr(text, expected[i]) != NULL);
		CHECK(strstr(text, "2026-11-30 16:06:09.357") == NULL);
	}
	CHECK(read_alarm_event(events, csv_path, text, sizeof(text)) == 0);
	CHECK(fclose(events) == 0);
	CHECK(fclose(csv) == 0);
	CHECK(unlink(csv_path) == 0);
}

static void test_monitor_event_notifications(void)
{
	FILE *events = tmpfile();
	CHECK(events != NULL);
	CHECK(fputs("Monitoraggio ECC800: 2026-12-14 10:00:00 | CENTRALINA | NON RAGGIUNGIBILE | campioni senza risposta: 5\n"
		    "Monitoraggio ECC800: 2026-12-14 10:00:09 | CENTRALINA | RAGGIUNGIBILE | dopo 5 campioni senza risposta\n"
		    "Monitoraggio ECC800: riga incompleta\n", events) != EOF);
	CHECK(fseek(events, 0, SEEK_SET) == 0);
	char text[DASHBOARD_SIZE];
	CHECK(read_alarm_event(events, "", text, sizeof(text)) == 1);
	CHECK(strcmp(text, "🔌 ECC800 NON RAGGIUNGIBILE\ncampioni senza risposta: 5\nOra: 2026-12-14 10:00:00") == 0);
	CHECK(read_alarm_event(events, "", text, sizeof(text)) == 1);
	CHECK(strcmp(text, "🔌 ECC800 RAGGIUNGIBILE\ndopo 5 campioni senza risposta\nOra: 2026-12-14 10:00:09") == 0);
	CHECK(read_alarm_event(events, "", text, sizeof(text)) == -1);
	CHECK(fclose(events) == 0);
}

static void test_alarm_history_command(void)
{
	char csv_path[] = "/tmp/alarm-history-test-XXXXXX";
	int csv_fd = mkstemp(csv_path);
	CHECK(csv_fd >= 0);
	FILE *csv = fdopen(csv_fd, "w");
	CHECK(csv != NULL);
	CHECK(fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n",
		    csv) != EOF);
	for (int i = 1; i <= 9; i++)
		CHECK(fprintf(csv,
			      "\"2026-01-02 03:04:%02d.000\",\"alarm\",\"NUOVO\","
			      "\"#%d | Major | evento-%02d\",\"\",\"\"\n",
			      i, 46000 + i, i) > 0);
	CHECK(fputs("\"2026-11-30 16:00:00\",\"alarm\",\"NUOVO\","
		    "\"#46136 | Minor | evento-10 | ora ECC800: 2026-11-25 17:51:15\",\"\",\"\"\n"
		    "\"2026-11-25 23:21:09\",\"alarm\",\"NUOVO\","
		    "\"#46160 | Major | evento-11 | posizione 1 | rilevato: 2026-11-30 16:00:00 | ora ECC800: 2026-11-25 23:21:09\",\"\",\"\"\n"
		    "\"2026-11-30 16:01:00\",\"alarm\",\"RIENTRATO\","
		    "\"#46166 | Major | evento-12 | ora ECC800: 2026-11-26 15:43:14\",\"\",\"\"\n",
		    csv) != EOF);
	CHECK(fflush(csv) == 0);

	char history[DASHBOARD_SIZE];
	CHECK(format_alarm_history(csv_path, history, sizeof(history)) == 0);
	CHECK(strstr(history, "evento-03") != NULL);
	CHECK(strstr(history, "evento-12") != NULL);
	CHECK(strstr(history, "evento-02") == NULL);
	CHECK(strstr(history, "🟠 NUOVO · Major · #46003\nevento-03\nInizio: n.d.") != NULL);
	CHECK(strstr(history, "🟡 NUOVO · Minor · #46136\nevento-10\nInizio: 2026-11-25 17:51:15") != NULL);
	CHECK(strstr(history, "🟠 NUOVO · Major · #46160\nevento-11\nInizio: 2026-11-25 23:21:09") != NULL);
	CHECK(strstr(history, "rilevato: 2026-11-30 16:00:00") == NULL);
	CHECK(strstr(history, "🟢 RIENTRATO · Major · #46166\nevento-12\nInizio: 2026-11-26 15:43:14") != NULL);
	CHECK(strstr(history, "Rientro: 2026-11-30 16:01:00") != NULL);
	CHECK(is_command("/allarmi", "/allarmi"));
	CHECK(is_command("/allarmi@monitor_bot", "/allarmi"));
	CHECK(!is_command("/allarmissimo", "/allarmi"));

	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(15);
		serve_test_request(listener, 0, "Inizio: 2026-11-26 15:43:14");
		close(listener);
		_exit(0);
	}
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	const char *updates =
		"{\"ok\":true,\"result\":["
		"{\"update_id\":5,\"message\":{\"chat\":{\"id\":999},\"text\":\"/allarmi\"}},"
		"{\"update_id\":6,\"message\":{\"chat\":{\"id\":123},\"text\":\"/allarmi\"}}]}";
	int64_t offset = 0;
	unsigned int retry_seconds = 5;
	telegram_connection_t connection = {0};
	dashboard_sample_t latest = {0};
	live_view_t live_view = {0};
	dashboard_delivery_t dashboard = {0};
	history_delivery_t delivery = {0};
	CHECK(process_telegram_updates(updates, 200, base, "TEST", "123", 123,
				       csv_path, &offset, &retry_seconds, &connection,
				       &latest, 0, &live_view, &dashboard, &delivery, 0) == 0);
	CHECK(offset == 7);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int child_status;
	CHECK(waitpid(child, &child_status, 0) == child);
	CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
	CHECK(fclose(csv) == 0);
	CHECK(unlink(csv_path) == 0);
}

static void test_live_commands(void)
{
	FILE *file = tmpfile();
	CHECK(file != NULL);
	write_sample(file, "latest", 1);
	CHECK(fseek(file, 0, SEEK_SET) == 0);
	csv_reader_t reader = {0};
	dashboard_sample_t sample = {0};
	int updated = 0;
	CHECK(read_available_samples(file, &reader, &sample, &updated) == 0 && updated);

	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(15);
		serve_test_request(listener, 0, "Campione: latest\n\n⚡ ALIMENTAZIONE");
		serve_test_request(listener, 0, "Campione: latest\n\n🖥 SISTEMA LOCALE");
		serve_test_request(listener, 0, "ALLARMI ATTIVI");
		serve_test_request(listener, 0, "Comandi disponibili:");
		serve_test_request(listener, 0, "Comando non riconosciuto.");
		serve_test_request(listener, 0, "Campione: latest\n\n🌡 TEMPERATURE");
		serve_test_request(listener, 0, "Campione non ancora disponibile");
		serve_test_request(listener, 0, "ALLARMI ATTIVI");
		serve_test_request(listener, 0, "Campione non ancora disponibile");
		serve_test_request(listener, 1, "ALLARMI ATTIVI");
		serve_rate_limit(listener, 1, -1);
		close(listener);
		_exit(0);
	}
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	const char *updates =
		"{\"ok\":true,\"result\":["
		"{\"update_id\":1,\"message\":{\"chat\":{\"id\":999},\"text\":\"/temperatura\"}},"
		"{\"update_id\":2,\"message\":{\"chat\":{\"id\":123},\"text\":\"/alimentazione\"}},"
		"{\"update_id\":3,\"message\":{\"chat\":{\"id\":123},\"text\":\"/sistema\"}},"
		"{\"update_id\":4,\"message\":{\"chat\":{\"id\":123},\"text\":\"/dashboard\"}},"
		"{\"update_id\":5,\"message\":{\"chat\":{\"id\":123},\"text\":\"/aiuto\"}},"
		"{\"update_id\":6,\"message\":{\"chat\":{\"id\":123},\"text\":\"/sconosciuto\"}},"
		"{\"update_id\":7,\"message\":{\"chat\":{\"id\":123},\"text\":\"/temperatura@monitor_bot\"}}]}";
	int64_t offset = 0;
	unsigned int retry_seconds = 5;
	telegram_connection_t connection = {0};
	live_view_t live_view = {0};
	dashboard_delivery_t dashboard = {.message_id = 99};
	history_delivery_t delivery = {0};
	CHECK(process_telegram_updates(updates, 200, base, "TEST", "123", 123,
				       "unused", &offset, &retry_seconds, &connection,
				       &sample, 1, &live_view, &dashboard, &delivery, 10) == 0);
	CHECK(offset == 8);
	CHECK(live_view.view == VIEW_TEMPERATURE && live_view.message_id == 42);
	CHECK(live_view.pending == 0 && live_view.next_send == 12);
	CHECK(dashboard.message_id == 42);
	const char *no_sample =
		"{\"ok\":true,\"result\":[{\"update_id\":8,\"message\":"
		"{\"chat\":{\"id\":123},\"text\":\"/sistema\"}}]}";
	CHECK(process_telegram_updates(no_sample, 200, base, "TEST", "123", 123,
				       "unused", &offset, &retry_seconds, &connection,
				       &sample, 0, &live_view, &dashboard, &delivery, 20) == 0);
	CHECK(offset == 9 && live_view.view == VIEW_SYSTEM && live_view.message_id == 42);
	const char *dashboard_request =
		"{\"ok\":true,\"result\":[{\"update_id\":9,\"message\":"
		"{\"chat\":{\"id\":123},\"text\":\"/dashboard\"}}]}";
	CHECK(process_telegram_updates(dashboard_request, 200, base, "TEST", "123", 123,
				       "unused", &offset, &retry_seconds, &connection,
				       &sample, 1, &live_view, &dashboard, &delivery, 30) == 0);
	CHECK(offset == 10 && live_view.view == VIEW_NONE && live_view.pending == 0);
	CHECK(dashboard.message_id == 42 && dashboard.pending == 0);
	CHECK(dashboard.next_send ==
	      30 + TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS);
	const char *dashboard_no_sample =
		"{\"ok\":true,\"result\":[{\"update_id\":10,\"message\":"
		"{\"chat\":{\"id\":123},\"text\":\"/dashboard\"}}]}";
	CHECK(process_telegram_updates(dashboard_no_sample, 200, base, "TEST", "123", 123,
				       "unused", &offset, &retry_seconds, &connection,
				       &sample, 0, &live_view, &dashboard, &delivery, 30 + 2 * TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS) == 0);
	CHECK(offset == 11 && dashboard.message_id == 42);
	dashboard_context_t context = {
		.api_base = base,
		.token = "TEST",
		.chat_id = "123",
		.latest = sample,
		.have_sample = 1,
		.dashboard = dashboard,
		.connection = connection
	};
	context.dashboard.pending = 1;
	double now = 30 + 3 * TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS;
	CHECK(send_pending_dashboard(&context, &now) == 0);
	CHECK(context.dashboard.message_id == 42 && context.dashboard.pending == 0);
	live_view.view = VIEW_SYSTEM;
	live_view.message_id = 43;
	dashboard.message_id = 99;
	dashboard.pending = 1;
	const char *failed_dashboard =
		"{\"ok\":true,\"result\":[{\"update_id\":11,\"message\":"
		"{\"chat\":{\"id\":123},\"text\":\"/dashboard\"}}]}";
	CHECK(process_telegram_updates(failed_dashboard, 200, base, "TEST", "123", 123,
				       "unused", &offset, &retry_seconds, &connection,
				       &sample, 1, &live_view, &dashboard, &delivery, 30 + 3 * TELEGRAM_DASHBOARD_UPDATE_INTERVAL_SECONDS) == -1);
	CHECK(offset == 11 && dashboard.message_id == 99 && dashboard.pending == 1);
	CHECK(live_view.view == VIEW_SYSTEM && live_view.message_id == 43);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(fclose(file) == 0);
}

static double last_test_request_time;

static int serve_test_request_either(int listener, int editing, const char *expected_text,
				     const char *alternative_text)
{
	char request[16384];
	size_t expected;
	size_t used;
	int client;
	for (;;) {
		struct pollfd event = {.fd = listener, .events = POLLIN};
		CHECK(poll(&event, 1, 10000) == 1);
		client = accept(listener, NULL, NULL);
		CHECK(client >= 0);
		memset(request, 0, sizeof(request));
		used = 0;
		expected = 0;
		ssize_t bytes = recv(client, request, sizeof(request) - 1, 0);
		while (bytes > 0) {
			used += (size_t)bytes;
			request[used] = '\0';
			char *body = strstr(request, "\r\n\r\n");
			if (body != NULL && strncmp(request, "GET ", 4) == 0)
				break;
			char *content_length = strstr(request, "Content-Length:");
			if (body != NULL && content_length != NULL) {
				expected = (size_t)(body + 4 - request) +
					(size_t)strtoul(content_length +
							 strlen("Content-Length:"), NULL, 10);
				if (used >= expected)
					break;
			}
			CHECK(used < sizeof(request) - 1);
			bytes = recv(client, request + used, sizeof(request) - 1 - used, 0);
		}
		if (strncmp(request, "GET /botTEST/getUpdates?", 24) == 0) {
			const char *body = "{\"ok\":true,\"result\":[]}";
			char response[256];
			int length = snprintf(response, sizeof(response),
					      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
					      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
					      strlen(body), body);
			CHECK(length > 0 && (size_t)length < sizeof(response));
			CHECK(send(client, response, (size_t)length, 0) == length);
			CHECK(close(client) == 0);
			continue;
		}
		break;
	}
	CHECK(expected != 0 && used >= expected);
	if (getenv("DASHBOARD_TEST_DEBUG") != NULL)
		fprintf(stderr, "DEBUG richiesta: %.160s\n", request);
	CHECK(strstr(request, "name=\"chat_id\"") != NULL);
	CHECK(strstr(request, "name=\"text\"") != NULL);
	int matches_expected = strstr(request, expected_text) != NULL;
	int matches_alternative = alternative_text != NULL &&
		strstr(request, alternative_text) != NULL;
	/* -1: l'attesa comprende un edit e un nuovo messaggio; l'ordine può variare. */
	int expected_editing = editing == -1 ? matches_expected : editing;
	CHECK(strstr(request, expected_editing ? "POST /botTEST/editMessageText " :
	     "POST /botTEST/sendMessage ") != NULL);
	if (!matches_expected && !matches_alternative)
	{
		fprintf(stderr, "Test HTTP: testo atteso non trovato: %s\n", expected_text);
	}
	CHECK(matches_expected || matches_alternative);
	if (strcmp(expected_text, "Connessione Telegram riuscita.") == 0) {
		CHECK(strstr(request, "/temperatura") != NULL);
		CHECK(strstr(request, "/alimentazione") != NULL);
		CHECK(strstr(request, "/sistema") != NULL);
		CHECK(strstr(request, "/allarmi") != NULL);
		CHECK(strstr(request, "/dashboard") != NULL);
		CHECK(strstr(request, "/aiuto") != NULL);
	}
	CHECK((strstr(request, "name=\"message_id\"") != NULL) == expected_editing);
	CHECK(monotonic_seconds(&last_test_request_time) == 0);
	const char *body = "{\"ok\":true,\"result\":{\"message_id\":42}}";
	char response[512];
	int length = snprintf(response, sizeof(response),
			      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
			      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
			      strlen(body), body);
	CHECK(length > 0 && (size_t)length < sizeof(response));
	CHECK(send(client, response, (size_t)length, 0) == length);
	CHECK(close(client) == 0);
	return matches_expected ? 0 : 1;
}

static void serve_test_request(int listener, int editing, const char *expected_text)
{
	serve_test_request_either(listener, editing, expected_text, NULL);
}

static void serve_optional_get_updates(int listener)
{
	struct pollfd event = {.fd = listener, .events = POLLIN};
	if (poll(&event, 1, 1000) != 1)
		return;
	int client = accept(listener, NULL, NULL);
	CHECK(client >= 0);
	char request[1024] = {0};
	CHECK(recv(client, request, sizeof(request) - 1, 0) > 0);
	CHECK(strncmp(request, "GET /botTEST/getUpdates?", 24) == 0);
	const char *body = "{\"ok\":true,\"result\":[]}";
	char response[256];
	int length = snprintf(response, sizeof(response),
			      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
			      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
			      strlen(body), body);
	CHECK(length > 0 && (size_t)length < sizeof(response));
	CHECK(send(client, response, (size_t)length, 0) == length);
	CHECK(close(client) == 0);
}

static void interrupt_get_updates(int listener)
{
	struct pollfd event = {.fd = listener, .events = POLLIN};
	CHECK(poll(&event, 1, 10000) == 1);
	int client = accept(listener, NULL, NULL);
	CHECK(client >= 0);
	char request[1024] = {0};
	CHECK(recv(client, request, sizeof(request) - 1, 0) > 0);
	CHECK(strncmp(request, "GET /botTEST/getUpdates?", 24) == 0);
	CHECK(close(client) == 0);
}

static void serve_temperature_command(int listener)
{
	struct pollfd event = {.fd = listener, .events = POLLIN};
	CHECK(poll(&event, 1, 10000) == 1);
	int client = accept(listener, NULL, NULL);
	CHECK(client >= 0);
	char request[1024] = {0};
	CHECK(recv(client, request, sizeof(request) - 1, 0) > 0);
	CHECK(strncmp(request, "GET /botTEST/getUpdates?", 24) == 0);
	const char *body =
		"{\"ok\":true,\"result\":[{\"update_id\":10,\"message\":"
		"{\"chat\":{\"id\":123},\"text\":\"/temperatura\"}}]}";
	char response[512];
	int length = snprintf(response, sizeof(response),
			      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
			      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
			      strlen(body), body);
	CHECK(length > 0 && (size_t)length < sizeof(response));
	CHECK(send(client, response, (size_t)length, 0) == length);
	CHECK(close(client) == 0);
}

static int open_test_listener(struct sockaddr_in *address)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(listener >= 0);
	memset(address, 0, sizeof(*address));
	address->sin_family = AF_INET;
	address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(bind(listener, (struct sockaddr *)address, sizeof(*address)) == 0);
	CHECK(listen(listener, 2) == 0);
	socklen_t address_size = sizeof(*address);
	CHECK(getsockname(listener, (struct sockaddr *)address, &address_size) == 0);
	return listener;
}

static void test_http_send_and_edit(void)
{
	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(15);
		serve_test_request(listener, 0, "valore di prova");
		serve_test_request(listener, 1, "valore di prova");
		close(listener);
		_exit(0);
	}
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	int64_t message_id = 0;
	unsigned int retry = 5;
	telegram_connection_t connection = {0};
	CHECK(send_dashboard(base, "TEST", "123", "valore di prova", &message_id, &retry,
			     &connection)
	      == TELEGRAM_ACCEPTED);
	CHECK(message_id == 42);
	CHECK(send_dashboard(base, "TEST", "123", "valore di prova", &message_id, &retry,
			     &connection)
	      == TELEGRAM_ACCEPTED);
	CHECK(message_id == 42);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void serve_rate_limit(int listener, unsigned int delay, int control_fd)
{
	int client = accept(listener, NULL, NULL);
	CHECK(client >= 0);
	if (control_fd >= 0) {
		char reason = TELEGRAM_STOP_USER;
		CHECK(send(control_fd, &reason, 1, MSG_NOSIGNAL) == 1);
	}
	char request[16384] = {0};
	size_t used = 0;
	ssize_t bytes = recv(client, request, sizeof(request) - 1, 0);
	while (bytes > 0) {
		used += (size_t)bytes;
		request[used] = '\0';
		char *body = strstr(request, "\r\n\r\n");
		if (body != NULL && strncmp(request, "GET ", 4) == 0)
			break;
		char *content_length = strstr(request, "Content-Length:");
		if (body != NULL && content_length != NULL &&
		    used >= (size_t)(body + 4 - request) +
		    (size_t)strtoul(content_length + strlen("Content-Length:"), NULL, 10))
			break;
		CHECK(used < sizeof(request) - 1);
		bytes = recv(client, request + used, sizeof(request) - 1 - used, 0);
	}
	CHECK(bytes > 0);
	char body[128];
	int body_length = snprintf(body, sizeof(body),
				   "{\"ok\":false,\"parameters\":{\"retry_after\":%u}}", delay);
	CHECK(body_length > 0 && (size_t)body_length < sizeof(body));
	char response[512];
	int length = snprintf(response, sizeof(response),
			      "HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\n"
			      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
			      strlen(body), body);
	CHECK(length > 0 && (size_t)length < sizeof(response));
	CHECK(send(client, response, (size_t)length, 0) == length);
	CHECK(close(client) == 0);
}

static void test_rate_limit_blocks_all_requests(void)
{
	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(10);
		serve_rate_limit(listener, 30, -1);
		struct pollfd event = {.fd = listener, .events = POLLIN};
		CHECK(poll(&event, 1, 1000) == 0);
		CHECK(close(listener) == 0);
		_exit(0);
	}
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	telegram_connection_t connection = {0};
	int64_t message_id = 0;
	unsigned int retry_seconds = 5;
	CHECK(send_dashboard(base, "TEST", "123", "test", &message_id, &retry_seconds,
			     &connection) == TELEGRAM_ERROR);
	CHECK(retry_seconds == 30 && connection.outage_pending == 0);
	retry_seconds = 5;
	CHECK(send_dashboard(base, "TEST", "123", "test", &message_id, &retry_seconds,
			     &connection) == TELEGRAM_ERROR);
	CHECK(retry_seconds > 0 && retry_seconds <= 30);
	int64_t offset = 0;
	dashboard_sample_t latest = {0};
	live_view_t live_view = {0};
	dashboard_delivery_t dashboard = {0};
	history_delivery_t delivery = {0};
	CHECK(poll_telegram_updates(base, "TEST", "123", 123, "unused", &offset,
				    &retry_seconds, &connection, &latest, 0,
				    &live_view, &dashboard, &delivery, 0) == -1);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_poll_accepts_slow_response(void)
{
	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0)
	{
		alarm(15);
		int client = accept(listener, NULL, NULL);
		CHECK(client >= 0);
		char request[1024] = {0};
		ssize_t received = recv(client, request, sizeof(request) - 1, 0);
		CHECK(received > 0);
		CHECK(strncmp(request, "GET /botTEST/getUpdates?", 24) == 0);
		unsigned int remaining = sleep(6);
		CHECK(remaining == 0);
		const char *body = "{\"ok\":true,\"result\":[]}";
		char response[256];
		int length = snprintf(response, sizeof(response),
				      "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
				      "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
				      strlen(body), body);
		CHECK(length > 0 && (size_t)length < sizeof(response));
		CHECK(send(client, response, (size_t)length, 0) == length);
		CHECK(close(client) == 0);
		CHECK(close(listener) == 0);
		_exit(0);
	}

	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	telegram_connection_t connection = {0};
	int64_t offset = 0;
	unsigned int retry_seconds = 5;
	dashboard_sample_t latest = {0};
	live_view_t live_view = {0};
	dashboard_delivery_t dashboard = {0};
	history_delivery_t history = {0};
	CHECK(poll_telegram_updates(base, "TEST", "123", 123, "unused", &offset,
				    &retry_seconds, &connection, &latest, 0,
				    &live_view, &dashboard, &history, 0) == 0);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_shutdown_notification_rate_limit(void)
{
	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(10);
		serve_rate_limit(listener, 1, -1);
		serve_test_request(listener, 0, "arresto volontario");
		CHECK(close(listener) == 0);
		_exit(0);
	}
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	telegram_connection_t connection = {0};
	CHECK(send_shutdown_notification(base, "TEST", "123", "arresto volontario",
					 &connection) == 0);
	double now;
	CHECK(monotonic_seconds(&now) == 0);
	connection.retry_after_until = now + 3;
	CHECK(send_shutdown_notification(base, "TEST", "123", "tempo insufficiente",
					 &connection) == -1);
	CHECK(connection.connected == 1);
	CHECK(monotonic_seconds(&now) == 0);
	connection.retry_after_until = now + 30;
	CHECK(send_shutdown_notification(base, "TEST", "123", "non inviare",
					 &connection) == -1);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_shutdown_during_rate_limited_updates(void)
{
	int control[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		close(control[1]);
		alarm(10);
		serve_rate_limit(listener, 30, control[0]);
		struct pollfd event = {.fd = listener, .events = POLLIN};
		CHECK(poll(&event, 1, 1000) == 0);
		CHECK(close(control[0]) == 0);
		CHECK(close(listener) == 0);
		_exit(0);
	}
	CHECK(close(control[0]) == 0);
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	shutdown_control_fd = control[1];
	telegram_connection_t connection = {0};
	int64_t offset = 0;
	unsigned int retry_seconds = 5;
	dashboard_sample_t latest = {0};
	live_view_t live_view = {0};
	dashboard_delivery_t dashboard = {0};
	history_delivery_t history = {0};
	CHECK(poll_telegram_updates(base, "TEST", "123", 123, "unused", &offset,
				    &retry_seconds, &connection, &latest, 0,
				    &live_view, &dashboard, &history, 0) == -1);
	CHECK(retry_seconds == 30 && connection.retry_after_until > 0);
	CHECK(send_shutdown_notification(base, "TEST", "123", "non inviare",
					 &connection) == -1);
	shutdown_control_fd = -1;
	curl_global_cleanup();
	CHECK(close(control[1]) == 0);
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_long_history_resumes_after_rate_limit(void)
{
	char path[] = "/tmp/telegram-long-history-XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0);
	FILE *csv = fdopen(fd, "w");
	CHECK(csv != NULL);
	CHECK(fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n",
		    csv) != EOF);
	char alarm_text[256], timestamp[64], start[64];
	memset(alarm_text, 'a', sizeof(alarm_text) - 1);
	alarm_text[sizeof(alarm_text) - 1] = '\0';
	memset(timestamp, 't', sizeof(timestamp) - 1);
	timestamp[sizeof(timestamp) - 1] = '\0';
	memset(start, 's', sizeof(start) - 1);
	start[sizeof(start) - 1] = '\0';
	for (int i = 0; i < 10; i++)
		CHECK(fprintf(csv, "\"%s\",\"alarm\",\"RIENTRATO\","
			      "\"#%d | Major | %s | posizione 1 | ora ECC800: %s\",\"\",\"\"\n",
			      timestamp, 46000 + i, alarm_text, start) > 0);
	CHECK(fflush(csv) == 0);
	char formatted[ALARM_HISTORY_SIZE];
	CHECK(format_alarm_history(path, formatted, sizeof(formatted)) == 0);
	CHECK(strlen(formatted) >= DASHBOARD_SIZE);
	CHECK(strstr(formatted, "#46000") != NULL && strstr(formatted, "#46009") != NULL);

	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(15);
		serve_test_request(listener, 0, "#46000");
		serve_rate_limit(listener, 1, -1);
		serve_test_request(listener, 0, "#46009");
		CHECK(close(listener) == 0);
		_exit(0);
	}
	CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	const char *updates =
		"{\"ok\":true,\"result\":[{\"update_id\":10,\"message\":"
		"{\"chat\":{\"id\":123},\"text\":\"/allarmi\"}}]}";
	int64_t offset = 0;
	unsigned int retry_seconds = 5;
	telegram_connection_t connection = {0};
	dashboard_sample_t sample = {0};
	live_view_t live_view = {0};
	dashboard_delivery_t dashboard = {0};
	history_delivery_t delivery = {0};
	CHECK(process_telegram_updates(updates, 200, base, "TEST", "123", 123, path,
				       &offset, &retry_seconds, &connection, &sample, 0,
				       &live_view, &dashboard, &delivery, 0) == -1);
	CHECK(offset == 0 && delivery.active && delivery.position > 0);
	CHECK(retry_seconds == 1);
	sleep(2);
	CHECK(process_telegram_updates(updates, 200, base, "TEST", "123", 123, path,
				       &offset, &retry_seconds, &connection, &sample, 0,
				       &live_view, &dashboard, &delivery, 2) == 0);
	CHECK(offset == 11 && !delivery.active);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(fclose(csv) == 0);
	CHECK(unlink(path) == 0);
}

static void test_dashboard_lifecycle(void)
{
	char path[] = "/tmp/telegram-dashboard-test-XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0);
	FILE *writer = fdopen(fd, "w");
	CHECK(writer != NULL);
	char events_path[] = "/tmp/telegram-events-test-XXXXXX";
	int events_fd = mkstemp(events_path);
	CHECK(events_fd >= 0);
	FILE *events_writer = fdopen(events_fd, "w");
	CHECK(events_writer != NULL);
	CHECK(fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n",
		    writer) != EOF);
	write_sample(writer, "first", 0);
	CHECK(fflush(writer) == 0);

	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(35);
		struct sigaction action = {0};
		action.sa_handler = handle_stop_signal;
		sigemptyset(&action.sa_mask);
		CHECK(sigaction(SIGTERM, &action, NULL) == 0);
		FILE *reader = fopen(path, "r");
		CHECK(reader != NULL);
		FILE *events_reader = fopen(events_path, "r");
		CHECK(events_reader != NULL);
		CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
		int result = run_dashboard(reader, events_reader, path, base,
					   "TEST", "123", 123, -1);
		curl_global_cleanup();
		CHECK(fclose(events_reader) == 0);
		CHECK(fclose(reader) == 0);
		_exit(result == 0 ? 0 : 1);
	}
	serve_test_request(listener, 0, "Connessione Telegram riuscita.");
	serve_test_request(listener, 0, "Campione: first");
	double first_dashboard_request = last_test_request_time;
	interrupt_get_updates(listener);
	write_sample(writer, "second", 1);
	CHECK(fflush(writer) == 0);
	char recovery[256];
	CHECK(snprintf(recovery, sizeof(recovery),
		       "Comunicazione Telegram interrotta: %s. Comunicazione ripristinata.",
		       curl_easy_strerror(CURLE_GOT_NOTHING)) > 0);
	int dashboard_first = serve_test_request_either(listener, -1,
		"Campione: second", recovery) == 0;
	if (dashboard_first) {
		CHECK(last_test_request_time - first_dashboard_request >= 5.0);
		serve_test_request(listener, 0, recovery);
	} else {
		serve_test_request(listener, 1, "Campione: second");
		CHECK(last_test_request_time - first_dashboard_request >= 5.0);
	}
	CHECK(fputs("second | NUOVO | Critical | #46136 | Test alarm | posizione 0\n",
		    events_writer) != EOF);
	CHECK(fflush(events_writer) == 0);
	serve_test_request(listener, 0, "Inizio: 2026-01-01 01:02:03");
	serve_temperature_command(listener);
	serve_test_request(listener, 0, "Campione: second\n\n🌡 TEMPERATURE");
	write_sample(writer, "third", 0);
	CHECK(fflush(writer) == 0);
	int view_first = serve_test_request_either(
		listener, 1, "Campione: third\n\n🖥 SISTEMA LOCALE",
		"Campione: third\n\n🌡 TEMPERATURE");
	if (view_first)
	{
		serve_test_request(listener, 1, "Campione: third\n\n🖥 SISTEMA LOCALE");
	}
	else
	{
		serve_test_request(listener, 1, "Campione: third\n\n🌡 TEMPERATURE");
	}
	serve_optional_get_updates(listener);
	CHECK(kill(child, SIGTERM) == 0);
	serve_test_request(listener, 0, "Dashboard Telegram disconnessa: richiesta di arresto (SIGTERM).");
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(close(listener) == 0);
	CHECK(fclose(writer) == 0);
	CHECK(fclose(events_writer) == 0);
	CHECK(unlink(path) == 0);
	CHECK(unlink(events_path) == 0);
}

static void test_managed_dashboard_shutdown(void)
{
	const char reasons[] = {TELEGRAM_STOP_USER, TELEGRAM_STOP_ERROR};
	const char *messages[] = {
		"raccolta terminata correttamente da terminale (Ctrl+C)",
		"raccolta terminata con errore"
	};
	for (size_t i = 0; i < sizeof(reasons) / sizeof(reasons[0]); i++) {
		FILE *writer = tmpfile();
		CHECK(writer != NULL);
		CHECK(fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n",
			    writer) != EOF);
		CHECK(fflush(writer) == 0);
		CHECK(fseek(writer, 0, SEEK_SET) == 0);
		int control[2];
		CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
		struct sockaddr_in address;
		int listener = open_test_listener(&address);
		char base[64];
		CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
			       ntohs(address.sin_port)) > 0);
		pid_t child = fork();
		CHECK(child >= 0);
		if (child == 0) {
			alarm(15);
			close(control[0]);
			struct sigaction ignore = {0};
			ignore.sa_handler = SIG_IGN;
			sigemptyset(&ignore.sa_mask);
			CHECK(sigaction(SIGINT, &ignore, NULL) == 0);
			FILE *events = tmpfile();
			CHECK(events != NULL);
			CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
			int result = run_dashboard(writer, events, "unused", base,
						   "TEST", "123", 123, control[1]);
			curl_global_cleanup();
			CHECK(fclose(events) == 0);
			CHECK(close(control[1]) == 0);
			_exit(result == 0 ? 0 : 1);
		}
		CHECK(close(control[1]) == 0);
		serve_test_request(listener, 0, "Connessione Telegram riuscita.");
		CHECK(kill(child, SIGINT) == 0);
		int status;
		CHECK(waitpid(child, &status, WNOHANG) == 0);
		CHECK(send(control[0], &reasons[i], 1, MSG_NOSIGNAL) == 1);
		CHECK(close(control[0]) == 0);
		serve_test_request(listener, 0, messages[i]);
		CHECK(waitpid(child, &status, 0) == child);
		CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
		CHECK(close(listener) == 0);
		CHECK(fclose(writer) == 0);
	}
}

static void test_dashboard_failure_notification(void)
{
	char path[] = "/tmp/telegram-failure-test-XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0);
	FILE *writer = fdopen(fd, "w");
	CHECK(writer != NULL);
	CHECK(fputs("\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n",
		    writer) != EOF);
	write_sample(writer, "first", 0);
	CHECK(fflush(writer) == 0);

	struct sockaddr_in address;
	int listener = open_test_listener(&address);
	char base[64];
	CHECK(snprintf(base, sizeof(base), "http://127.0.0.1:%u",
		       ntohs(address.sin_port)) > 0);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		alarm(20);
		FILE *reader = fopen(path, "r");
		FILE *events = tmpfile();
		CHECK(reader != NULL && events != NULL);
		CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
		int result = run_dashboard(reader, events, path, base, "TEST", "123", 123, -1);
		curl_global_cleanup();
		CHECK(fclose(events) == 0);
		CHECK(fclose(reader) == 0);
		_exit(result == -1 ? 0 : 1);
	}
	serve_test_request(listener, 0, "Connessione Telegram riuscita.");
	serve_test_request(listener, 0, "Campione: first");
	CHECK(fputs("riga non valida\n", writer) != EOF);
	CHECK(fflush(writer) == 0);
	serve_test_request(listener, 0, "Dashboard Telegram disconnessa: errore di lettura del CSV.");
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(close(listener) == 0);
	CHECK(fclose(writer) == 0);
	CHECK(unlink(path) == 0);
}

/* /limitazione mostra il limite letto da user.slice/cpu.max e i rallentamenti effettivi. */
static void test_cpu_limit_command(void)
{
	char max_path[] = "/tmp/test-cpu-max-XXXXXX";
	char stat_path[] = "/tmp/test-cpu-stat-XXXXXX";
	int max_fd = mkstemp(max_path);
	int stat_fd = mkstemp(stat_path);
	CHECK(max_fd >= 0 && stat_fd >= 0);
	FILE *max_file = fdopen(max_fd, "w");
	FILE *stat_file = fdopen(stat_fd, "w");
	CHECK(max_file != NULL && stat_file != NULL);
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	CHECK(ncpu > 0);
	/* Quota del 90% della capacita totale, come la scriverebbe il daemon. */
	CHECK(fprintf(max_file, "%ld 100000\n", 90000L * ncpu) > 0);
	CHECK(fprintf(stat_file, "usage_usec 1\nnr_periods 100\nnr_throttled 12\n"
		 "throttled_usec 3400000\n") >= 0);
	CHECK(fclose(max_file) == 0 && fclose(stat_file) == 0);
	const char *saved_max = cpu_limit_max_path;
	const char *saved_stat = cpu_limit_stat_path;
	cpu_limit_max_path = max_path;
	cpu_limit_stat_path = stat_path;

	int percent = 0;
	CHECK(parse_cpu_max("max 100000", ncpu, &percent) == 0 && percent == 100);
	CHECK(parse_cpu_max("360000 100000", 4, &percent) == 0 && percent == 90);
	CHECK(parse_cpu_max("340000 100000", 4, &percent) == 0 && percent == 85);
	CHECK(parse_cpu_max("max", 4, &percent) == -1);
	CHECK(parse_cpu_max("1000 0", 4, &percent) == -1);
	unsigned long long throttled = 99;
	unsigned long long usec = 99;
	parse_cpu_stat("nr_periods 5\nnr_throttled 3\nthrottled_usec 250000\n", &throttled, &usec);
	CHECK(throttled == 3 && usec == 250000);

	/* Con il campione compare anche la temperatura che determina lo stato. */
	dashboard_sample_t sample = {0};
	int sensor = cpu_state_sensor_index();
	CHECK(sensor >= 0);
	sample.values[sensor + SYSTEM_METRIC_COUNT].available = 1;
	strcpy(sample.values[sensor + SYSTEM_METRIC_COUNT].value, "38.950000");
	strcpy(sample.values[sensor + SYSTEM_METRIC_COUNT].unit, "C");
	command_context_t context = {.latest = &sample, .have_sample = 1};
	char reply[DASHBOARD_SIZE];
	dashboard_view_t view = VIEW_NONE;
	int is_history = 0;
	CHECK(prepare_command_reply(&context, "/limitazione", 1, reply, sizeof(reply),
				    &view, &is_history) == 0);
	CHECK(view == VIEW_NONE && is_history == 0);
	CHECK(strstr(reply, "Livello: limitazione media") != NULL);
	char expected[128];
	CHECK(snprintf(expected, sizeof(expected), "Processi utente: 90%% (%.2f CPU su %ld)",
		       0.9 * ncpu, ncpu) > 0);
	CHECK(strstr(reply, expected) != NULL);
	CHECK(strstr(reply, "Rallentamenti: 12 volte, 3.40 s") != NULL);
	CHECK(strstr(reply, "38.95 °C") != NULL);
	CHECK(strstr(command_help, "/limitazione") != NULL);

	/* Il sensore mostrato segue quello configurato per la limitazione CPU. */
	const char *saved_sensor = cpu_limit_sensor_oid;
	cpu_limit_sensor_oid = "HUAWEI-ECC-MIB::hwTempHumTempSensor.4124";
	int other_sensor = cpu_state_sensor_index();
	CHECK(other_sensor >= 0 && other_sensor != sensor);
	cpu_limit_sensor_oid = "HUAWEI-ECC-MIB::inesistente.0";
	CHECK(cpu_state_sensor_index() == -1);
	cpu_limit_sensor_oid = saved_sensor;

	/* Senza cgroup v2 il livello non e disponibile e il comando risponde lo stesso. */
	cpu_limit_max_path = "/nonexistent/cpu.max";
	cpu_limit_stat_path = "/nonexistent/cpu.stat";
	context.have_sample = 0;
	CHECK(prepare_command_reply(&context, "/limitazione", 2, reply, sizeof(reply),
				    &view, &is_history) == 0);
	CHECK(strstr(reply, "Livello: n.d.") != NULL);

	cpu_limit_max_path = saved_max;
	cpu_limit_stat_path = saved_stat;
	CHECK(unlink(max_path) == 0 && unlink(stat_path) == 0);
}

int main(void)
{
	test_csv_escaping();
	test_latest_sample_and_partial_row();
	test_incomplete_sample();
	test_invalid_csv_row();
	test_dashboard_format();
	test_api_response();
	test_alarm_presentation();
	test_legacy_alarm_notifications();
	test_monitor_event_notifications();
	test_alarm_history_command();
	test_live_commands();
	test_cpu_limit_command();
	test_http_send_and_edit();
	test_rate_limit_blocks_all_requests();
	test_poll_accepts_slow_response();
	test_shutdown_notification_rate_limit();
	test_shutdown_during_rate_limited_updates();
	test_long_history_resumes_after_rate_limit();
	test_dashboard_lifecycle();
	test_managed_dashboard_shutdown();
	test_dashboard_failure_notification();
	puts("Tutti i test della dashboard Telegram sono stati superati.");
	return EXIT_SUCCESS;
}
