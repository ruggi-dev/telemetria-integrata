#define main fusionmodule_program_main
#include "../src/fusionmoduled.c"
#undef main
#include <net-snmp/net-snmp-config.h>
#include <net-snmp/net-snmp-includes.h>
#include <net-snmp/library/scapi.h>
static int test_synch_response(netsnmp_session *session, netsnmp_pdu *request,
			       netsnmp_pdu **response);
#define snmp_synch_response test_synch_response
#include "../src/snmp_metrics.c"
#undef snmp_synch_response

#include <arpa/inet.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(condition) do { \
	if (!(condition)) { \
		fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
		exit(EXIT_FAILURE); \
	} \
} while (0)

static int mock_alarm_walk;
static size_t mock_alarm_step;

static int test_synch_response(netsnmp_session *session, netsnmp_pdu *request,
			       netsnmp_pdu **response)
{
	if (!mock_alarm_walk)
		return snmp_synch_response(session, request, response);

	static const unsigned long indices[] = {46136, 46160, 46166};
	static const char *texts[] = {
		"Abnormal bypass voltage(ID:0010-1)", "Illegal open door",
		"Door open time-out"
	};
	static const char *times[] = {
		"2026-11-25 17:51:15", "2026-11-25 23:21:09",
		"2026-11-26 15:43:14"
	};
	static const long levels[] = {3, 2, 2};
	static const long positions[] = {0, 1, 1};
	const oid text_base[] = {1, 3, 6, 1, 4, 1, 2011, 6, 178, 1, 1, 1, 2, 4, 1, 2};
	const size_t base_length = sizeof(text_base) / sizeof(text_base[0]);
	size_t row = mock_alarm_step / 2;
	*response = snmp_pdu_create(SNMP_MSG_RESPONSE);
	CHECK(*response != NULL);
	(*response)->errstat = SNMP_ERR_NOERROR;

	if (mock_alarm_step % 2 == 0) {
		CHECK(request->command == SNMP_MSG_GETNEXT);
		size_t expected_length = base_length + (row > 0 ? 1 : 0);
		CHECK(request->variables != NULL &&
		      request->variables->name_length == expected_length);
		CHECK(snmp_oid_compare(request->variables->name, base_length,
				       text_base, base_length) == 0);
		if (row > 0)
			CHECK(request->variables->name[base_length] == indices[row - 1]);
		oid result[MAX_OID_LEN];
		memcpy(result, text_base, sizeof(text_base));
		if (row < 3 && mock_alarm_walk != 2) {
			result[base_length] = indices[row];
			CHECK(snmp_pdu_add_variable(*response, result, base_length + 1,
						    ASN_OCTET_STR, texts[row],
						    strlen(texts[row])) != NULL);
		} else {
			result[base_length - 1] = 3;
			long value = 3;
			CHECK(snmp_pdu_add_variable(*response, result, base_length,
						    ASN_INTEGER, &value,
						    sizeof(value)) != NULL);
		}
	} else {
		CHECK(row < 3 && request->command == SNMP_MSG_GET);
		const int columns[] = {3, 5, 6};
		netsnmp_variable_list *variable = request->variables;
		for (size_t i = 0; i < 3; i++) {
			oid expected[MAX_OID_LEN];
			memcpy(expected, text_base, sizeof(text_base));
			expected[base_length - 1] = columns[i];
			expected[base_length] = indices[row];
			CHECK(variable != NULL &&
			      snmp_oid_compare(variable->name, variable->name_length,
					       expected, base_length + 1) == 0);
			const void *value = i == 0 ? (const void *)&levels[row] :
				i == 1 ? (const void *)times[row] :
				(const void *)&positions[row];
			size_t value_length = i == 1 ? strlen(times[row]) : sizeof(long);
			u_char type = i == 0 ? ASN_INTEGER :
				i == 1 ? ASN_OCTET_STR : ASN_GAUGE;
			CHECK(snmp_pdu_add_variable(*response, expected, base_length + 1,
						    type, value, value_length) != NULL);
			variable = variable->next_variable;
		}
		CHECK(variable == NULL);
	}
	mock_alarm_step++;
	snmp_free_pdu(request);
	return STAT_SUCCESS;
}

static void set_test_oids(void)
{
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		sensors[i].value[0] = 1;
		sensors[i].value[1] = 3;
		sensors[i].value[2] = (oid)i + 1;
		sensors[i].length = 3;
	}
}

/* Conta le righe del file di log che contengono text. */
static int count_lines(FILE *file, const char *text);

static void test_cpu_limit_state(void)
{
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	monitor_t monitor = {.log = &log, .cpu_state = CPU_LIMIT_UNKNOWN};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "Timeout SNMP");
	const cpu_limit_thresholds_t thresholds = CPU_LIMIT_TEMPERATURE_THRESHOLDS_INITIALIZER;
	size_t sensor_index = 0;
	int sensor_found = 0;
	while (sensor_index < FUSION_SENSOR_COUNT && !sensor_found)
	{
		int comparison = strcmp(metrics.sensors[sensor_index].oid, thresholds.sensor_oid);
		sensor_found = comparison == 0;
		if (!sensor_found)
		{
			sensor_index++;
		}
	}
	CHECK(sensor_index < FUSION_SENSOR_COUNT);
	snmp_metric_t *sensor = &metrics.sensors[sensor_index];

	CHECK(choose_cpu_state(&monitor, &metrics, "inizio") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_UNKNOWN);
	CHECK(fseek(log_file, 0, SEEK_SET) == 0);
	char line[512];
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "non disponibile") != NULL);
	CHECK(fseek(log_file, 0, SEEK_END) == 0);

	sensor->error[0] = '\0';
	sensor->value = 37.9;
	CHECK(choose_cpu_state(&monitor, &metrics, "ingresso leggero") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_LIGHT);
	sensor->value = 38.9;
	CHECK(choose_cpu_state(&monitor, &metrics, "ingresso medio") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_MEDIUM);
	sensor->value = 40.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "salita") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);

	sensor->value = 39.1;
	CHECK(choose_cpu_state(&monitor, &metrics, "isteresi") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);
	sensor->value = 39.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "rientro alto") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_MEDIUM);
	sensor->value = 38.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "rientro medio") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_LIGHT);
	sensor->value = 37.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "rientro leggero") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_NORMAL);

	sensor->value = 39.9;
	CHECK(choose_cpu_state(&monitor, &metrics, "salto alto") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);
	sensor->value = 37.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "salto normale") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_NORMAL);

	monitor.cpu_state = CPU_LIMIT_HIGH;
	int missing_before = count_lines(log_file, "non disponibile al campione");
	int recovered_before = count_lines(log_file, "di nuovo disponibile");
	strcpy(sensor->error, "Timeout SNMP");
	CHECK(choose_cpu_state(&monitor, &metrics, "errore") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);
	CHECK(choose_cpu_state(&monitor, &metrics, "errore2") == EXIT_SUCCESS);
	CHECK(count_lines(log_file, "non disponibile al campione") == missing_before + 1);
	sensor->error[0] = '\0';
	sensor->value = 37.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "ritorno") == EXIT_SUCCESS);
	CHECK(count_lines(log_file, "di nuovo disponibile") == recovered_before + 1);
	monitor.cpu_state = (cpu_limit_state_t)999;
	CHECK(choose_cpu_state(&monitor, &metrics, "stato invalido") == EXIT_FAILURE);
	CHECK(monitor.cpu_state == (cpu_limit_state_t)999);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_missing_sensor_policy(void)
{
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	monitor_t monitor = {.log = &log, .cpu_state = CPU_LIMIT_NORMAL};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "Timeout SNMP");
	const cpu_limit_thresholds_t thresholds = CPU_LIMIT_TEMPERATURE_THRESHOLDS_INITIALIZER;
	size_t sensor_index = 0;
	while (sensor_index < FUSION_SENSOR_COUNT &&
	       strcmp(metrics.sensors[sensor_index].oid, thresholds.sensor_oid) != 0)
	{
		sensor_index++;
	}
	CHECK(sensor_index < FUSION_SENSOR_COUNT);
	snmp_metric_t *sensor = &metrics.sensors[sensor_index];

	/* Sotto il limite lo stato non cambia. */
	for (unsigned int i = 0; i < SENSOR_MISSING_LIMIT_SAMPLES - 1; i++)
	{
		CHECK(choose_cpu_state(&monitor, &metrics, "assente") == EXIT_SUCCESS);
	}
	CHECK(monitor.cpu_state == CPU_LIMIT_NORMAL);

	/* Al limite lo stato diventa medio e resta medio alle letture successive. */
	CHECK(choose_cpu_state(&monitor, &metrics, "limite") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_MEDIUM);
	CHECK(choose_cpu_state(&monitor, &metrics, "oltre") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_MEDIUM);

	/* Uno stato alto non viene abbassato dalla regola. */
	monitor.cpu_state = CPU_LIMIT_HIGH;
	CHECK(choose_cpu_state(&monitor, &metrics, "alto") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);

	/* Il ritorno del sensore azzera il contatore e riprende la logica normale. */
	sensor->error[0] = '\0';
	sensor->value = 37.0;
	CHECK(choose_cpu_state(&monitor, &metrics, "ritorno") == EXIT_SUCCESS);
	CHECK(monitor.sensor_missing_samples == 0);
	CHECK(monitor.cpu_state == CPU_LIMIT_NORMAL);

	fclose(log_file);
}

static void test_cpu_sensor_selection(void)
{
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	monitor_t monitor = {.log = &log, .cpu_state = CPU_LIMIT_UNKNOWN};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "Timeout SNMP");
	size_t default_index = 0;
	while (default_index < FUSION_SENSOR_COUNT &&
	       strcmp(metrics.sensors[default_index].oid,
		      CPU_LIMIT_TEMPERATURE_SENSOR_OID) != 0)
	{
		default_index++;
	}
	CHECK(default_index < FUSION_SENSOR_COUNT);
	size_t chosen_index = default_index + 1;
	CHECK(chosen_index < FUSION_SENSOR_COUNT);
	snmp_metric_t *default_sensor = &metrics.sensors[default_index];
	snmp_metric_t *chosen_sensor = &metrics.sensors[chosen_index];

	CHECK(cpu_limit_sensor_valid(CPU_LIMIT_TEMPERATURE_SENSOR_OID) == 1);
	CHECK(cpu_limit_sensor_valid(chosen_sensor->oid) == 1);
	CHECK(cpu_limit_sensor_valid("HUAWEI-ECC-MIB::inesistente.0") == 0);
	CHECK(cpu_limit_sensor_valid(NULL) == 0);

	default_sensor->error[0] = '\0';
	default_sensor->value = 40.0;
	chosen_sensor->error[0] = '\0';
	chosen_sensor->value = 37.0;
	monitor.cpu_sensor_oid = chosen_sensor->oid;
	CHECK(choose_cpu_state(&monitor, &metrics, "sensore scelto") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_NORMAL);

	monitor.cpu_sensor_oid = NULL;
	monitor.cpu_state = CPU_LIMIT_UNKNOWN;
	CHECK(choose_cpu_state(&monitor, &metrics, "sensore predefinito") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_snmp_failure_alert(void)
{
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	FILE *events_file = tmpfile();
	CHECK(events_file != NULL);
	monitor_t monitor = {.log = &log, .events = events_file};

	for (unsigned int i = 0; i < SNMP_FAILURE_ALERT_SAMPLES - 1; i++) {
		CHECK(track_snmp_status(&monitor, "ora", -1) == EXIT_SUCCESS);
	}
	CHECK(monitor.snmp_alert_reported == 0);

	/* Alla soglia l'avviso e scritto una sola volta. */
	CHECK(track_snmp_status(&monitor, "ora", -1) == EXIT_SUCCESS);
	CHECK(monitor.snmp_alert_reported == 1);
	CHECK(track_snmp_status(&monitor, "ora", -1) == EXIT_SUCCESS);
	CHECK(monitor.snmp_failed_samples == SNMP_FAILURE_ALERT_SAMPLES + 1);

	/* Il ritorno della risposta azzera il contatore e scrive il rientro. */
	CHECK(track_snmp_status(&monitor, "ora", 0) == EXIT_SUCCESS);
	CHECK(monitor.snmp_failed_samples == 0);
	CHECK(monitor.snmp_alert_reported == 0);

	CHECK(fseek(log_file, 0, SEEK_SET) == 0);
	char line[512];
	int alerts = 0;
	int recoveries = 0;
	while (fgets(line, sizeof(line), log_file) != NULL) {
		if (strstr(line, "ALLARME: centralina") != NULL) {
			alerts++;
		}
		if (strstr(line, "di nuovo raggiungibile") != NULL) {
			recoveries++;
		}
	}
	CHECK(alerts == 1);
	CHECK(recoveries == 1);
	fclose(log_file);

	/* Il file eventi riceve le due righe lette da Telegram. */
	CHECK(fseek(events_file, 0, SEEK_SET) == 0);
	int event_lines = 0;
	int down_events = 0;
	int up_events = 0;
	while (fgets(line, sizeof(line), events_file) != NULL) {
		event_lines++;
		if (strstr(line, "Monitoraggio ECC800: ora | CENTRALINA | NON RAGGIUNGIBILE |") != NULL) {
			down_events++;
		}
		if (strstr(line, "Monitoraggio ECC800: ora | CENTRALINA | RAGGIUNGIBILE |") != NULL) {
			up_events++;
		}
	}
	CHECK(event_lines == 2);
	CHECK(down_events == 1);
	CHECK(up_events == 1);
	fclose(events_file);
}

static double elapsed_since(const struct timespec *start)
{
	struct timespec now;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &now) == 0);
	return seconds_between(start, &now);
}

/* Senza sessione ogni lettura fallisce subito: si verificano ciclo di vita e ritmo. */
static void test_snmp_reader_lifecycle(void)
{
	snmp_client_close();
	snmp_reader_t reader;
	CHECK(initialize_snmp_reader(&reader, 1, 1) == 0);

	fusion_module_metrics_t metrics;
	int status = 0;
	unsigned long seq = 0;
	struct timespec read_time;
	/* La prima lettura e sincrona: nomi dei sensori subito presenti. */
	snmp_reader_copy_metrics(&reader, &metrics, &status, &seq, &read_time);
	CHECK(seq >= 1);
	CHECK(status == -1);
	CHECK(metrics.sensors[0].oid != NULL && metrics.sensors[0].error[0] != '\0');

	struct timespec pause = {1, 600000000L};
	nanosleep(&pause, NULL);
	unsigned long later = 0;
	snmp_reader_copy_metrics(&reader, &metrics, &status, &later, &read_time);
	CHECK(later > seq);

	active_alarm_t alarms[SNMP_MAX_ACTIVE_ALARMS];
	size_t count = 0;
	int alarm_status = 0;
	char error[SNMP_METRIC_ERROR_SIZE];
	unsigned long alarm_seq = 0;
	CHECK(snmp_reader_copy_alarms_if_new(&reader, &alarm_seq, alarms, &count, &alarm_status,
					     error, sizeof(error)) == 1);
	CHECK(alarm_status != 0);
	unsigned long same = alarm_seq;
	CHECK(snmp_reader_copy_alarms_if_new(&reader, &same, alarms, &count, &alarm_status,
					     error, sizeof(error)) == 0 || same != alarm_seq);

	/* L'arresto sveglia il thread in attesa: non aspetta l'intervallo. */
	struct timespec stop_start;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &stop_start) == 0);
	snmp_reader_stop(&reader);
	CHECK(elapsed_since(&stop_start) < 0.5);
	CHECK(reader.running == 0);
	snmp_reader_stop(&reader);
}

/* Conta le righe del file eventi che contengono text. */
static int count_lines(FILE *file, const char *text)
{
	CHECK(fseek(file, 0, SEEK_SET) == 0);
	char line[1024];
	int found = 0;
	while (fgets(line, sizeof(line), file) != NULL) {
		if (strstr(line, text) != NULL)
			found++;
	}
	CHECK(fseek(file, 0, SEEK_END) == 0);
	return found;
}

/* Lascia avanzare i contatori di /proc/stat, cosi il campione non viene saltato. */
static int take_sample_after_pause(monitor_t *monitor)
{
	struct timespec pause = {0, 150000000L};
	nanosleep(&pause, NULL);
	return take_sample(monitor);
}

/* Snapshot pubblicato a mano: dato vecchio, avviso unico, poi rientro. */
static void test_snmp_stale_snapshot(void)
{
	FILE *log_file = tmpfile();
	FILE *csv = tmpfile();
	FILE *events = tmpfile();
	CHECK(log_file != NULL && csv != NULL && events != NULL);
	daemon_log_t log = {.file = log_file};

	snmp_reader_t reader;
	memset(&reader, 0, sizeof(reader));
	CHECK(pthread_mutex_init(&reader.lock, NULL) == 0);
	initialize_metrics(&reader.shared.metrics, "");
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		reader.shared.metrics.sensors[i].error[0] = '\0';
		reader.shared.metrics.sensors[i].value = 20.0;
	}
	reader.shared.metrics_status = 0;
	reader.shared.metrics_seq = 1;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &reader.shared.metrics_time) == 0);
	reader.shared.metrics_time.tv_sec -= 10;

	monitor_t monitor = {.csv = csv, .events = events, .log = &log, .interval = 1,
			     .cpu_state = CPU_LIMIT_UNKNOWN, .reader = &reader};
	CHECK(prepare_monitor(&monitor) == EXIT_SUCCESS);

	CHECK(take_sample_after_pause(&monitor) == EXIT_SUCCESS);
	CHECK(take_sample_after_pause(&monitor) == EXIT_SUCCESS);
	CHECK(count_lines(events, "| CENTRALINA | DATI NON AGGIORNATI |") == 1);
	CHECK(count_lines(csv, "dati SNMP non aggiornati") > 0);
	CHECK(monitor.snmp_stale_reported == 1);

	/* Nuova lettura recente: rientro scritto una volta e contatori azzerati. */
	pthread_mutex_lock(&reader.lock);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &reader.shared.metrics_time) == 0);
	reader.shared.metrics_seq = 2;
	pthread_mutex_unlock(&reader.lock);
	CHECK(take_sample_after_pause(&monitor) == EXIT_SUCCESS);
	CHECK(take_sample_after_pause(&monitor) == EXIT_SUCCESS);
	CHECK(count_lines(events, "| CENTRALINA | DATI AGGIORNATI |") == 1);
	CHECK(monitor.snmp_stale_reported == 0);
	CHECK(monitor.snmp_failed_samples == 0);

	pthread_mutex_destroy(&reader.lock);
	fclose(log_file);
	fclose(csv);
	fclose(events);
}

static void test_snmp_error_logging(void)
{
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	monitor_t monitor = {.log = &log};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "Timeout SNMP");

	/* Errore di richiesta: una sola riga anche su campioni ripetuti. */
	CHECK(log_snmp_errors(&monitor, &metrics, -1) == EXIT_SUCCESS);
	CHECK(log_snmp_errors(&monitor, &metrics, -1) == EXIT_SUCCESS);
	CHECK(count_lines(log_file, "ERRORE SNMP: Timeout SNMP") == 1);

	/* Richiesta riuscita con un sensore in errore: una riga, poi il rientro. */
	initialize_metrics(&metrics, "");
	CHECK(strlen(metrics.sensors[1].oid) > 0);
	CHECK(strcmp(metrics.sensors[1].error, "") == 0);
	snprintf(metrics.sensors[1].error, sizeof(metrics.sensors[1].error), "Bad value");
	CHECK(log_snmp_errors(&monitor, &metrics, 0) == EXIT_SUCCESS);
	CHECK(log_snmp_errors(&monitor, &metrics, 0) == EXIT_SUCCESS);
	CHECK(count_lines(log_file, "Lettura SNMP ripristinata.") == 1);
	CHECK(count_lines(log_file, "ERRORE SNMP HUAWEI-ECC-MIB::") == 1);
	metrics.sensors[1].error[0] = '\0';
	CHECK(log_snmp_errors(&monitor, &metrics, 0) == EXIT_SUCCESS);
	CHECK(count_lines(log_file, "di nuovo disponibile.") == 1);

	CHECK(daemon_log_close(&log) == 0);
}

static void test_cpu_state_logging(void)

{
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	monitor_t monitor = {.log = &log, .cpu_state = CPU_LIMIT_UNKNOWN};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "missing");
	const cpu_limit_thresholds_t thresholds = CPU_LIMIT_TEMPERATURE_THRESHOLDS_INITIALIZER;
	metrics.sensors[0].oid = thresholds.sensor_oid;
	metrics.sensors[0].error[0] = '\0';
	metrics.sensors[0].value = 39.9;

	CHECK(debug_cpu_state(&monitor, NULL) == EXIT_SUCCESS);
	CHECK(update_cpu_state(&monitor, &metrics, "sample-1") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_HIGH);
	CHECK(update_cpu_state(&monitor, &metrics, "sample-2") == EXIT_SUCCESS);
	metrics.sensors[0].value = 37.0;
	CHECK(update_cpu_state(&monitor, &metrics, "sample-3") == EXIT_SUCCESS);
	CHECK(monitor.cpu_state == CPU_LIMIT_NORMAL);

	CHECK(fseek(log_file, 0, SEEK_SET) == 0);
	char line[512];
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "Stato CPU iniziale: sconosciuto") != NULL);
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "Stato CPU aggiornato: limitazione alta; campione: sample-1") != NULL);
	CHECK(fgets(line, sizeof(line), log_file) != NULL);
	CHECK(strstr(line, "Stato CPU aggiornato: normale; campione: sample-3") != NULL);
	CHECK(fgets(line, sizeof(line), log_file) == NULL);
	CHECK(daemon_log_close(&log) == 0);

	daemon_log_t invalid_log = {0};
	monitor.log = &invalid_log;
	CHECK(debug_cpu_state(&monitor, NULL) == EXIT_FAILURE);
}

/* Un evento per Telegram a ogni cambio di stato CPU; nessuno all'avvio in stato normale. */
static void test_cpu_state_events(void)
{
	FILE *events = tmpfile();
	CHECK(events != NULL);
	monitor_t monitor = {.events = events, .cpu_state = CPU_LIMIT_NORMAL,
			     .cgroup_root = "/sys/fs/cgroup", .applied_limit_pct = 100};

	/* Avvio in stato normale e stato invariato: nessun evento. */
	CHECK(write_cpu_state_event(&monitor, "t1", CPU_LIMIT_UNKNOWN, 100) == EXIT_SUCCESS);
	CHECK(write_cpu_state_event(&monitor, "t2", CPU_LIMIT_NORMAL, 100) == EXIT_SUCCESS);

	/* Passaggio a limitazione media e ritorno a normale. */
	monitor.cpu_state = CPU_LIMIT_MEDIUM;
	monitor.applied_limit_pct = 90;
	CHECK(write_cpu_state_event(&monitor, "t3", CPU_LIMIT_NORMAL, 100) == EXIT_SUCCESS);
	monitor.cpu_state = CPU_LIMIT_NORMAL;
	monitor.applied_limit_pct = 100;
	CHECK(write_cpu_state_event(&monitor, "t4", CPU_LIMIT_MEDIUM, 90) == EXIT_SUCCESS);

	/* Avvio direttamente in limitazione: evento scritto. */
	monitor_t started = {.events = events, .cpu_state = CPU_LIMIT_HIGH,
			     .cgroup_root = "/sys/fs/cgroup", .applied_limit_pct = 85};
	CHECK(write_cpu_state_event(&started, "t5", CPU_LIMIT_UNKNOWN, 85) == EXIT_SUCCESS);

	/* Sensore non disponibile: stato diverso, percentuale invariata. */
	monitor.cpu_state = CPU_LIMIT_UNKNOWN;
	CHECK(write_cpu_state_event(&monitor, "t6", CPU_LIMIT_NORMAL, 100) == EXIT_SUCCESS);

	/* Limitazione non attiva. */
	monitor.cgroup_root = NULL;
	monitor.applied_limit_pct = -1;
	monitor.cpu_state = CPU_LIMIT_LIGHT;
	CHECK(write_cpu_state_event(&monitor, "t7", CPU_LIMIT_UNKNOWN, -1) == EXIT_SUCCESS);

	/* Limite non applicato: l'evento lo segnala. */
	monitor.cgroup_root = "/sys/fs/cgroup";
	monitor.cpu_state = CPU_LIMIT_HIGH;
	monitor.applied_limit_pct = 100;
	CHECK(write_cpu_state_event(&monitor, "t8", CPU_LIMIT_LIGHT, 100) == EXIT_SUCCESS);

	CHECK(fseek(events, 0, SEEK_SET) == 0);
	char line[512];
	const char *expected[] = {
		"| STATO CPU | STATO CPU: LIMITAZIONE MEDIA | user.slice al 90% (prima 100%)",
		"| STATO CPU | STATO CPU: NORMALE | user.slice al 100% (prima 90%)",
		"| STATO CPU | STATO CPU: LIMITAZIONE ALTA | user.slice al 85% (invariato)",
		"| STATO CPU | STATO CPU: SCONOSCIUTO | user.slice al 100% (invariato)",
		"| STATO CPU | STATO CPU: LIMITAZIONE LEGGERA | limitazione CPU non attiva",
		"| STATO CPU | STATO CPU: LIMITAZIONE ALTA | "
		"limite CPU al 85% non applicato; user.slice al 100%",
	};
	for (size_t i = 0; i < sizeof(expected) / sizeof(expected[0]); i++) {
		CHECK(fgets(line, sizeof(line), events) != NULL);
		CHECK(strstr(line, expected[i]) != NULL);
	}
	CHECK(fgets(line, sizeof(line), events) == NULL);
	CHECK(fclose(events) == 0);

	/* File eventi non scrivibile: errore. */
	FILE *full = tmpfile();
	CHECK(full != NULL);
	CHECK(freopen("/dev/full", "w", full) == full);
	monitor.events = full;
	monitor.cpu_state = CPU_LIMIT_MEDIUM;
	CHECK(write_cpu_state_event(&monitor, "t9", CPU_LIMIT_HIGH, 85) == EXIT_FAILURE);
	CHECK(fclose(full) == 0);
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

static void test_csv_large_values(void)
{
	FILE *csv = tmpfile();
	CHECK(csv != NULL);
	CHECK(write_decimal_row(csv, "t", "system", "big", 1e300, "x") == 0);
	CHECK(fflush(csv) == 0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	char line[256];
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "1.000000e+300") != NULL);
	CHECK(fclose(csv) == 0);

	FILE *snmp_csv = tmpfile();
	FILE *log_file = tmpfile();
	CHECK(snmp_csv != NULL && log_file != NULL);
	daemon_log_t log = {.file = log_file};
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "Timeout SNMP");
	metrics.sensors[0].error[0] = '\0';
	metrics.sensors[0].value = 1e300;
	CHECK(write_snmp_rows(snmp_csv, "t", &metrics) == 0);
	CHECK(fflush(snmp_csv) == 0);
	CHECK(fseek(snmp_csv, 0, SEEK_SET) == 0);
	CHECK(fgets(line, sizeof(line), snmp_csv) != NULL);
	CHECK(strstr(line, "\"1.000000e+300\",\"") != NULL);
	CHECK(fclose(snmp_csv) == 0);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_log_output_not_directory(void)
{
	char dir[] = "/tmp/fusion-log-out-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);
	char previous[PATH_MAX];
	CHECK(getcwd(previous, sizeof(previous)) != NULL);
	CHECK(chdir(dir) == 0);
	FILE *blocker = fopen("output", "w");
	CHECK(blocker != NULL);
	CHECK(fclose(blocker) == 0);
	daemon_log_t log = {0};
	int opened = daemon_log_open(&log);
	char path[PATH_MAX];
	CHECK(snprintf(path, sizeof(path), "%s/output", dir) > 0);
	CHECK(chdir(previous) == 0);
	CHECK(opened == -1);
	CHECK(unlink(path) == 0);
	CHECK(rmdir(dir) == 0);
}

static void test_snmp_values(void)
{
	set_test_oids();
	netsnmp_pdu *response = snmp_pdu_create(SNMP_MSG_RESPONSE);
	CHECK(response != NULL);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		long value = i == 0 ? -217 : i == 6 ? 30 : i == 14 ? 10 :
			i == 16 ? 114 : i == 18 ? 477 : 234;
		CHECK(snmp_pdu_add_variable(response, sensors[i].value, sensors[i].length,
					    sensors[i].type, &value, sizeof(value)) != NULL);
	}
	fusion_module_metrics_t metrics;
	initialize_metrics(&metrics, "missing");
	decode_response(&metrics, 0, FUSION_SENSOR_COUNT, response->variables);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++)
		CHECK(metrics.sensors[i].error[0] == '\0');
	CHECK(fabs(metrics.sensors[0].value - (-21.7)) < 0.00001);
	CHECK(fabs(metrics.sensors[6].value - 30.0) < 0.00001);
	CHECK(fabs(metrics.sensors[14].value - 1.0) < 0.00001);
	CHECK(strcmp(metrics.sensors[14].unit, "kW") == 0);
	CHECK(fabs(metrics.sensors[16].value - 11.4) < 0.00001);
	CHECK(fabs(metrics.sensors[18].value - 47.7) < 0.00001);
	CHECK(strcmp(metrics.sensors[18].unit, "raw/10") == 0);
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
	decode_response(&metrics, 0, FUSION_SENSOR_COUNT, response->variables);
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
	alarm_counts_t alarms = {.critical = 1, .major = 2, .minor = 3};
	initialize_metrics(&metrics, "Timeout SNMP");
	CHECK(write_cycle_results(csv, "2026-01-02 03:04:05.123", 42, 0.5,
				  &metrics, &alarms) == 0);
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
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"alarms_critical\",\"1\",\"count\"") != NULL);
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"alarms_major\",\"2\",\"count\"") != NULL);
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"alarms_minor\",\"3\",\"count\"") != NULL);
	CHECK(fgets(line, sizeof(line), csv) == NULL);
	CHECK(fclose(csv) == 0);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_alarm_change_logging(void)
{
	FILE *csv = tmpfile();
	FILE *events = tmpfile();
	FILE *log_file = tmpfile();
	CHECK(csv != NULL && events != NULL && log_file != NULL);
	daemon_log_t log = {.file = log_file};
	active_alarm_t previous[] = {
		{.index = 46136, .level = 1, .position = 12, .text = "Old alarm",
		 .time = "2026-01-01 01:02:03"}
	};
	active_alarm_t current[] = {
		{.index = 46160, .level = 2, .position = 4, .text = "Door open",
		 .time = "2026-01-01 02:03:04"}
	};
	char line[512];
	CHECK(record_alarm_changes(csv, events, &log, "2026-01-02 03:04:05.123",
				   previous, 1, current, 1) == 0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"2026-01-02 03:04:05.123\",\"alarm\",\"NUOVO\"") != NULL);
	CHECK(strstr(line, "\"alarm\",\"NUOVO\",\"#46160 | Major | Door open") != NULL);
	CHECK(strstr(line, "rilevato:") == NULL);
	CHECK(strstr(line, "ora ECC800: 2026-01-01 02:03:04") != NULL);
	CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(strstr(line, "\"2026-01-02 03:04:05.123\",\"alarm\",\"RIENTRATO\"") != NULL);
	CHECK(strstr(line, "\"alarm\",\"RIENTRATO\",\"#46136 | Critical | Old alarm") != NULL);
	CHECK(strstr(line, "ora ECC800: 2026-01-01 01:02:03") != NULL);
	CHECK(fgets(line, sizeof(line), csv) == NULL);
	CHECK(fseek(events, 0, SEEK_SET) == 0);
	CHECK(fgets(line, sizeof(line), events) != NULL);
	CHECK(strstr(line, "Inizio ECC800: 2026-01-01 02:03:04") != NULL);
	CHECK(strstr(line, "2026-01-02 03:04:05.123") == NULL);
	CHECK(strstr(line, "NUOVO | Major | #46160 | Door open") != NULL);
	CHECK(fgets(line, sizeof(line), events) != NULL);
	CHECK(strstr(line, "Inizio ECC800: 2026-01-01 01:02:03") != NULL);
	CHECK(strstr(line, "Rientro rilevato: 2026-01-02 03:04:05.123") != NULL);
	CHECK(strstr(line, "RIENTRATO | Critical | #46136 | Old alarm") != NULL);
	CHECK(fgets(line, sizeof(line), events) == NULL);
	alarm_counts_t counts = count_alarm_levels(current, 1);
	CHECK(counts.critical == 0 && counts.major == 1 && counts.minor == 0);
	CHECK(fclose(csv) == 0);
	CHECK(fclose(events) == 0);
	CHECK(daemon_log_close(&log) == 0);
}

static void test_existing_alarms_keep_individual_times(void)
{
	FILE *csv = tmpfile();
	FILE *events = tmpfile();
	FILE *log_file = tmpfile();
	CHECK(csv != NULL && events != NULL && log_file != NULL);
	daemon_log_t log = {.file = log_file};
	active_alarm_t alarms[] = {
		{.index = 1, .level = 2, .text = "One", .time = "2026-11-25 17:51:15"},
		{.index = 2, .level = 2, .text = "Two", .time = "2026-11-25 23:21:09"},
		{.index = 3, .level = 3, .text = "Three", .time = "2026-11-26 15:43:14"},
		{.index = 4, .level = 3, .text = "No time"}
	};
	CHECK(record_alarm_changes(csv, events, &log, "2026-11-30 16:00:00",
				   NULL, 0, alarms, 4) == 0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	const char *expected[] = {
		"ora ECC800: 2026-11-25 17:51:15",
		"ora ECC800: 2026-11-25 23:21:09",
		"ora ECC800: 2026-11-26 15:43:14",
		"ora ECC800: non disponibile"
	};
	char line[512];
	for (size_t i = 0; i < 4; i++) {
		CHECK(fgets(line, sizeof(line), csv) != NULL);
		/* Colonna timestamp = rilevamento; ora ECC800 nella descrizione. */
		CHECK(strstr(line, "\"2026-11-30 16:00:00\",\"alarm\",\"NUOVO\"") != NULL);
		CHECK(strstr(line, expected[i]) != NULL);
	}
	CHECK(strstr(line, "ora ECC800: non disponibile") != NULL);
	CHECK(fclose(csv) == 0);
	CHECK(fclose(events) == 0);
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
	char *valid[] = {"fusionmoduled", "-H", "localhost",
			 "-i", "2", "-d", "3", "-h", NULL};
	optind = 0;
	CHECK(fusionmodule_program_main(8, valid) == EXIT_SUCCESS);
	char *invalid[] = {"fusionmoduled", "-i", "2", "-d", "0", NULL};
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
	CHECK(strstr(text, "Uso: fusionmoduled") != NULL);
	CHECK(strstr(text, "Durata non valida: 0") != NULL);
	CHECK(fclose(output) == 0);
}

static void test_advance_deadline(void)
{
	struct timespec deadline = {.tv_sec = 100};
	struct timespec now = {.tv_sec = 101};
	unsigned long skipped = 99;
	CHECK(advance_deadline(&deadline, 2, &now, &skipped) == 0);
	CHECK(deadline.tv_sec == 102);
	CHECK(skipped == 0);

	deadline.tv_sec = 100;
	now.tv_sec = 105;
	CHECK(advance_deadline(&deadline, 2, &now, &skipped) == 0);
	CHECK(deadline.tv_sec == 104);
	CHECK(skipped == 1);

	deadline.tv_sec = 100;
	now.tv_sec = 106;
	CHECK(advance_deadline(&deadline, 2, &now, NULL) == 0);
	CHECK(deadline.tv_sec == 106);
}

/* All'avvio i percorsi mostrati sono assoluti anche quando i file sono aperti
 * con un percorso relativo alla cartella di lavoro. */
static void test_print_output_paths(void)
{
	char dir[] = "/tmp/fusionmodule-cwd-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);
	char *saved_cwd = getcwd(NULL, 0);
	CHECK(saved_cwd != NULL);
	CHECK(chdir(dir) == 0);

	daemon_log_t log = {.filepath = "output/prova.log"};
	program_options_t options = {.csv_path = NULL};
	char csv_path[sizeof(log.filepath)];
	const char *selected_csv = select_csv_path(&options, &log, csv_path,
						   sizeof(csv_path));
	CHECK(selected_csv != NULL);
	char events_path[PATH_SIZE];
	CHECK(build_events_path(selected_csv, events_path,
				sizeof(events_path)) == 0);

	FILE *output = tmpfile();
	CHECK(output != NULL);
	int stdout_fd = dup(STDOUT_FILENO);
	CHECK(stdout_fd >= 0);
	CHECK(fflush(stdout) == 0);
	CHECK(dup2(fileno(output), STDOUT_FILENO) >= 0);
	print_output_paths(selected_csv, &log, events_path);
	/* Un percorso gia' assoluto viene mostrato senza modifiche. */
	daemon_log_t absolute_log = {.filepath = "/tmp/assoluto.log"};
	print_output_paths("/tmp/assoluto.csv", &absolute_log,
			   "/tmp/assoluto.alarms.log");
	CHECK(fflush(stdout) == 0);
	CHECK(dup2(stdout_fd, STDOUT_FILENO) >= 0);
	CHECK(close(stdout_fd) == 0);

	CHECK(chdir(saved_cwd) == 0);
	free(saved_cwd);
	CHECK(rmdir(dir) == 0);

	const char *labels[] = {"Eventi allarmi: ", "CSV: ", "Log: "};
	const char *relative[] = {"output/prova.alarms.log", "output/prova.csv",
				  "output/prova.log"};
	const char *absolute[] = {"/tmp/assoluto.alarms.log",
				  "/tmp/assoluto.csv", "/tmp/assoluto.log"};
	char expected[PATH_SIZE];
	char line[PATH_SIZE];
	CHECK(fseek(output, 0, SEEK_SET) == 0);
	for (size_t i = 0; i < 3; i++) {
		CHECK(snprintf(expected, sizeof(expected), "%s%s/%s\n",
			       labels[i], dir, relative[i]) > 0);
		CHECK(fgets(line, sizeof(line), output) != NULL);
		CHECK(strcmp(line, expected) == 0);
	}
	for (size_t i = 0; i < 3; i++) {
		CHECK(snprintf(expected, sizeof(expected), "%s%s\n",
			       labels[i], absolute[i]) > 0);
		CHECK(fgets(line, sizeof(line), output) != NULL);
		CHECK(strcmp(line, expected) == 0);
	}
	CHECK(fgets(line, sizeof(line), output) == NULL);
	CHECK(fclose(output) == 0);
}

/* Riproduce i passi di main fino all'avvio SNMP, poi libera le risorse. */
static int run_startup_for_test(daemon_log_t *log, const char *csv_path,
				const char *mib_dir)
{
	daemon_resources_t resources = {.log = log};
	program_options_t options = {
		.ecc_host = "localhost",
		.snmp_user = "testuser",
		.snmp_sec_level = "noAuthNoPriv",
		.snmp_auth_proto = NULL,
		.snmp_auth_pass = NULL,
		.snmp_priv_proto = NULL,
		.snmp_priv_pass = NULL,
		.mib_dir = mib_dir,
	};
	int status = open_csv_file(&resources, csv_path);
	if (status == EXIT_SUCCESS)
		status = write_csv_header(resources.csv);
	if (status == EXIT_SUCCESS)
		status = log_startup(log, options.ecc_host, csv_path);
	if (status == EXIT_SUCCESS)
		status = start_snmp_session(&resources, &options);
	return release_resources(&resources, status);
}

/* Esegue preparazione, ciclo di campionamento e log di arresto. */
static int run_monitor_for_test(FILE *csv, daemon_log_t *log,
				unsigned int interval, unsigned int duration)
{
	monitor_t monitor = {
		.csv = csv, .log = log, .interval = interval, .duration = duration,
	};
	int status = prepare_monitor(&monitor);
	if (status != EXIT_SUCCESS)
		return status;
	status = run_sampling_loop(&monitor);
	return log_stop_reason(log, status);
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
	CHECK(run_startup_for_test(&log, path, "/dev/null/MIB")
	      == EXIT_FAILURE);

	existing = fopen(path, "r");
	CHECK(existing != NULL);
	char line[256];
	CHECK(fgets(line, sizeof(line), existing) != NULL);
	/* Il CSV esistente viene sovrascritto: resta solo la nuova intestazione. */
	CHECK(strcmp(line, "\"timestamp\",\"origine\",\"metrica\",\"valore\",\"unita\",\"errore\"\n") == 0);
	CHECK(fgets(line, sizeof(line), existing) == NULL);
	CHECK(fclose(existing) == 0);
	CHECK(unlink(path) == 0);

	CHECK(run_startup_for_test(&log, path, "/dev/null/MIB")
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

static void test_coordinated_shutdown(void)
{
	char path[] = "/tmp/fusionmodule-shutdown-XXXXXX";
	int file_fd = mkstemp(path);
	CHECK(file_fd >= 0);
	FILE *csv = fdopen(file_fd, "w");
	CHECK(csv != NULL);
	CHECK(fputs("campione finale\n", csv) != EOF);
	FILE *log_file = tmpfile();
	CHECK(log_file != NULL);
	daemon_log_t log = {.file = log_file};
	int control[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
	pid_t child = fork();
	CHECK(child >= 0);
	if (child == 0) {
		close(control[0]);
		alarm(10);
		char reason;
		CHECK(recv(control[1], &reason, 1, 0) == 1);
		CHECK(reason == TELEGRAM_STOP_USER);
		FILE *reader = fopen(path, "r");
		CHECK(reader != NULL);
		char line[64];
		CHECK(fgets(line, sizeof(line), reader) != NULL);
		CHECK(strcmp(line, "campione finale\n") == 0);
		CHECK(fclose(reader) == 0);
		sleep(3);
		CHECK(close(control[1]) == 0);
		_exit(0);
	}
	CHECK(close(control[1]) == 0);
	daemon_resources_t resources = {
		.log = &log, .csv = csv, .telegram_monitor_pid = child,
		.telegram_control_fd = control[0]
	};
	struct timespec start, end;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
	stopping = SIGINT;
	CHECK(finish_program(&resources, EXIT_SUCCESS) == EXIT_SUCCESS);
	stopping = 0;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
	CHECK(seconds_between(&start, &end) >= 3);
	CHECK(unlink(path) == 0);
}

static void test_telegram_shutdown_failure(void)
{
	const int statuses[] = {EXIT_SUCCESS, EXIT_FAILURE};
	const char reasons[] = {TELEGRAM_STOP_COMPLETE, TELEGRAM_STOP_ERROR};
	for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
		int control[2];
		CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
		pid_t child = fork();
		CHECK(child >= 0);
		if (child == 0) {
			close(control[0]);
			char reason;
			CHECK(recv(control[1], &reason, 1, 0) == 1);
			CHECK(reason == reasons[i]);
			CHECK(close(control[1]) == 0);
			_exit(1);
		}
		CHECK(close(control[1]) == 0);
		daemon_resources_t resources = {
			.telegram_monitor_pid = child, .telegram_control_fd = control[0]
		};
		CHECK(stop_telegram_monitor(&resources, statuses[i]) == EXIT_FAILURE);
	}
}

static void test_telegram_already_stopped(void)
{
	const int child_codes[] = {0, 1};
	const int expected[] = {EXIT_SUCCESS, EXIT_FAILURE};
	for (size_t i = 0; i < sizeof(child_codes) / sizeof(child_codes[0]); i++) {
		int control[2];
		CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, control) == 0);
		pid_t child = fork();
		CHECK(child >= 0);
		if (child == 0) {
			close(control[0]);
			close(control[1]);
			_exit(child_codes[i]);
		}
		CHECK(close(control[1]) == 0);
		/* Attende la chiusura del lato del figlio senza dipendere da un'attesa a tempo. */
		struct pollfd peer = {.fd = control[0], .events = 0};
		CHECK(poll(&peer, 1, 10000) == 1);
		CHECK((peer.revents & POLLHUP) != 0);
		daemon_resources_t resources = {
			.telegram_monitor_pid = child, .telegram_control_fd = control[0]
		};
		CHECK(stop_telegram_monitor(&resources, EXIT_SUCCESS) == expected[i]);
	}
}

static void test_snmp_priv_protocols(void)
{
	const char *protocols[] = {"AES-192", "AES-256"};
	oid *expected_oids[] = {usmAES192PrivProtocol, usmAES256PrivProtocol};
	size_t expected_lengths[] = {
		sizeof(usmAES192PrivProtocol) / sizeof(oid),
		sizeof(usmAES256PrivProtocol) / sizeof(oid)
	};

	for (size_t i = 0; i < sizeof(protocols) / sizeof(protocols[0]); i++) {
		size_t oid_len = 0;
		oid *protocol_oid = get_priv_proto_oid(protocols[i], &oid_len);
		const netsnmp_priv_alg_info *algorithm =
			sc_get_priv_alg_byoid(protocol_oid, oid_len);
		const netsnmp_priv_alg_info *expected =
			sc_get_priv_alg_byoid(expected_oids[i], expected_lengths[i]);
		CHECK(expected != NULL);
		CHECK(algorithm == expected);
	}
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
		int n = snprintf(mib, sizeof(mib), "%s/%s", home, ECC_DEFAULT_MIB_SUBDIR);
		CHECK(n >= 0 && (size_t)n < sizeof(mib));
		mib_dir = mib;
	}
	snmp_config_t config = {
		.host = host,
		.user = "testuser",
		.sec_level = "noAuthNoPriv",
		.mib_dirs = mib_dir,
		.timeout_seconds = ECC_SNMP_DEFAULT_TIMEOUT_SECONDS,
		.retries = ECC_SNMP_DEFAULT_RETRIES,
	};
	CHECK(snmp_client_init(&config) == 0);
	mock_alarm_walk = 1;
	mock_alarm_step = 0;
	active_alarm_t alarms[SNMP_MAX_ACTIVE_ALARMS];
	size_t count = 0;
	char alarm_error[SNMP_METRIC_ERROR_SIZE];
	int alarm_status = snmp_client_read_alarms(alarms, SNMP_MAX_ACTIVE_ALARMS,
						   &count, alarm_error,
						   sizeof(alarm_error));
	if (alarm_status != 0)
		fprintf(stderr, "Lettura allarmi simulati fallita: %s (passo %zu)\n",
			alarm_error, mock_alarm_step);
	CHECK(alarm_status == 0);
	CHECK(mock_alarm_step == 7 && count == 3);
	CHECK(alarms[0].index == 46136 && alarms[0].level == 3 &&
	      alarms[0].position == 0 &&
	      strcmp(alarms[0].text, "Abnormal bypass voltage(ID:0010-1)") == 0 &&
	      strcmp(alarms[0].time, "2026-11-25 10:53:15") == 0);
	CHECK(alarms[1].index == 46160 && alarms[1].level == 2 &&
	      alarms[1].position == 1 && strcmp(alarms[1].text, "Illegal open door") == 0);
	CHECK(alarms[2].index == 46166 && alarms[2].level == 2 &&
	      strcmp(alarms[2].time, "2026-11-26 08:45:14") == 0);
	mock_alarm_walk = 1;
	mock_alarm_step = 0;
	setenv("ECC_CLOCK_OFFSET_SECONDS", "0", 1);
	CHECK(snmp_client_read_alarms(alarms, SNMP_MAX_ACTIVE_ALARMS, &count,
				      alarm_error, sizeof(alarm_error)) == 0);
	CHECK(strcmp(alarms[0].time, "2026-11-25 17:51:15") == 0);
	unsetenv("ECC_CLOCK_OFFSET_SECONDS");
	mock_alarm_walk = 2;
	mock_alarm_step = 0;
	CHECK(snmp_client_read_alarms(alarms, SNMP_MAX_ACTIVE_ALARMS, &count,
				      alarm_error, sizeof(alarm_error)) == 0);
	CHECK(mock_alarm_step == 1 && count == 0);
	mock_alarm_walk = 0;
	fusion_module_metrics_t metrics;
	CHECK(snmp_client_read_metrics(&metrics) == -1);
	for (size_t i = 0; i < FUSION_SENSOR_COUNT; i++) {
		int is_expected = strcmp(metrics.sensors[i].error, "Timeout SNMP") == 0 ||
			strcmp(metrics.sensors[i].error, "Errore comunicazione SNMP") == 0;
		if (!is_expected) {
			fprintf(stderr, "Sensor %zu: got '%s'\n", i, metrics.sensors[i].error);
		}
		CHECK(is_expected);
	}

	FILE *csv = tmpfile();
	FILE *log_file = tmpfile();
	CHECK(csv != NULL && log_file != NULL);
	daemon_log_t log = {.file = log_file};
	struct timespec start, end;
	CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
	CHECK(run_monitor_for_test(csv, &log, 1, 1) == EXIT_SUCCESS);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
	CHECK(seconds_between(&start, &end) >= 1.0);
	CHECK(fseek(csv, 0, SEEK_SET) == 0);
	char line[1024];
	for (size_t i = 0; i < FUSION_SENSOR_COUNT + 2 + 3; i++)
		CHECK(fgets(line, sizeof(line), csv) != NULL);
	CHECK(fgets(line, sizeof(line), csv) == NULL);
	CHECK(fclose(csv) == 0);

	csv = tmpfile();
	CHECK(csv != NULL);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
	CHECK(run_monitor_for_test(csv, &log, 2, 1) == EXIT_SUCCESS);
	CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
	CHECK(seconds_between(&start, &end) >= 1.0);
	CHECK(fseek(csv, 0, SEEK_END) == 0);
	CHECK(ftell(csv) == 0);
	CHECK(fclose(csv) == 0);
	CHECK(daemon_log_close(&log) == 0);
	snmp_client_close();
	CHECK(close(sink) == 0);
}

static options_result_t parse_test_args(program_options_t *options, int argc,
					char *argv[])
{
	return parse_options(argc, argv, options);
}

static void test_non_negative_int(void)
{
	unsigned int value = 99;
	CHECK(parse_non_negative_int("0", UINT_MAX, &value) == 0);
	CHECK(value == 0);
	CHECK(parse_non_negative_int("7", UINT_MAX, &value) == 0);
	CHECK(value == 7);
	CHECK(parse_non_negative_int("-1", UINT_MAX, &value) == -1);
	CHECK(parse_non_negative_int("x", UINT_MAX, &value) == -1);
	CHECK(parse_non_negative_int("5", 4, &value) == -1);
}

static void test_cli_options(void)
{
	program_options_t options = {0};
	char *unknown[] = {"fusionmoduled", "-c", "x"};
	CHECK(parse_test_args(&options, 3, unknown) == OPTIONS_INVALID);

	char *bad_interval[] = {"fusionmoduled", "-i", "0"};
	CHECK(parse_test_args(&options, 3, bad_interval) == OPTIONS_INVALID);
	char *text_interval[] = {"fusionmoduled", "-i", "abc"};
	CHECK(parse_test_args(&options, 3, text_interval) == OPTIONS_INVALID);

	memset(&options, 0, sizeof(options));
	char *good_timing[] = {"fusionmoduled", "-i", "5", "-d", "60",
			       "-T", "3", "-r", "0"};
	CHECK(parse_test_args(&options, 9, good_timing) == OPTIONS_OK);
	CHECK(options.interval == 5);
	CHECK(options.duration == 60);
	CHECK(options.snmp_timeout_seconds == 3);
	CHECK(options.snmp_retries == 0);

	memset(&options, 0, sizeof(options));
	char *cpu_sensor[] = {"fusionmoduled", "--cpu-sensor",
			      "HUAWEI-ECC-MIB::hwTempHumTempSensor.4124"};
	CHECK(parse_test_args(&options, 3, cpu_sensor) == OPTIONS_OK);
	CHECK(strcmp(options.cpu_limit_sensor,
		     "HUAWEI-ECC-MIB::hwTempHumTempSensor.4124") == 0);

	memset(&options, 0, sizeof(options));
	char *bad_timeout[] = {"fusionmoduled", "-T", "0"};
	CHECK(parse_test_args(&options, 3, bad_timeout) == OPTIONS_INVALID);
	char *bad_retries[] = {"fusionmoduled", "-r", "-1"};
	CHECK(parse_test_args(&options, 3, bad_retries) == OPTIONS_INVALID);

	memset(&options, 0, sizeof(options));
	char *telegram[] = {"fusionmoduled", "-t", "--check"};
	CHECK(parse_test_args(&options, 3, telegram) == OPTIONS_OK);
	CHECK(options.enable_telegram_monitor == 1);
	CHECK(options.check_only == 1);

	memset(&options, 0, sizeof(options));
	char *positional[] = {"fusionmoduled", "-u", "utente", "192.0.2.10"};
	CHECK(parse_test_args(&options, 4, positional) == OPTIONS_OK);
	CHECK(strcmp(options.ecc_host, "192.0.2.10") == 0);
	CHECK(strcmp(options.snmp_user, "utente") == 0);

	memset(&options, 0, sizeof(options));
	char *two_positional[] = {"fusionmoduled", "a", "b"};
	CHECK(parse_test_args(&options, 3, two_positional) == OPTIONS_INVALID);
	char *host_and_positional[] = {"fusionmoduled", "-H", "a", "b"};
	CHECK(parse_test_args(&options, 4, host_and_positional) == OPTIONS_INVALID);

	memset(&options, 0, sizeof(options));
	options.ecc_host = "da-variabile";
	char *flag_over_env[] = {"fusionmoduled", "-H", "da-flag"};
	CHECK(parse_test_args(&options, 3, flag_over_env) == OPTIONS_OK);
	CHECK(strcmp(options.ecc_host, "da-flag") == 0);

	memset(&options, 0, sizeof(options));
	char *help[] = {"fusionmoduled", "-h"};
	CHECK(parse_test_args(&options, 2, help) == OPTIONS_HELP_SHOWN);
	char *version[] = {"fusionmoduled", "-V"};
	CHECK(parse_test_args(&options, 2, version) == OPTIONS_VERSION_SHOWN);

	memset(&options, 0, sizeof(options));
	char *flags[] = {"fusionmoduled", "-u", "u", "-l", "authPriv",
			 "-a", "SHA", "-A", "passauth", "-x", "AES", "-X", "passpriv",
			 "-E", "0102", "-m", "ALL", "-M", "/tmp"};
	CHECK(parse_test_args(&options, 19, flags) == OPTIONS_OK);
	CHECK(strcmp(options.snmp_sec_level, "authPriv") == 0);
	CHECK(strcmp(options.snmp_auth_pass, "passauth") == 0);
	CHECK(strcmp(options.snmp_priv_pass, "passpriv") == 0);
	CHECK(strcmp(options.snmp_context_engine_id, "0102") == 0);
	CHECK(strcmp(options.mib_modules, "ALL") == 0);
	CHECK(strcmp(options.mib_dir, "/tmp") == 0);
}

static void test_required_options(void)
{
	program_options_t options = {0};
	options.ecc_host = "192.0.2.10";
	options.snmp_user = "utente";
	options.snmp_sec_level = "noAuthNoPriv";
	CHECK(check_required_options(&options) == 0);

	options.snmp_sec_level = "livelloinesistente";
	CHECK(check_required_options(&options) == -1);

	options.snmp_sec_level = "authPriv";
	options.snmp_auth_proto = "SHA";
	options.snmp_auth_pass = "password1";
	options.snmp_priv_proto = "AES";
	CHECK(check_required_options(&options) == -1);
	options.snmp_priv_pass = "password2";
	CHECK(check_required_options(&options) == 0);

	options.cpu_limit_sensor = CPU_LIMIT_TEMPERATURE_SENSOR_OID;
	CHECK(check_required_options(&options) == 0);
	options.cpu_limit_sensor = "HUAWEI-ECC-MIB::sensore.inesistente";
	CHECK(check_required_options(&options) == -1);
}

static void test_csv_overwrite(void)
{
	const char *path = "/tmp/fusionmodule_test_overwrite.csv";
	FILE *old = fopen(path, "w");
	CHECK(old != NULL);
	CHECK(fputs("vecchio contenuto\n", old) >= 0);
	CHECK(fclose(old) == 0);

	daemon_resources_t resources = {0};
	CHECK(open_csv_file(&resources, path) == EXIT_SUCCESS);
	CHECK(fputs("nuovo\n", resources.csv) >= 0);
	CHECK(fclose(resources.csv) == 0);

	FILE *check = fopen(path, "r");
	CHECK(check != NULL);
	char line[64] = {0};
	CHECK(fgets(line, sizeof(line), check) != NULL);
	CHECK(fclose(check) == 0);
	CHECK(strcmp(line, "nuovo\n") == 0);
	remove(path);
}

#include "test_process_scan.inc"
#include "test_cgroup_limit.inc"

int main(void)
{
	test_cpu_limit_state();
	test_cpu_state_logging();
	test_cpu_state_events();
	test_missing_sensor_policy();
	test_cpu_sensor_selection();
	test_snmp_failure_alert();
	test_snmp_reader_lifecycle();
	test_snmp_stale_snapshot();
	test_snmp_error_logging();
	test_parse_seconds();
	test_csv_escaping();
	test_csv_large_values();
	test_log_output_not_directory();
	test_snmp_values();
	test_snmp_invalid_values();
	test_system_metrics();
	test_csv_output();
	test_alarm_change_logging();
	test_existing_alarms_keep_individual_times();
	test_report_error();
	test_command_options();
	test_advance_deadline();
	test_print_output_paths();
	test_monitor_setup_errors();
	test_coordinated_shutdown();
	test_telegram_shutdown_failure();
	test_telegram_already_stopped();
	test_snmp_priv_protocols();
	test_snmp_timeout();
	test_non_negative_int();
	test_cli_options();
	test_required_options();
	test_csv_overwrite();
	test_process_scan_module();
	test_cgroup_limit_module();
	puts("Tutti i test fusionmodule sono stati superati.");
	return EXIT_SUCCESS;
}
