CC = gcc
CFLAGS ?= -std=gnu99 -Wall -Wextra -O2
CPPFLAGS += -Iinclude
BUILD_DIR = build
DAEMON_TARGET = $(BUILD_DIR)/fusionmodule-daemon
FUSION_TEST_TARGET = $(BUILD_DIR)/test-fusionmodule
TELEGRAM_TARGET = $(BUILD_DIR)/telegram-dashboard
TELEGRAM_TEST_TARGET = $(BUILD_DIR)/test-telegram-dashboard
NETSNMP_CFLAGS = $(shell net-snmp-config --cflags)
NETSNMP_LIBS = $(shell net-snmp-config --libs)

.PHONY: all clean test fusionmodule-daemon telegram-dashboard test-telegram-dashboard

all: $(DAEMON_TARGET) $(TELEGRAM_TARGET)

fusionmodule-daemon: $(DAEMON_TARGET)

telegram-dashboard: $(TELEGRAM_TARGET)

test-telegram-dashboard: $(TELEGRAM_TEST_TARGET)
	./$(TELEGRAM_TEST_TARGET)

test: $(FUSION_TEST_TARGET)
	./$(FUSION_TEST_TARGET)

$(BUILD_DIR):
	mkdir -p $@

$(DAEMON_TARGET): src/fusionmodule_daemon.c src/cli.c src/metrics.c src/daemon_log.c src/snmp_metrics.c src/snmp_oid.c include/cli.h include/metrics.h include/daemon_log.h include/snmp_metrics.h include/snmp_oid.h include/fusion_sensors.h include/fusion_thresholds.h include/telegram_control.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(NETSNMP_CFLAGS) $(LDFLAGS) \
		-o $@ src/fusionmodule_daemon.c src/cli.c src/metrics.c src/daemon_log.c src/snmp_metrics.c src/snmp_oid.c $(LDLIBS) $(NETSNMP_LIBS)

$(FUSION_TEST_TARGET): tests/test_fusionmodule.c src/fusionmodule_daemon.c src/cli.c src/snmp_metrics.c src/metrics.c src/daemon_log.c src/snmp_oid.c include/cli.h include/metrics.h include/daemon_log.h include/snmp_metrics.h include/snmp_oid.h include/fusion_sensors.h include/fusion_thresholds.h include/telegram_control.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(NETSNMP_CFLAGS) $(LDFLAGS) \
		-o $@ tests/test_fusionmodule.c src/cli.c src/metrics.c src/daemon_log.c src/snmp_oid.c $(LDLIBS) $(NETSNMP_LIBS)

$(TELEGRAM_TARGET): src/telegram_dashboard.c include/fusion_sensors.h include/telegram_control.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ src/telegram_dashboard.c $(LDLIBS) -lcurl -ljson-c

$(TELEGRAM_TEST_TARGET): tests/test_telegram_dashboard.c src/telegram_dashboard.c include/fusion_sensors.h include/telegram_control.h | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $(LDFLAGS) -o $@ tests/test_telegram_dashboard.c $(LDLIBS) -lcurl -ljson-c

clean:
	rm -f $(DAEMON_TARGET) $(FUSION_TEST_TARGET) $(TELEGRAM_TARGET) $(TELEGRAM_TEST_TARGET)

