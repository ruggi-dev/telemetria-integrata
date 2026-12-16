/* Test del modulo cgroup_limit, incluso da test_fusionmodule.c. */
#include "cgroup_limit.h"

static void read_test_file(const char *path, char *buffer, size_t size)
{
	FILE *file = fopen(path, "r");
	CHECK(file != NULL);
	size_t n = fread(buffer, 1, size - 1, file);
	buffer[n] = '\0';
	CHECK(fclose(file) == 0);
}

static void test_cgroup_limit_percent_and_format(void)
{
	char text[64];
	CHECK(get_cpu_limit_percentage(CPU_LIMIT_UNKNOWN) == CGROUP_LIMIT_PCT_NORMAL);
	CHECK(get_cpu_limit_percentage(CPU_LIMIT_NORMAL) == CGROUP_LIMIT_PCT_NORMAL);
	CHECK(get_cpu_limit_percentage(CPU_LIMIT_LIGHT) == CGROUP_LIMIT_PCT_LIGHT);
	CHECK(get_cpu_limit_percentage(CPU_LIMIT_MEDIUM) == CGROUP_LIMIT_PCT_MEDIUM);
	CHECK(get_cpu_limit_percentage(CPU_LIMIT_HIGH) == CGROUP_LIMIT_PCT_HIGH);

	CHECK(cgroup_limit_format(100, 4, text, sizeof(text)) == 0);
	CHECK(strcmp(text, "max 100000") == 0);
	CHECK(cgroup_limit_format(85, 1, text, sizeof(text)) == 0);
	CHECK(strcmp(text, "85000 100000") == 0);
	CHECK(cgroup_limit_format(85, 4, text, sizeof(text)) == 0);
	CHECK(strcmp(text, "340000 100000") == 0);
	CHECK(cgroup_limit_format(70, 4, text, sizeof(text)) == 0);
	CHECK(strcmp(text, "280000 100000") == 0);
	CHECK(cgroup_limit_format(55, 4, text, sizeof(text)) == 0);
	CHECK(strcmp(text, "220000 100000") == 0);
	CHECK(cgroup_limit_format(0, 4, text, sizeof(text)) == -1);
	CHECK(cgroup_limit_format(101, 4, text, sizeof(text)) == -1);
	CHECK(cgroup_limit_format(55, 0, text, sizeof(text)) == -1);
	CHECK(cgroup_limit_format(55, 4, text, 4) == -1);
}

static void test_cgroup_limit_fake_tree(void)
{
	char root[] = "/tmp/test-cgroup-XXXXXX";
	char path[PATH_MAX];
	char text[64];
	CHECK(mkdtemp(root) != NULL);

	/* Senza slice: verifica e scrittura falliscono. */
	CHECK(cgroup_check(root, NULL) == -1);
	CHECK(cgroup_limit_apply(root, 70, NULL) == -1);

	snprintf(path, sizeof(path), "%s/user.slice", root);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/user.slice/cpu.max", root);
	write_test_file(path, "max 100000\n");
	CHECK(cgroup_check(root, NULL) == -1); /* manca la slice protetta */

	/* Alla radice non basta: systemd annida la slice in telemetria.slice. */
	snprintf(path, sizeof(path), "%s/telemetria-protected.slice", root);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/telemetria-protected.slice/cgroup.procs", root);
	write_test_file(path, "");
	CHECK(cgroup_check(root, NULL) == -1);
	CHECK(unlink(path) == 0);
	snprintf(path, sizeof(path), "%s/telemetria-protected.slice", root);
	CHECK(rmdir(path) == 0);

	snprintf(path, sizeof(path), "%s/telemetria.slice", root);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice/telemetria-protected.slice", root);
	CHECK(mkdir(path, 0700) == 0);
	/* La slice protetta contiene unit systemd, non processi: serve un cgroup
	 * foglia al suo interno, che la verifica crea se manca. In un cgroup vero
	 * cgroup.procs compare da solo; qui va creato a mano. */
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/protected-processes", root);
	CHECK(access(path, F_OK) != 0);
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/cgroup.procs", root);
	write_test_file(path, "");
	CHECK(cgroup_check(root, NULL) == -1); /* manca il cgroup dei processi */

	/* Dopo la verifica il cgroup esiste; con il suo cgroup.procs la verifica passa. */
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/protected-processes", root);
	CHECK(access(path, F_OK) == 0);
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/protected-processes/cgroup.procs", root);
	write_test_file(path, "");
	CHECK(cgroup_check(root, NULL) == 0);

	/* Limite applicato e ripristinato. */
	snprintf(path, sizeof(path), "%s/user.slice/cpu.max", root);
	CHECK(cgroup_limit_apply(root, 55, NULL) == 0);
	read_test_file(path, text, sizeof(text));
	char expected[64];
	CHECK(cgroup_limit_format(55, sysconf(_SC_NPROCESSORS_ONLN), expected, sizeof(expected)) == 0);
	CHECK(strcmp(text, expected) == 0);
	CHECK(cgroup_limit_apply(root, 100, NULL) == 0);
	read_test_file(path, text, sizeof(text));
	CHECK(strcmp(text, "max 100000") == 0);

	/* Spostamento di un PID nel cgroup foglia, mai direttamente nella slice. */
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/cgroup.procs", root);
	CHECK(cgroup_protect_pid(root, 4242, NULL) == 0);
	read_test_file(path, text, sizeof(text));
	CHECK(text[0] == '\0'); /* la slice resta senza processi */
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/protected-processes/cgroup.procs", root);
	read_test_file(path, text, sizeof(text));
	CHECK(strcmp(text, "4242") == 0);

	/* Pulizia. */
	CHECK(unlink(path) == 0);
	snprintf(path, sizeof(path),
		 "%s/telemetria.slice/telemetria-protected.slice/protected-processes", root);
	CHECK(rmdir(path) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice/telemetria-protected.slice/cgroup.procs", root);
	CHECK(unlink(path) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice/telemetria-protected.slice", root);
	CHECK(rmdir(path) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice", root);
	CHECK(rmdir(path) == 0);
	snprintf(path, sizeof(path), "%s/user.slice/cpu.max", root);
	CHECK(unlink(path) == 0);
	snprintf(path, sizeof(path), "%s/user.slice", root);
	CHECK(rmdir(path) == 0);
	CHECK(rmdir(root) == 0);
}

/* Scansione con limitazione attiva: solo i protetti in user.slice vengono spostati. */
static void test_process_scan_moves_protected(void)
{
	char proc[] = "/tmp/test-proc-limit-XXXXXX";
	char cg[] = "/tmp/test-cgroup-scan-XXXXXX";
	char path[PATH_MAX];
	char text[64];
	CHECK(mkdtemp(proc) != NULL);
	CHECK(mkdtemp(cg) != NULL);
	const char *session = "/user.slice/user-1000.slice/session-3.scope";
	make_fake_process(proc, 500, 1, 0, "telegram-dashbo", "/usr/local/bin/telegram-dashboard", session);
	make_fake_process(proc, 600, 1, 0, "stress-ng", "/usr/bin/stress-ng", session);
	make_fake_process(proc, 700, 1, 0, "dbus-daemon", "/usr/bin/dbus-daemon",
			  "/system.slice/dbus.service");

	whitelist_rule_t rules[2];
	CHECK(whitelist_parse_line("exe /usr/local/bin/telegram-dashboard", &rules[0]) == 1);
	CHECK(whitelist_parse_line("unit dbus.service", &rules[1]) == 1);
	process_whitelist_t whitelist = {rules, 2, 0};

	snprintf(path, sizeof(path), "%s/telemetria.slice", cg);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice/telemetria-protected.slice", cg);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice/telemetria-protected.slice/protected-processes", cg);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/telemetria.slice/telemetria-protected.slice/protected-processes/cgroup.procs", cg);
	write_test_file(path, "");

	/* Prova: segnalato ma non spostato. */
	process_scan_summary_t summary;
	CHECK(process_scan(proc, &whitelist, &summary, NULL, 0, NULL) == 0);
	CHECK(summary.protected_count == 2 && summary.limitable_count == 1);
	CHECK(summary.misplaced_count == 1 && summary.moved_count == 0);
	read_test_file(path, text, sizeof(text));
	CHECK(text[0] == '\0');

	/* Limitazione attiva: spostato solo il 500; 600 (limitabile) e 700 (system.slice) no. */
	CHECK(process_scan(proc, &whitelist, &summary, NULL, 0, cg) == 0);
	CHECK(summary.misplaced_count == 1 && summary.moved_count == 1);
	read_test_file(path, text, sizeof(text));
	CHECK(strcmp(text, "500") == 0);

	CHECK(cgroup_in_limited_slice(session));
	CHECK(!cgroup_in_limited_slice("/user.slicex/a.scope"));
	CHECK(!cgroup_in_limited_slice("/system.slice/dbus.service"));

	/* Verifica del valore corrente di cpu.max. */
	snprintf(path, sizeof(path), "%s/user.slice", cg);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/user.slice/cpu.max", cg);
	write_test_file(path, "max 100000\n");
	CHECK(cgroup_limit_is_applied(cg, CGROUP_LIMIT_PCT_NORMAL));
	CHECK(!cgroup_limit_is_applied(cg, CGROUP_LIMIT_PCT_HIGH));
	CHECK(cgroup_limit_apply(cg, CGROUP_LIMIT_PCT_HIGH, NULL) == 0);
	CHECK(cgroup_limit_is_applied(cg, CGROUP_LIMIT_PCT_HIGH));

	char command[2 * PATH_MAX];
	snprintf(command, sizeof(command), "rm -rf '%s' '%s'", proc, cg);
	CHECK(system(command) == 0);
}

/* --process-limit e --process-limit-dry-run sono esclusive; --cgroup-root viene letto. */
static void test_process_limit_option_parsing(void)
{
	program_options_t options = {0};
	char *both[] = {"prog", "--process-limit", "--process-limit-dry-run", NULL};
	CHECK(parse_options(3, both, &options) == OPTIONS_INVALID);

	program_options_t parsed = {0};
	char *ok[] = {"prog", "--process-limit", "--cgroup-root", "/tmp/cg", NULL};
	CHECK(parse_options(4, ok, &parsed) == OPTIONS_OK);
	CHECK(parsed.process_limit == 1 && parsed.process_limit_dry_run == 0);
	CHECK(strcmp(parsed.cgroup_root, "/tmp/cg") == 0);
}

static void test_cgroup_limit_module(void)
{
	test_cgroup_limit_percent_and_format();
	test_cgroup_limit_fake_tree();
	test_process_scan_moves_protected();
	test_process_limit_option_parsing();
}
