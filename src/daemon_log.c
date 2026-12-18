#include "daemon_log.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>



/**
 * Formatta l'ora locale corrente secondo il formato strftime indicato.
 * es. "output/fusionmoduled_%d_%m_%Y_%H_%M_%S.log"
 * @return 0 se riesce, -1 dopo aver stampato l'errore.
 */
static int format_local_now(char *buffer, size_t size, const char *format)
{
	time_t now = time(NULL);
	if (now == (time_t)-1) {
		perror("time");
		return -1;
	}

	struct tm local_time;
	struct tm *local_result = localtime_r(&now, &local_time);
	if (local_result == NULL) {
		perror("localtime");
		return -1;
	}

	size_t formatted_length = strftime(buffer, size, format, &local_time);
	if (formatted_length == 0) {
		fprintf(stderr, "Errore formattazione timestamp\n");
		return -1;
	}
	return 0;
}

/* Segnala un errore indicando la cartella corrente, dove viene cercato output/. */
static void report_output_error(const char *message)
{
	char cwd[4096];
	const char *where = getcwd(cwd, sizeof(cwd)) != NULL ? cwd : "?";
	fprintf(stderr, "%s (directory corrente: %s)\n", message, where);
}

int daemon_log_open(daemon_log_t *log)
{
	if (log == NULL) {
		errno = EINVAL;
		return -1;
	}
	// 0755 rwx per il proprietario, rx per gruppo e altri
	int mkdir_status = mkdir("output", 0755);
	if (mkdir_status != 0 && errno != EEXIST) // Se esiste già
	{
		report_output_error("Impossibile creare la cartella output");
		return -1;
	}
	struct stat output_info;
	if (stat("output", &output_info) != 0 || !S_ISDIR(output_info.st_mode))
	{
		report_output_error("output non e una directory");
		return -1;
	}

	int name_status = format_local_now(log->filepath, sizeof(log->filepath),
					   "output/fusionmoduled_%d_%m_%Y_%H_%M_%S.log");
	if (name_status != 0) {
		return -1;
	}

	int fd = open(log->filepath, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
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

	char timestamp[32];
	int timestamp_status = format_local_now(timestamp, sizeof(timestamp),
						"%Y-%m-%d %H:%M:%S");
	if (timestamp_status != 0) {
		return -1;
	}

	int prefix_length = fprintf(log->file, "[%s] ", timestamp);
	if (prefix_length < 0) {
		perror("fprintf");
		return -1;
	}

	va_list args;
	va_start(args, format);
	int message_length = vfprintf(log->file, format, args);
	if (message_length < 0) {
		va_end(args);
		perror("vfprintf");
		return -1;
	}
	va_end(args);

	int newline_result = fputc('\n', log->file);
	int flush_result = newline_result == EOF ? EOF : fflush(log->file);
	if (newline_result == EOF || flush_result != 0) {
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
