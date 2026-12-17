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

/**
 * Determina il path assoluto della directory dove è installato il daemon.
 * Usa /proc/self/exe per ottenere il path assoluto dell'eseguibile corrente.
 * @param daemon_dir Buffer dove scrivere la directory (PATH_SIZE bytes).
 * @return 0 se successo, -1 altrimenti.
 */
int get_daemon_directory(char *daemon_dir, size_t size)
{
	char exe_path[PATH_SIZE];
	ssize_t len = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
	if (len == -1) {
		perror("readlink(/proc/self/exe)");
		return -1;
	}

	exe_path[len] = '\0';

	/* Rimuovi il nome dell'eseguibile per ottenere la directory. */
	char *last_slash = strrchr(exe_path, '/');
	if (last_slash == NULL) {
		fprintf(stderr, "Errore: path dell'eseguibile non contiene slash\n");
		return -1;
	}

	size_t dir_len = last_slash - exe_path;
	if (dir_len >= size) {
		fprintf(stderr, "Errore: path della directory troppo lungo\n");
		return -1;
	}

	strncpy(daemon_dir, exe_path, dir_len);
	daemon_dir[dir_len] = '\0';
	return 0;
}

void run_telegram_monitor(const char *csv_path, int control_fd,
				 const char *cpu_sensor_oid,
				 const sigset_t *previous_mask)
{

	// Ignora il segnale SIGINT nel monitor Telegram per evitare che venga interrotto dal terminale padre.
	struct sigaction ignore_interrupt = {0};
	ignore_interrupt.sa_handler = SIG_IGN;
	sigemptyset(&ignore_interrupt.sa_mask);

	//configura il figlio per ignorare SIGINT
	int signal_status = sigaction(SIGINT, &ignore_interrupt, NULL);
	if (signal_status == 0)
	{
		//sostituisce la maschera dei segnali con quella precedente del padre
		signal_status = sigprocmask(SIG_SETMASK, previous_mask, NULL);
	}
	if (signal_status != 0)
	{
		perror("Configurazione segnali monitor Telegram");
		_exit(EXIT_FAILURE);
	}

	// ottieni directory del daemon
	char daemon_dir[PATH_SIZE];
	int dir_status = get_daemon_directory(daemon_dir, sizeof(daemon_dir));
	if (dir_status != 0)
	{
		perror("get_daemon_directory");
		_exit(EXIT_FAILURE);
	}

	// costruisci il path completo per l'eseguibile telegram-dashboard nella directory del daemon
	char dashboard_path[PATH_SIZE];
	int path_length = snprintf(dashboard_path, sizeof(dashboard_path),
				   "%s/telegram-dashboard", daemon_dir);
	if (path_length < 0 || (size_t)path_length >= sizeof(dashboard_path))
	{
		fprintf(stderr, "Errore: path telegram-dashboard troppo lungo\n");
		_exit(EXIT_FAILURE);
	}


	char control_fd_text[32];
	// Converte il file descriptor di controllo in stringa per passarlo come argomento a telegram-dashboard.
	snprintf(control_fd_text, sizeof(control_fd_text), "%d", control_fd);
	// Esegue l'eseguibile telegram-dashboard con gli argomenti specificati.
	execl(dashboard_path, "telegram-dashboard", csv_path,
	      TELEGRAM_CONTROL_OPTION, control_fd_text,
	      TELEGRAM_CPU_SENSOR_OPTION, cpu_sensor_oid, NULL);

	// Se l'esecuzione tramite il path completo fallisce, prova a eseguire telegram-dashboard dal PATH.
	execlp("telegram-dashboard", "telegram-dashboard", csv_path,
	       TELEGRAM_CONTROL_OPTION, control_fd_text,
	       TELEGRAM_CPU_SENSOR_OPTION, cpu_sensor_oid, NULL);

	perror("exec telegram-dashboard");
	_exit(EXIT_FAILURE);
}

/**
 * Lancia il monitor Telegram come processo figlio non bloccante.
 * Cerca l'eseguibile nella directory del daemon e poi nel PATH.
 * @param resources Struttura per tracciare il PID e il canale del figlio.
 * @param csv_path Percorso del file CSV da passare al monitor.
 * @param log Log daemon per registrare l'avvio.
 * @return EXIT_SUCCESS se il figlio è stato creato e l'avvio registrato;
 *         eventuali errori di exec nel figlio non sono rilevati qui.
 */
int launch_telegram_monitor(daemon_resources_t *resources,
				   const char *csv_path, const char *cpu_sensor_oid,
				   daemon_log_t *log)
{
	int control_sockets[2];
	int socket_status = socketpair(AF_UNIX, SOCK_STREAM, 0, control_sockets);
	if (socket_status != 0)
	{
		perror("Canale monitor Telegram");
		return EXIT_FAILURE;
	}

	/* Il figlio eredita SIGINT bloccato e può impostarlo come ignorato. */
	sigset_t blocked_signals;
	sigset_t previous_mask;
	sigemptyset(&blocked_signals); // Inizializza il set dei segnali bloccati come vuoto
	sigaddset(&blocked_signals, SIGINT); // Aggiunge SIGINT al set dei segnali bloccati
	/*	sigprocmask con SIG_BLOCK aggiunge i segnali di blocked_signals al set dei segnali
		bloccati del processo corrente */
	int mask_status = sigprocmask(SIG_BLOCK, &blocked_signals, &previous_mask);
	if (mask_status != 0)
	{
		perror("Blocco SIGINT");
		close(control_sockets[0]);
		close(control_sockets[1]);
		return EXIT_FAILURE;
	}

	pid_t monitor_pid = fork();
	if (monitor_pid == -1)
	{
		perror("fork() per telegram monitor");
		daemon_log_write(log, "Errore avvio monitor Telegram: fork fallito");
		close(control_sockets[0]);
		close(control_sockets[1]);
		// Ripristina la maschera dei segnali del processo padre prima di uscire.
		mask_status = sigprocmask(SIG_SETMASK, &previous_mask, NULL);
		if (mask_status != 0)
		{
			perror("Ripristino maschera segnali");
		}
		return EXIT_FAILURE;
	}

	// processo figlio telegram
	if (monitor_pid == 0)
	{
		close(control_sockets[0]);// chiudi il lato del padre del socketpair nel figlio
		/* Chiude CSV, log e socket SNMP ereditati: al figlio serve solo il canale. */
		long max_fd = sysconf(_SC_OPEN_MAX);
		if (max_fd < 0 || max_fd > 65536) {
			max_fd = 65536;
		}
		for (int fd = STDERR_FILENO + 1; fd < max_fd; fd++) {
			if (fd != control_sockets[1]) {
				close(fd);
			}
		}
		run_telegram_monitor(csv_path, control_sockets[1], cpu_sensor_oid, &previous_mask);
	}

	close(control_sockets[1]); // chiudi il lato del figlio del socketpair nel padre
	resources->telegram_monitor_pid = monitor_pid;
	resources->telegram_control_fd = control_sockets[0];
	// ripristina la maschera dei segnali del processo padre dopo aver creato il figlio
	mask_status = sigprocmask(SIG_SETMASK, &previous_mask, NULL);
	if (mask_status != 0)
	{
		perror("Ripristino maschera segnali");
		return EXIT_FAILURE;
	}
	int log_status = daemon_log_write(log, "Monitor Telegram avviato (PID: %d)",
					  monitor_pid);
	if (log_status != 0)
	{
		fprintf(stderr, "Errore scrittura log monitor Telegram.\n");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

int stop_telegram_monitor(daemon_resources_t *resources, int exit_status)
{
	if (resources->telegram_monitor_pid <= 0)
	{
		return exit_status;
	}

	char reason = TELEGRAM_STOP_COMPLETE;
	if (exit_status != EXIT_SUCCESS)
	{
		reason = TELEGRAM_STOP_ERROR;
	}
	else if (stopping == SIGINT)
	{
		reason = TELEGRAM_STOP_USER;
	}
	else if (stopping == SIGTERM)
	{
		reason = TELEGRAM_STOP_SIGNAL;
	}
	ssize_t sent = send(resources->telegram_control_fd, &reason, 1, MSG_NOSIGNAL);
	if (sent != 1)
	{
		if (errno == EPIPE)
		{
			/* Il monitor ha già chiuso il canale: l'esito dipende dal suo stato di uscita. */
			fprintf(stderr, "Monitor Telegram: canale già chiuso prima della notifica di arresto.\n");
		}
		else
		{
			perror("Notifica arresto monitor Telegram");
			exit_status = EXIT_FAILURE;
		}
	}
	int close_status = close(resources->telegram_control_fd);
	if (close_status != 0)
	{
		perror("Chiusura canale monitor Telegram");
		exit_status = EXIT_FAILURE;
	}
	resources->telegram_control_fd = -1;

	/* Attesa con conteggio dei passi da 50 ms: non dipende dall'orologio. */
	const unsigned int max_polls = (unsigned int)TELEGRAM_SHUTDOWN_WAIT_SECONDS * 20U;
	unsigned int polls = 0;
	int child_status = 0;
	pid_t waited = 0;
	while (waited == 0)
	{
		waited = waitpid(resources->telegram_monitor_pid, &child_status, WNOHANG);
		if (waited < 0 && errno == EINTR)
		{
			waited = 0;
			continue;
		}
		if (waited != 0)
		{
			break;
		}
		if (polls >= max_polls)
		{
			fprintf(stderr, "Tempo di arresto del monitor Telegram scaduto.\n");
			break;
		}
		polls++;
		struct timespec pause = {.tv_nsec = 50000000};
		int sleep_status = nanosleep(&pause, NULL);
		if (sleep_status != 0 && errno != EINTR)
		{
			perror("Attesa monitor Telegram");
			break;
		}
	}
	if (waited == 0)
	{
		int kill_status = kill(resources->telegram_monitor_pid, SIGKILL);
		if (kill_status != 0 && errno != ESRCH)
		{
			perror("Terminazione monitor Telegram");
		}
		waited = waitpid(resources->telegram_monitor_pid, &child_status, 0);
		while (waited < 0 && errno == EINTR)
		{
			waited = waitpid(resources->telegram_monitor_pid, &child_status, 0);
		}
		exit_status = EXIT_FAILURE;
	}
	if (waited < 0)
	{
		perror("Attesa monitor Telegram");
		exit_status = EXIT_FAILURE;
	}
	else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0)
	{
		fprintf(stderr, "Monitor Telegram terminato senza confermare l'arresto.\n");
		exit_status = EXIT_FAILURE;
	}
	resources->telegram_monitor_pid = -1;
	return exit_status;
}

