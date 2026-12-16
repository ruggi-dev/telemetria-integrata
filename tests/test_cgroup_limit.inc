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
	CHECK(cgroup_limit_percent(CPU_LIMIT_UNKNOWN) == 100);
	CHECK(cgroup_limit_percent(CPU_LIMIT_NORMAL) == 100);
	CHECK(cgroup_limit_percent(CPU_LIMIT_LIGHT) == 85);
	CHECK(cgroup_limit_percent(CPU_LIMIT_MEDIUM) == 70);
	CHECK(cgroup_limit_percent(CPU_LIMIT_HIGH) == 55);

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

	snprintf(path, sizeof(path), "%s/telemetria-protected.slice", root);
	CHECK(mkdir(path, 0700) == 0);
	snprintf(path, sizeof(path), "%s/telemetria-protected.slice/cgroup.procs", root);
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

	/* Spostamento di un PID nella slice protetta. */
	CHECK(cgroup_protect_pid(root, 4242, NULL) == 0);
	snprintf(path, sizeof(path), "%s/telemetria-protected.slice/cgroup.procs", root);
	read_test_file(path, text, sizeof(text));
	CHECK(strcmp(text, "4242") == 0);

	/* Pulizia. */
	CHECK(unlink(path) == 0);
	snprintf(path, sizeof(path), "%s/telemetria-protected.slice", root);
	CHECK(rmdir(path) == 0);
	snprintf(path, sizeof(path), "%s/user.slice/cpu.max", root);
	CHECK(unlink(path) == 0);
	snprintf(path, sizeof(path), "%s/user.slice", root);
	CHECK(rmdir(path) == 0);
	CHECK(rmdir(root) == 0);
}

static void test_cgroup_limit_module(void)
{
	test_cgroup_limit_percent_and_format();
	test_cgroup_limit_fake_tree();
}
