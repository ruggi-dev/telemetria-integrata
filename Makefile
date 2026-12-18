# Telemetria integrata: fusionmoduled e telegram-dashboard.
# Variabili sovrascrivibili da riga di comando, es.: make CFLAGS='-O0 -g'

CC       ?= gcc
PKG_CONFIG ?= pkg-config

# Opzioni di compilazione del daemon.
WARNINGS  = -Wall -Wextra -Wformat -Werror=format-security
HARDENING = -fstack-protector-strong -fstack-clash-protection -fcf-protection
CFLAGS   ?= -O2 -g
CPPFLAGS ?= -D_FORTIFY_SOURCE=3
LDFLAGS  ?= -Wl,-z,relro -Wl,-z,now

# Opzioni fisse del progetto (non sovrascritte da CFLAGS/CPPFLAGS esterni).
ALL_CFLAGS   = -std=gnu99 -pthread $(WARNINGS) $(HARDENING) $(CFLAGS)
ALL_CPPFLAGS = -Iinclude -D_GNU_SOURCE -MMD -MP $(CPPFLAGS)

# Librerie esterne tramite pkg-config.
NETSNMP_CFLAGS   := $(shell $(PKG_CONFIG) --cflags netsnmp)
NETSNMP_LIBS     := $(shell $(PKG_CONFIG) --libs netsnmp) -lssl -lcrypto -lm

BUILD_DIR = build
OBJ_DIR   = $(BUILD_DIR)/obj

DAEMON_TARGET        = $(BUILD_DIR)/fusionmoduled
FUSION_TEST_TARGET   = $(BUILD_DIR)/test-fusionmodule

# Moduli del daemon, condivisi con il test.
MODULE_SRCS = src/signals.c src/time_utils.c src/alarms.c src/csv_writer.c \
              src/cpu_throttle.c src/sampling.c src/options.c src/startup.c \
              src/telegram_launcher.c src/snmp_reader.c \
              src/process_scan.c src/cgroup_limit.c
COMMON_SRCS = src/cli.c src/metrics.c src/daemon_log.c src/snmp_oid.c
LIB_OBJS    = $(patsubst src/%.c,$(OBJ_DIR)/%.o,$(MODULE_SRCS) $(COMMON_SRCS))

DAEMON_OBJS        = $(OBJ_DIR)/fusionmoduled.o $(OBJ_DIR)/snmp_metrics.o $(LIB_OBJS)
# Il test include fusionmoduled.c e snmp_metrics.c (main rinominato, mock SNMP).
FUSION_TEST_OBJS   = $(OBJ_DIR)/test_fusionmodule.o $(LIB_OBJS)

ALL_OBJS = $(DAEMON_OBJS) $(FUSION_TEST_OBJS)

.PHONY: all clean install uninstall test check fusionmoduled test-python python-dashboard

# La dashboard Telegram è in Python (python/): qui si compila solo il daemon.
all: $(DAEMON_TARGET)

fusionmoduled: $(DAEMON_TARGET)
python-dashboard:
	@test -x python/telegram-dashboard || chmod +x python/telegram-dashboard

test: $(FUSION_TEST_TARGET)
	./$(FUSION_TEST_TARGET)

# Dashboard Telegram in Python: unittest con server HTTP locale, senza rete reale.
PYTHON ?= python3
test-python: python-dashboard
	cd python && $(PYTHON) -m unittest discover -s tests -v

# Convenzione GNU: "make check" esegue tutti i test.
check: test test-python

# --- Link ---------------------------------------------------------------

$(DAEMON_TARGET): $(DAEMON_OBJS)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS) $(NETSNMP_LIBS)

$(FUSION_TEST_TARGET): $(FUSION_TEST_OBJS)
	$(CC) $(ALL_CFLAGS) $(LDFLAGS) -o $@ $^ $(LDLIBS) $(NETSNMP_LIBS)

# --- Compilazione -------------------------------------------------------

$(OBJ_DIR)/%.o: src/%.c | $(OBJ_DIR)
	$(CC) $(ALL_CPPFLAGS) $(NETSNMP_CFLAGS) $(ALL_CFLAGS) -c -o $@ $<

$(OBJ_DIR)/%.o: tests/%.c | $(OBJ_DIR)
	$(CC) $(ALL_CPPFLAGS) $(NETSNMP_CFLAGS) $(ALL_CFLAGS) -c -o $@ $<

$(OBJ_DIR):
	mkdir -p $@

# --- Installazione (richiede root) --------------------------------------

PREFIX     ?= /usr/local
SYSCONFDIR ?= /etc/telemetria
UNITDIR    ?= /etc/systemd/system
MIB_SRC    ?= $(HOME)/MIB

install: all python-dashboard
	install -d $(DESTDIR)$(PREFIX)/bin $(DESTDIR)$(PREFIX)/lib/telemetry-dashboard \
		$(DESTDIR)$(SYSCONFDIR) $(DESTDIR)$(UNITDIR)
	install -m 755 $(DAEMON_TARGET) $(DESTDIR)$(PREFIX)/bin/
	# La dashboard Telegram è in Python: si installa lo script e il suo pacchetto.
	install -m 755 python/telegram-dashboard $(DESTDIR)$(PREFIX)/bin/telegram-dashboard
	cp -r python/telemetry_dashboard $(DESTDIR)$(PREFIX)/lib/telemetry-dashboard/
	install -m 644 packaging/systemd/telemetria-protected.slice $(DESTDIR)$(UNITDIR)/
	install -m 644 packaging/systemd/fusionmoduled.service $(DESTDIR)$(UNITDIR)/
	test -e $(DESTDIR)$(SYSCONFDIR)/whitelist.conf || \
		install -m 644 packaging/telemetria/whitelist.conf $(DESTDIR)$(SYSCONFDIR)/whitelist.conf
	test -e $(DESTDIR)$(SYSCONFDIR)/env || \
		install -m 600 packaging/telemetria/env.example $(DESTDIR)$(SYSCONFDIR)/env
	if [ -d "$(MIB_SRC)" ]; then \
		install -d $(DESTDIR)$(PREFIX)/share/telemetria/mib && \
		cp -r "$(MIB_SRC)"/. $(DESTDIR)$(PREFIX)/share/telemetria/mib/; fi

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/fusionmoduled $(DESTDIR)$(PREFIX)/bin/telegram-dashboard
	rm -rf $(DESTDIR)$(PREFIX)/lib/telemetry-dashboard
	rm -f $(DESTDIR)$(UNITDIR)/telemetria-protected.slice $(DESTDIR)$(UNITDIR)/fusionmoduled.service

clean:
	rm -rf $(BUILD_DIR)

# Dipendenze dagli header generate da -MMD.
-include $(ALL_OBJS:.o=.d)
