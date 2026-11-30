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

static void write_sample(FILE *file, const char *timestamp, int unavailable)
{
	CHECK(fprintf(file, "\"%s\",\"system\",\"cpu_usage\",\"30.500000\",\"%%\",\"\"\n",
		      timestamp) > 0);
	CHECK(fprintf(file, "\"%s\",\"system\",\"io_throughput\",\"0.125000\",\"MB/s\",\"\"\n",
		      timestamp) > 0);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		const char *value = unavailable && i == 1 ? "" : "12.300000";
		const char *error = unavailable && i == 1 ? "Timeout SNMP" : "";
		const char *unit = i < 6 || (i >= 8 && i < 10) ? "C" :
			i == 14 ? "raw/10" : "W";
		CHECK(fprintf(file, "\"%s\",\"snmp\",\"%s\",\"%s\",\"%s\",\"%s\"\n",
			      timestamp, sensor_oids[i], value, unit, error) > 0);
	}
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
	char cpu[] = "\"one\",\"system\",\"cpu_usage\",\"1\",\"%\",\"\"\n";
	char next_cpu[] = "\"two\",\"system\",\"cpu_usage\",\"2\",\"%\",\"\"\n";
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
	CHECK(strstr(text, "CPU: 30.50 %") != NULL);
	CHECK(strstr(text, "I/O dischi: 0.12 MB/s") != NULL);
	CHECK(strstr(text, "Mandata aria 4121: 12.30 °C") != NULL);
	CHECK(strstr(text, "Mandata aria 4122: non disponibile") != NULL);
	CHECK(strstr(text, "Potenza uscita DC 111: 12.30 raw/10") != NULL);
	char *temperatures = strstr(text, "\nTEMPERATURE\n");
	char *environment = strstr(text, "Sensore ambiente 4124:");
	char *power = strstr(text, "\nALIMENTAZIONE\n");
	char *psu = strstr(text, "Potenza PSU 4121:");
	char *ups = strstr(text, "Potenza UPS 4118:");
	CHECK(temperatures != NULL && environment != NULL && power != NULL);
	CHECK(psu != NULL && ups != NULL);
	CHECK(temperatures < environment && environment < power);
	CHECK(power < psu && psu < ups);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
		CHECK(strstr(text, sensor_labels[i]) != NULL);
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

static void serve_test_request(int listener, int editing, const char *expected_text)
{
	struct pollfd event = {.fd = listener, .events = POLLIN};
	CHECK(poll(&event, 1, 10000) == 1);
	int client = accept(listener, NULL, NULL);
	CHECK(client >= 0);
	char request[16384] = {0};
	size_t used = 0;
	size_t expected = 0;
	ssize_t bytes = recv(client, request, sizeof(request) - 1, 0);
	while (bytes > 0) {
		used += (size_t)bytes;
		request[used] = '\0';
		char *body = strstr(request, "\r\n\r\n");
		char *content_length = strstr(request, "Content-Length:");
		if (body != NULL && content_length != NULL) {
			expected = (size_t)(body + 4 - request) +
				(size_t)strtoul(content_length + strlen("Content-Length:"), NULL, 10);
			if (used >= expected)
				break;
		}
		CHECK(used < sizeof(request) - 1);
		bytes = recv(client, request + used, sizeof(request) - 1 - used, 0);
	}
	CHECK(expected != 0 && used >= expected);
	CHECK(strstr(request, !editing ? "POST /botTEST/sendMessage " :
		     "POST /botTEST/editMessageText ") != NULL);
	CHECK(strstr(request, "name=\"chat_id\"") != NULL);
	CHECK(strstr(request, "name=\"text\"") != NULL);
	CHECK(strstr(request, expected_text) != NULL);
	CHECK((strstr(request, "name=\"message_id\"") != NULL) == editing);
	const char *body = "{\"ok\":true,\"result\":{\"message_id\":42}}";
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
	CHECK(send_dashboard(base, "TEST", "123", "valore di prova", &message_id, &retry)
	      == TELEGRAM_ACCEPTED);
	CHECK(message_id == 42);
	CHECK(send_dashboard(base, "TEST", "123", "valore di prova", &message_id, &retry)
	      == TELEGRAM_ACCEPTED);
	CHECK(message_id == 42);
	curl_global_cleanup();
	CHECK(close(listener) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_dashboard_lifecycle(void)
{
	char path[] = "/tmp/telegram-dashboard-test-XXXXXX";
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
		struct sigaction action = {0};
		action.sa_handler = handle_stop_signal;
		sigemptyset(&action.sa_mask);
		CHECK(sigaction(SIGTERM, &action, NULL) == 0);
		FILE *reader = fopen(path, "r");
		CHECK(reader != NULL);
		CHECK(curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK);
		int result = run_dashboard(reader, base, "TEST", "123");
		curl_global_cleanup();
		CHECK(fclose(reader) == 0);
		_exit(result == 0 ? 0 : 1);
	}
	serve_test_request(listener, 0, "Campione: first");
	write_sample(writer, "second", 1);
	CHECK(fflush(writer) == 0);
	serve_test_request(listener, 1, "Campione: second");
	CHECK(kill(child, SIGTERM) == 0);
	int status;
	CHECK(waitpid(child, &status, 0) == child);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	CHECK(close(listener) == 0);
	CHECK(fclose(writer) == 0);
	CHECK(unlink(path) == 0);
}

int main(void)
{
	test_csv_escaping();
	test_latest_sample_and_partial_row();
	test_incomplete_sample();
	test_invalid_csv_row();
	test_dashboard_format();
	test_api_response();
	test_http_send_and_edit();
	test_dashboard_lifecycle();
	puts("Tutti i test della dashboard Telegram sono stati superati.");
	return EXIT_SUCCESS;
}
