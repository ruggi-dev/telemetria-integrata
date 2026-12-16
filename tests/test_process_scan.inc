/* Test del modulo process_scan, incluso da test_fusionmodule.c. */
#include <sys/stat.h>

static void write_test_file(const char *path, const char *text)
{
	FILE *file = fopen(path, "w");
	CHECK(file != NULL);
	CHECK(fputs(text, file) >= 0);
	CHECK(fclose(file) == 0);
}

/* Cancella la cartella di prova creata con mkdtemp e il suo contenuto. */
static void remove_test_dir(const char *path)
{
	char command[PATH_MAX + 16];
	snprintf(command, sizeof(command), "rm -rf '%s'", path);
	CHECK(system(command) == 0);
	CHECK(access(path, F_OK) != 0);
}

/* Crea /proc/<pid> finto con stat, exe (link simbolico) e cgroup. */
static void make_fake_process(const char *root, int pid, int ppid, unsigned int flags,
			      const char *comm, const char *exe, const char *cgroup)
{
	char path[PATH_MAX];
	char text[512];
	snprintf(path, sizeof(path), "%s/%d", root, pid);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/%d/stat", root, pid);
	snprintf(text, sizeof(text), "%d (%s) S %d %d %d 0 -1 %u 0 0 0\n",
		 pid, comm, ppid, pid, pid, flags);
	write_test_file(path, text);
	if (exe != NULL) {
		snprintf(path, sizeof(path), "%s/%d/exe", root, pid);
		CHECK(symlink(exe, path) == 0);
	}
	snprintf(path, sizeof(path), "%s/%d/cgroup", root, pid);
	snprintf(text, sizeof(text), "0::%s\n", cgroup);
	write_test_file(path, text);
}

static void test_whitelist_parse_line(void)
{
	whitelist_rule_t rule;
	CHECK(whitelist_parse_line("unit dbus.service\n", &rule) == 1);
	CHECK(rule.kind == WHITELIST_UNIT && rule.inherit == 1);
	CHECK(strcmp(rule.value, "dbus.service") == 0);
	CHECK(whitelist_parse_line("unit dbus.service inherit yes", &rule) == 1);
	CHECK(rule.inherit == 1);
	CHECK(whitelist_parse_line("exe /usr/bin/x inherit no # commento", &rule) == 1);
	CHECK(rule.kind == WHITELIST_EXE && rule.inherit == 0);
	CHECK(whitelist_parse_line("   # solo commento", &rule) == 0);
	CHECK(whitelist_parse_line("\n", &rule) == 0);
	CHECK(whitelist_parse_line("exe relativo", &rule) == -1);
	CHECK(whitelist_parse_line("unit /system.slice/x.service", &rule) == -1);
	CHECK(whitelist_parse_line("boh x.service", &rule) == -1);
	CHECK(whitelist_parse_line("unit", &rule) == -1);
	CHECK(whitelist_parse_line("unit a.service inherit forse", &rule) == -1);
	CHECK(whitelist_parse_line("unit a.service inherit no extra", &rule) == -1);
}

static void test_unit_from_cgroup(void)
{
	char unit[256];
	process_unit_from_cgroup("/system.slice/dbus.service", unit, sizeof(unit));
	CHECK(strcmp(unit, "dbus.service") == 0);
	process_unit_from_cgroup("/user.slice/user-1000.slice/session-c2.scope", unit, sizeof(unit));
	CHECK(strcmp(unit, "session-c2.scope") == 0);
	process_unit_from_cgroup("/user.slice/user-1000.slice/user@1000.service/app.slice/x.scope",
				 unit, sizeof(unit));
	CHECK(strcmp(unit, "user@1000.service") == 0);
	process_unit_from_cgroup("/", unit, sizeof(unit));
	CHECK(unit[0] == '\0');
}

static void test_whitelist_load(void)
{
	char dir[] = "/tmp/test-whitelist-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/whitelist.conf", dir);
	write_test_file(path, "# whitelist di prova\nunit dbus.service\n"
			"exe /usr/bin/x inherit no\nexe relativo\n\nunit a.service\n");

	process_whitelist_t whitelist;
	CHECK(whitelist_load(path, &whitelist, NULL) == 0);
	CHECK(whitelist.count == 3);
	CHECK(whitelist.invalid_lines == 1);
	CHECK(whitelist.rules[1].inherit == 0);
	whitelist_free(&whitelist);
	CHECK(whitelist.rules == NULL && whitelist.count == 0);

	snprintf(path, sizeof(path), "%s/manca.conf", dir);
	CHECK(whitelist_load(path, &whitelist, NULL) == -1);

	remove_test_dir(dir);
}

static void test_process_scan_fake_proc(void)
{
	char root[] = "/tmp/test-proc-XXXXXX";
	CHECK(mkdtemp(root) != NULL);

	make_fake_process(root, 1, 0, 0, "systemd", "/usr/lib/systemd/systemd", "/init.scope");
	make_fake_process(root, 2, 0, 0x00208040, "kthreadd", NULL, "/");
	make_fake_process(root, 50, 2, 0x04208060, "kworker/0:1", NULL, "/");
	make_fake_process(root, 100, 1, 0, "dbus-daemon", "/usr/bin/dbus-daemon",
			  "/system.slice/dbus.service");
	/* Stesso nome di unit del servizio di sistema, ma nel gestore della sessione utente. */
	make_fake_process(root, 101, 1, 0, "goa-daemon", "/usr/libexec/goa-daemon",
			  "/user.slice/user-1000.slice/user@1000.service/session.slice/dbus.service");

	/* Nome falsificato: deve restare limitabile. */
	make_fake_process(root, 200, 1, 0, "fusionmoduled", "/home/utente/finto",
			  "/user.slice/user-1000.slice/session-c2.scope");
	make_fake_process(root, 300, 1, 0, "telegram-dashbo", "/usr/local/bin/telegram-dashboard",
			  "/telemetria.slice/telemetria-protected.slice/fusionmoduled.service");
	make_fake_process(root, 400, 1, 0, "xrdp-sesman", "/usr/sbin/xrdp-sesman",
			  "/system.slice/xrdp-sesman.service");
	/* Figlio della stessa unit con "inherit no"; nome con spazi e parentesi. */
	make_fake_process(root, 401, 400, 0, "sesman (figlio) x", "/usr/bin/bash",
			  "/system.slice/xrdp-sesman.service");

	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/999", root); /* processo terminato: nessun file */
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/self", root); /* voce non numerica: ignorata */
	CHECK(mkdir(path, 0700) == 0);

	const char *lines[] = {
		"unit dbus.service", "unit fusionmoduled.service",
		"exe /usr/local/bin/telegram-dashboard", "unit xrdp-sesman.service inherit no"
	};
	whitelist_rule_t rules[4];
	for (size_t i = 0; i < 4; i++)
		CHECK(whitelist_parse_line(lines[i], &rules[i]) == 1);
	process_whitelist_t whitelist = {rules, 4, 0};

	process_info_t info, parent;
	CHECK(process_read_info(root, 200, &info) == 0);
	CHECK(strcmp(info.unit, "session-c2.scope") == 0);
	CHECK(process_classify(&whitelist, &info, NULL) == PROCESS_LIMITABLE);
	/* La regola "unit dbus.service" vale per il servizio di sistema, non per
	 * l'unit omonima del gestore utente. */
	CHECK(process_read_info(root, 101, &info) == 0);
	CHECK(strcmp(info.unit, "dbus.service") == 0);
	CHECK(process_classify(&whitelist, &info, NULL) == PROCESS_LIMITABLE);
	CHECK(process_read_info(root, 100, &info) == 0);
	CHECK(process_classify(&whitelist, &info, NULL) == PROCESS_PROTECTED);
	CHECK(process_read_info(root, 50, &info) == 0 && info.is_kthread);
	CHECK(process_classify(&whitelist, &info, NULL) == PROCESS_EXCLUDED);
	CHECK(process_read_info(root, 401, &info) == 0 && info.ppid == 400);
	CHECK(process_read_info(root, 400, &parent) == 0);
	CHECK(process_classify(&whitelist, &info, &parent) == PROCESS_LIMITABLE);
	CHECK(process_classify(&whitelist, &parent, NULL) == PROCESS_PROTECTED);
	CHECK(process_read_info(root, 999, &info) == -1);
	CHECK(process_read_info(root, 12345, &info) == -1);

	process_scan_summary_t summary;
	CHECK(process_scan(root, &whitelist, &summary, NULL, 1, NULL) == 0);
	CHECK(summary.excluded_count == 3);   /* 1, 2, 50 */
	CHECK(summary.protected_count == 3);  /* 100, 300, 400 */
	CHECK(summary.limitable_count == 3);  /* 200, 401, 101 */
	CHECK(summary.vanished_count == 1);   /* 999 */
	CHECK(summary.misplaced_count == 0);  /* nessun protetto in user.slice */
	CHECK(summary.moved_count == 0);

	snprintf(path, sizeof(path), "%s/non-esiste", root);
	CHECK(process_scan(path, &whitelist, &summary, NULL, 0, NULL) == -1);

	remove_test_dir(root);
}

static void test_process_limit_options(void)
{
	program_options_t options = {.whitelist_path = PROCESS_WHITELIST_DEFAULT_PATH};
	char *args[] = {"fusionmoduled", "--whitelist=/tmp/w.conf",
			"--process-limit-dry-run", NULL};
	CHECK(parse_options(3, args, &options) == OPTIONS_OK);
	CHECK(strcmp(options.whitelist_path, "/tmp/w.conf") == 0);
	CHECK(options.process_limit_dry_run == 1);
}

static void test_process_scan_module(void)
{
	test_whitelist_parse_line();
	test_unit_from_cgroup();
	test_whitelist_load();
	test_process_scan_fake_proc();
	test_process_limit_options();
}
