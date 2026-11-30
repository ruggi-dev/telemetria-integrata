#include "daemon_log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int daemon_log_open(daemon_log_t *log)
{
	if (log == NULL) {
		errno = EINVAL;
		return -1;
	}
	if (mkdir("output", 0755) != 0 && errno != EEXIST) {
		perror("output");
		return -1;
	}

	time_t now = time(NULL);
	if (now == (time_t)-1) {
		perror("time");
		return -1;
	}

	struct tm *local_time = localtime(&now);
	if (local_time == NULL) {
		perror("localtime");
		return -1;
	}

	int written =
		strftime(log->filepath, sizeof(log->filepath),
			 "output/fusionmodule-daemon_%Y-%m-%d_%H-%M-%S_XXXXXX.log",
			 local_time);
	if (written == 0) {
		fprintf(stderr, "Errore formattazione timestamp\n");
		return -1;
	}

	int fd = mkstemps(log->filepath, 4);
	if (fd < 0) {
		perror(log->filepath);
		return -1;
	}
	log->file = fdopen(fd, "w");
	if (log->file == NULL) {
		perror(log->filepath);
		close(fd);
		unlink(log->filepath);
		return -1;
	}

	return 0;
}

int daemon_log_write(daemon_log_t *log, const char *format, ...)
{
	if (log == NULL || log->file == NULL || format == NULL) {
		errno = EINVAL;
		return -1;
	}

	time_t now = time(NULL);
	if (now == (time_t)-1) {
		perror("time");
		return -1;
	}

	struct tm *local_time = localtime(&now);
	if (local_time == NULL) {
		perror("localtime");
		return -1;
	}

	char timestamp[32];
	if (strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S",
		     local_time) == 0) {
		fprintf(stderr, "Errore formattazione timestamp\n");
		return -1;
	}

	if (fprintf(log->file, "[%s] ", timestamp) < 0) {
		perror("fprintf");
		return -1;
	}

	va_list args;
	va_start(args, format);
	if (vfprintf(log->file, format, args) < 0) {
		va_end(args);
		perror("vfprintf");
		return -1;
	}
	va_end(args);

	if (fputc('\n', log->file) == EOF || fflush(log->file) != 0) {
		perror("write to log");
		return -1;
	}

	return 0;
}

int daemon_log_close(daemon_log_t *log)
{
	if (log != NULL && log->file != NULL) {
		int result = fclose(log->file);
		log->file = NULL;
		return result;
	}
	return 0;
}
