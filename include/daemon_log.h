#ifndef DAEMON_LOG_H
#define DAEMON_LOG_H

#include <stdio.h>
#include <time.h>

#define MAX_LOG_PATH 256

// FILE *file, char filepath[]
typedef struct {
	FILE *file;
	char filepath[MAX_LOG_PATH];
} daemon_log_t;

/* Apre il file di log con timestamp. Ritorna 0 su successo, -1 su errore. */
int daemon_log_open(daemon_log_t *log);

/* Scrive un messaggio di log con timestamp. Ritorna 0 su successo, -1 su errore. */
int daemon_log_write(daemon_log_t *log, const char *format, ...);

/* Chiude il file di log. */
int daemon_log_close(daemon_log_t *log);

#endif /* DAEMON_LOG_H */
