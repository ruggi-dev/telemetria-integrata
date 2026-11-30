#define main fusionmodule_program_main
#include "../src/fusionmodule_daemon.c"
#undef main
#include "../src/snmp_metrics.c"

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static void set_test_oids(void)
{
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		sensors[i].value[0] = 1;
		sensors[i].value[1] = 3;
		sensors[i].value[2] = (oid)i + 1;
		sensors[i].length = 3;
	}
}

static void test_parse_seconds(void)
{
	unsigned int value = 0;
	CHECK(parse_positive_seconds("20", UINT_MAX, &value) == 0);
	CHECK(value == 20);
	CHECK(parse_positive_seconds("0", UINT_MAX, &value) == -1);
	CHECK(parse_positive_seconds(" -1", UINT_MAX, &value) == -1);
	CHECK(parse_positive_seconds("20s", UINT_MAX, &value) == -1);
	CHECK(parse_positive_seconds("999999999999999999999999", UINT_MAX, &value) == -1);
}

static void test_csv_escaping(void)
{
	FILE *csv = tmpfile();
	CHECK(csv != NULL);
	CHECK(write_csv_field(csv, "sensor,\"value\"") == 0);
	CHECK(fflush(csv) == 0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	char result[128];
	CHECK(fgets(result, sizeof(result), csv) != NULL);
	CHECK(strcmp(result, "\"sensor,\"\"value\"\"\"") == 0);
	CHECK(fclose(csv) == 0);
}

static void test_snmp_values(void)
{
	set_test_oids();
	netsnmp_pdu *response = snmp_pdu_create(SNMP_MSG_RESPONSE);
	CHECK(response != NULL);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		long value = i == 0 ? -217 : i == 6 ? 30 : i == 10 ? 10 :
			i == 12 ? 114 : i == 14 ? 477 : 234;
		CHECK(snmp_pdu_add_variable(response, sensors[i].value, sensors[i].length,
					    sensors[i].type, &value, sizeof(value)) != NULL);
	}
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "missing");
	decode_response(&metrics, response->variables);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
		CHECK(metrics.sensors[i].error[0] == '\0');
	CHECK(fabs(metrics.sensors[0].value - (-21.7)) < 0.00001);
	CHECK(fabs(metrics.sensors[6].value - 30.0) < 0.00001);
	CHECK(fabs(metrics.sensors[10].value - 1.0) < 0.00001);
	CHECK(strcmp(metrics.sensors[10].unit, "kW") == 0);
	CHECK(fabs(metrics.sensors[12].value - 11.4) < 0.00001);
	CHECK(fabs(metrics.sensors[14].value - 47.7) < 0.00001);
	CHECK(strcmp(metrics.sensors[14].unit, "raw/10") == 0);
	snmp_free_pdu(response);
}

static void test_snmp_invalid_values(void)
{
	set_test_oids();
	netsnmp_pdu *response = snmp_pdu_create(SNMP_MSG_RESPONSE);
	CHECK(response != NULL);
	CHECK(snmp_pdu_add_variable(response, sensors[0].value, sensors[0].length,
				    SNMP_NOSUCHINSTANCE, NULL, 0) != NULL);
	long value = 123;
	CHECK(snmp_pdu_add_variable(response, sensors[1].value, sensors[1].length,
				    ASN_GAUGE, &value, sizeof(value)) != NULL);
	CHECK(snmp_pdu_add_variable(response, sensors[3].value, sensors[3].length,
				    ASN_INTEGER, &value, sizeof(value)) != NULL);
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "missing");
	decode_response(&metrics, response->variables);
	CHECK(strstr(metrics.sensors[0].error, "non disponibile") != NULL);
	CHECK(strstr(metrics.sensors[1].error, "Tipo") != NULL);
	CHECK(strstr(metrics.sensors[2].error, "inatteso") != NULL);
	CHECK(strstr(metrics.sensors[3].error, "assente") != NULL);
	snmp_free_pdu(response);
}

static void test_system_metrics(void)
{
	cpu_times_t previous = {.user = 100, .idle = 100, .iowait = 20};
	cpu_times_t current = {.user = 150, .idle = 150, .iowait = 19};
	CHECK(fabs(metrics_cpu_usage_percent(&previous, &current) - 50.0) < 0.00001);
	current.user = 99;
	CHECK(isnan(metrics_cpu_usage_percent(&previous, &current)));
	io_stats_t old_io = {.read_sectors = 10, .written_sectors = 20};
	io_stats_t new_io = {.read_sectors = 1010, .written_sectors = 20};
	CHECK(fabs(metrics_io_throughput_mbps(&old_io, &new_io, 2.0) - 0.256) < 0.00001);
	CHECK(isnan(metrics_io_throughput_mbps(&old_io, &new_io, 0)));
	new_io.read_sectors = 9;
	CHECK(isnan(metrics_io_throughput_mbps(&old_io, &new_io, 1)));
	new_io.read_sectors = 1010;
	new_io.devices = 1;
	CHECK(isnan(metrics_io_throughput_mbps(&old_io, &new_io, 1)));
}

static void test_csv_output(void)
{
	FILE *csv = tmpfile();
	FILE *log_file = tmpfile();
	CHECK(csv != NULL && log_file != NULL);
	daemon_log_t log = {.file = log_file};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "Timeout SNMP");
	CHECK(write_cycle_results(csv, &log, "2026-01-02 03:04:05.123", 42, 0.5,
				  &metrics, -1) == 0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	char line[1024];
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"cpu_usage\",\"42.000000\",\"%\",\"\"") != NULL);
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"io_throughput\",\"0.500000\",\"MB/s\",\"\"") != NULL);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		CHECK(fgets(line, sizeof(line), csv) != NULL);
		CHECK(strstr(line, "\"\",\"") != NULL);
		CHECK(strstr(line, "\"Timeout SNMP\"") != NULL);
	}
	CHECK(fgets(line, sizeof(line), csv) == NULL);
	CHECK(fclose(csv) == 0);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_report_error(void)
{
	FILE *log_file = tmpfile();
	FILE *error_output = tmpfile();
	CHECK(log_file != NULL && error_output != NULL);
	daemon_log_t log = {.file = log_file};
	daemon_log_t invalid_log = {0};
	int original_stderr = dup(STDERR_FILENO);
	CHECK(original_stderr >= 0);
	CHECK(fflush(stderr) == 0);
	CHECK(dup2(fileno(error_output), STDERR_FILENO) >= 0);

	CHECK(report_error(&log, "Errore visibile", "ERRORE: valore 100%") == EXIT_FAILURE);
	CHECK(report_error(&log, NULL, "ERRORE: gia segnalato") == EXIT_FAILURE);
	CHECK(report_error(&invalid_log, "Altro errore", "ERRORE: log non disponibile")
	      == EXIT_FAILURE);

	CHECK(fflush(stderr) == 0);
	CHECK(dup2(original_stderr, STDERR_FILENO) >= 0);
	CHECK(close(original_stderr) == 0);

	CHECK(fseek(error_output, 0, SEEK_SET) == 0);
	char line[256];
	CHECK(fgets(line, sizeof(line), error_output) != NULL);
	CHECK(strcmp(line, "Errore visibile\n") == 0);
	CHECK(fgets(line, sizeof(line), error_output) != NULL);
	CHECK(strcmp(line, "Altro errore\n") == 0);
	CHECK(fgets(line, sizeof(line), error_output) != NULL);
	CHECK(strcmp(line, "Errore scrittura log\n") == 0);
	CHECK(fgets(line, sizeof(line), error_output) == NULL);

	CHECK(fseek(log_file, 0, SEEK_SET) == 0);
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "ERRORE: valore 100%") != NULL);
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "ERRORE: gia segnalato") != NULL);
	CHECK(fgets(line, sizeof(line), log_file) == NULL);
	CHECK(fclose(error_output) == 0);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_command_options(void)
{
	FILE *output = tmpfile();
	CHECK(output != NULL);
	int stdout_fd = dup(STDOUT_FILENO);
	int stderr_fd = dup(STDERR_FILENO);
	CHECK(stdout_fd >= 0 && stderr_fd >= 0);
	CHECK(fflush(stdout) == 0 && fflush(stderr) == 0);
	CHECK(dup2(fileno(output), STDOUT_FILENO) >= 0);
	CHECK(dup2(fileno(output), STDERR_FILENO) >= 0);

	int saved_optind = optind;
	int saved_opterr = opterr;
	opterr = 0;
	char *valid[] = {"fusionmodule-daemon", "-H", "localhost",
			 "-i", "2", "-d", "3", "-h", NULL};
	optind = 0;
	CHECK(fusionmodule_program_main(8, valid) == EXIT_SUCCESS);
	char *invalid[] = {"fusionmodule-daemon", "-i", "2", "-d", "0", NULL};
	optind = 0;
	CHECK(fusionmodule_program_main(5, invalid) == EXIT_FAILURE);
	optind = saved_optind;
	opterr = saved_opterr;

	CHECK(fflush(stdout) == 0 && fflush(stderr) == 0);
	CHECK(dup2(stdout_fd, STDOUT_FILENO) >= 0);
	CHECK(dup2(stderr_fd, STDERR_FILENO) >= 0);
	CHECK(close(stdout_fd) == 0 && close(stderr_fd) == 0);
	CHECK(fseek(output, 0, SEEK_SET) == 0);
	char text[1024];
	size_t length = fread(text, 1, sizeof(text) - 1, output);
	CHECK(!ferror(output));
	text[length] = '\0';
	CHECK(strstr(text, "Uso: fusionmodule-daemon") != NULL);
	CHECK(strstr(text, "Durata non valida: 0") != NULL);
	CHECK(fclose(output) == 0);
}

static void test_advance_deadline(void)
{
	struct timespec deadline = {.tv_sec = 100};
	struct timespec now = {.tv_sec = 101};
	CHECK(advance_deadline(&deadline, 2, &now) == 0);
	CHECK(deadline.tv_sec == 102);

	deadline.tv_sec = 100;
	now.tv_sec = 105;
	CHECK(advance_deadline(&deadline, 2, &now) == 0);
	CHECK(deadline.tv_sec == 104);

	deadline.tv_sec = 100;
	now.tv_sec = 106;
	CHECK(advance_deadline(&deadline, 2, &now) == 0);
	CHECK(deadline.tv_sec == 106);
}

static void test_monitor_setup_errors(void)
{
	FILE *log_file = tmpfile();
	FILE *error_output = tmpfile();
	CHECK(log_file != NULL && error_output != NULL);
	daemon_log_t log = {.file = log_file};
	char path[] = "/tmp/fusionmodule-test-XXXXXX";
	int fd = mkstemp(path);
	CHECK(fd >= 0);
	FILE *existing = fdopen(fd, "w");
	CHECK(existing != NULL);
	CHECK(fputs("originale\n", existing) != EOF);
	CHECK(fclose(existing) == 0);

	int stderr_fd = dup(STDERR_FILENO);
	CHECK(stderr_fd >= 0);
	CHECK(fflush(stderr) == 0);
	CHECK(dup2(fileno(error_output), STDERR_FILENO) >= 0);
	CHECK(run_monitor_with_csv(&log, path, "localhost", "test", "/dev/null/MIB", 1, 1)
	      == EXIT_FAILURE);

	existing = fopen(path, "r");
	CHECK(existing != NULL);
	char line[256];
	CHECK(fgets(line, sizeof(line), existing) != NULL);
	CHECK(strcmp(line, "originale\n") == 0);
	CHECK(fclose(existing) == 0);
	CHECK(unlink(path) == 0);

	CHECK(run_monitor_with_csv(&log, path, "localhost", "test", "/dev/null/MIB", 1, 1)
	      == EXIT_FAILURE);
	CHECK(fflush(stderr) == 0);
	CHECK(dup2(stderr_fd, STDERR_FILENO) >= 0);
	CHECK(close(stderr_fd) == 0);
	existing = fopen(path, "r");
	CHECK(existing != NULL);
	CHECK(fgets(line, sizeof(line), existing) != NULL);
	CHECK(strcmp(line, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") == 0);
	CHECK(fclose(existing) == 0);
	CHECK(unlink(path) == 0);

	CHECK(fseek(log_file, 0, SEEK_SET) == 0);
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "Avvio; host SNMP: localhost") != NULL);
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "inizializzazione SNMP fallita") != NULL);
	CHECK(fclose(error_output) == 0);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_snmp_timeout(void)
{
	int sink = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(sink >= 0);
	struct sockaddr_in address = {0};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	CHECK(bind(sink, (struct sockaddr *)&address, sizeof(address)) == 0);
	socklen_t length = sizeof(address);
	CHECK(getsockname(sink, (struct sockaddr *)&address, &length) == 0);
	char host[64], mib[4096];
	snprintf(host, sizeof(host), "udp:127.0.0.1:%u", ntohs(address.sin_port));
	const char *mib_dir = getenv("ECC_MIB_DIR");
	if (mib_dir == NULL || mib_dir[0] == '\0') {
		const char *home = getenv("HOME");
		CHECK(home != NULL);
		int n = snprintf(mib, sizeof(mib), "%s/MIB", home);
		CHECK(n >= 0 && (size_t)n < sizeof(mib));
		mib_dir = mib;
	}
	CHECK(snmp_client_init(host, "test-community", mib_dir) == 0);
	fusion_module_metrics_t metrics;
	CHECK(snmp_client_read_metrics(&metrics) == -1);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
		CHECK(strcmp(metrics.sensors[i].error, "Timeout SNMP") == 0);

	FILE *csv = tmpfile();
	FILE *log_file = tmpfile();
	CHECK(csv != NULL && log_file != NULL);
	daemon_log_t log = {.file = log_file};
	struct timespec start, end;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
	CHECK(run_monitor(csv, "test.csv", &log, 1, 1) == EXIT_SUCCESS);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
	CHECK(seconds_between(&start, &end) >= 1.0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	char line[1024];
	for (size_t i = 0; i < FUSION_SENSOR_COUNT + 2; i++)
		CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(fgets(line, sizeof(line), csv) == NULL);
	CHECK(fclose(csv) == 0);

	csv = tmpfile();
	CHECK(csv != NULL);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
	CHECK(run_monitor(csv, "test.csv", &log, 2, 1) == EXIT_SUCCESS);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
	CHECK(seconds_between(&start, &end) >= 1.0);
	CHECK(fseek(csv, 0, SEEK_END) == 0);
	CHECK(ftell(csv) == 0);
	CHECK(fclose(csv) == 0);
	CHECK(daemon_log_close(&log) == 0);
	snmp_client_close();
	CHECK(close(sink) == 0);
}

int main(void)
{
	test_parse_seconds();
	test_csv_escaping();
	test_snmp_values();
	test_snmp_invalid_values();
	test_system_metrics();
	test_csv_output();
	test_report_error();
	test_command_options();
	test_advance_deadline();
	test_monitor_setup_errors();
	test_snmp_timeout();
	puts("Tutti i test fusionmodule sono stati superati.");
	return EXIT_SUCCESS;
}
