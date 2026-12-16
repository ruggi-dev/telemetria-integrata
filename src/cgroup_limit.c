#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cgroup_limit.h"

// trasforma lo stato della CPU in percentuale di limite per cgroup
int cgroup_limit_percent(cpu_limit_state_t state)
{
	switch (state) {
	case CPU_LIMIT_LIGHT:
		return CGROUP_LIMIT_PCT_LIGHT;
	case CPU_LIMIT_MEDIUM:
		return CGROUP_LIMIT_PCT_MEDIUM;
	case CPU_LIMIT_HIGH:
		return CGROUP_LIMIT_PCT_HIGH;
	default:
		return CGROUP_LIMIT_PCT_NORMAL;
	}
}

// calcola e formatta il limite CPU per cgroup in base alla percentuale e al numero di CPU online
/*Argomenti:
 *   pct: percentuale del limite CPU (1-100)
 *   ncpu: numero di CPU online
 *   buffer: buffer di destinazione per il testo formattato
 *   size: dimensione del buffer
 */
int cgroup_limit_format(int pct, long ncpu, char *buffer, size_t size)
{
	if (pct <= 0 || pct > 100 || ncpu <= 0)
		return -1;
	int written;
	if (pct == 100) // se il limite è al 100%, usa "max"
	{
		written = snprintf(buffer, size, "max %ld", CGROUP_CPU_PERIOD_US);
	}
	else // se il limite è inferiore al 100%, calcola la quota in base alla percentuale e al numero di CPU
	{
		/* quota = pct% del periodo moltiplicato per il numero di CPU */
		long quota = CGROUP_CPU_PERIOD_US / 100 * pct * ncpu;
		written = snprintf(buffer, size, "%ld %ld", quota, CGROUP_CPU_PERIOD_US);
	}
	return written < 0 || (size_t)written >= size ? -1 : 0;
}

// ritorna 0 se succ
static int build_path(const char *root, const char *relative, char *path, size_t size)
{
	int written = snprintf(path, size, "%s/%s", root, relative);
	return written < 0 || (size_t)written >= size ? -1 : 0;
}

// scrive il testo specificato nel file cgroup indicato dal percorso relativo all'interno del root del cgroup. 
// Restituisce 0 se l'operazione ha successo, -1 in caso di errore.
int cgroup_write(const char *root, const char *relative, const char *text)
{
	char path[PATH_MAX];
	if (build_path(root, relative, path, sizeof(path)) != 0) {
		errno = ENAMETOOLONG;
		return -1;
	}
	/* Niente O_CREAT: nei cgroup i file esistono gia, altrimenti e un errore. */
	//FLAG: solo scrittura, tronca a lunghezza 0, chiude il file all'esecuzione di un exec
	int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);
	if (fd < 0)
		return -1;
	size_t length = strlen(text);
	ssize_t written = write(fd, text, length);
	int error = errno;
	close(fd);
	if (written < 0 || (size_t)written != length) {
		errno = written < 0 ? error : EIO;
		return -1;
	}
	return 0;
}

int cgroup_limit_apply(const char *root, int pct, daemon_log_t *log)
{
	char text[64];// Buffer per il testo formattato del limite CPU
	// Ottieni il numero di CPU attive per calcolare la quota corretta
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);

	// Format del limite CPU per cgroup
	int res_limit = cgroup_limit_format(pct, ncpu, text, sizeof(text));
	if (res_limit != 0) 
	{
		daemon_log_write(log, "Limite CPU %d%% non valido (nCPU: %ld).", pct, ncpu);
		return -1;
	}
	if (cgroup_write(root, CGROUP_LIMITED_SLICE "/cpu.max", text) != 0) 
	{
		int error = errno;
		daemon_log_write(log, "Scrittura di %s/" CGROUP_LIMITED_SLICE "/cpu.max fallita: %s",
				 root, strerror(error));
		return -1;
	}
	daemon_log_write(log, "Limite CPU " CGROUP_LIMITED_SLICE ": %d%% (cpu.max = %s).", pct, text);
	return 0;
}

int cgroup_protect_pid(const char *root, pid_t pid, daemon_log_t *log)
{
	char text[32];
	// salva il PID come stringa nel buffer text
	snprintf(text, sizeof(text), "%d", (int)pid);

	// scrivi il PID nel file cgroup.procs della slice protetta
	if (cgroup_write(root, CGROUP_PROTECTED_SLICE "/cgroup.procs", text) == 0) 
	{
		daemon_log_write(log, "Processo %d spostato in " CGROUP_PROTECTED_SLICE ".", (int)pid);
		return 0;
	}
	int error = errno;
	if (error == ESRCH)// ESRCH indica che il processo non esiste (già terminato)
		return 1; /* terminato nel frattempo */
	daemon_log_write(log, "Spostamento del processo %d in " CGROUP_PROTECTED_SLICE " fallito: %s",
			 (int)pid, strerror(error));
	return -1;
}

int cgroup_check(const char *root, daemon_log_t *log)
{
	//array di stringhe costanti
	static const char *const required[] = 
	{
		CGROUP_LIMITED_SLICE "/cpu.max",
		CGROUP_PROTECTED_SLICE "/cgroup.procs",
	};
	for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) 
	{
		// costruisci il percorso completo del file cgroup
		char path[PATH_MAX];
		int build_path_res = build_path(root, required[i], path, sizeof(path));
		
		// access controlla se il file è scrivibile
		if (build_path_res != 0 || access(path, W_OK) != 0) 
		{
			daemon_log_write(log, "cgroup v2 non utilizzabile: %s/%s non scrivibile "
					 "(serve root, cgroup v2 e la slice installata).",
					 root, required[i]);
			return -1;
		}
	}
	return 0;
}
