#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "daemon_log.h"
#include "metrics.h"
#include "snmp_metrics.h"
#include "telegram_control.h"
#include "fusion_thresholds.h"
#include "signals.h"
#include "time_utils.h"
#include "alarms.h"
#include "monitor.h"
#include "csv_writer.h"
#include "cpu_throttle.h"
#include "sampling.h"
#include "options.h"
#include "startup.h"
#include "telegram_launcher.h"

volatile sig_atomic_t stopping;

/* ------------------------------------------------------------------ */
/* Errori e segnali                                                    */
/* ------------------------------------------------------------------ */

/**
 * Segnala un errore su stderr e nel log, riportando anche un errore del log.
 * @param log Log in cui registrare l'errore.
 * @param stderr_message Messaggio per stderr, oppure NULL se gia segnalato.
 * @param log_message Messaggio da registrare nel log.
 * @return EXIT_FAILURE, da usare come stato di uscita.
 */
int report_error(daemon_log_t *log, const char *stderr_message,
			const char *log_message)
{
	if (stderr_message != NULL) {
		fprintf(stderr, "%s\n", stderr_message);
	}
	int log_status = daemon_log_write(log, "%s", log_message);
	if (log_status != 0) {
		fprintf(stderr, "Errore scrittura log\n");
	}
	return EXIT_FAILURE;
}

/**
 * Richiede l'arresto ordinato del monitor quando arriva un segnale.
 * @param signal_number Numero del segnale ricevuto.
 */
void handle_stop_signal(int signal_number)
{
	if (!stopping) {
		stopping = signal_number;
	}
}

/**
 * Installa il gestore che richiede l'arresto su SIGINT e SIGTERM.
 * @return 0 se l'installazione riesce, -1 in caso di errore.
 */
int install_stop_handlers(void)
{
	struct sigaction action = {0};
	action.sa_handler = handle_stop_signal;
	sigemptyset(&action.sa_mask);

	// Chiama handle stop signal quando ricevi SIGINT o SIGTERM
	int int_status = sigaction(SIGINT, &action, NULL);
	if (int_status != 0) {
		return -1;
	}
	int term_status = sigaction(SIGTERM, &action, NULL);
	if (term_status != 0) {
		return -1;
	}
	return 0;
}

