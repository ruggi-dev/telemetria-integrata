#include "metrics.h"

#include <errno.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/**
 * Controlla se un dispositivo a blocchi e costruito sopra altri dispositivi
 * (RAID, LVM, ...): in quel caso i suoi byte sono gia contati dai dischi sotto.
 * @return 1 se ha dispositivi sottostanti, 0 se non ne ha, -1 in caso di errore.
 */
static int has_slaves(unsigned int major, unsigned int minor)
{
	char path[256];
	snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/slaves", major, minor);
	DIR *dir = opendir(path);
	if (dir == NULL) {
		return -1;
	}

	int result = 0;
	errno = 0;
	struct dirent *entry = readdir(dir);

	while (entry != NULL) {
		int is_real_entry = strcmp(entry->d_name, ".") != 0 &&
			strcmp(entry->d_name, "..") != 0;
		if (is_real_entry) {
			result = 1;
			break;
		}
		entry = readdir(dir);
	}

	int read_failed = entry == NULL && errno != 0;
	if (read_failed) {
		result = -1;
	}

	int saved_errno = errno;
	int close_status = closedir(dir);
	if (close_status != 0) {
		return -1;
	}
	errno = saved_errno;
	return result;
}

static unsigned long long counter_delta(unsigned long long previous,
					unsigned long long current)
{
	return current >= previous ? current - previous : 0;
}

int metrics_read_cpu(cpu_times_t *times)
{
	FILE *stat = fopen("/proc/stat", "r");
	char line[256];

	if (stat == NULL) {
		perror("Errore apertura /proc/stat");
		return -1;
	}

	char *first_line = fgets(line, sizeof(line), stat);
	if (first_line == NULL) {
		fclose(stat);
		fprintf(stderr, "Errore lettura /proc/stat\n");
		return -1;
	}

	fclose(stat);

	int fields = sscanf(line,
			    "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
			    &times->user, &times->nice, &times->system,
			    &times->idle, &times->iowait, &times->irq,
			    &times->softirq, &times->steal);

	return fields >= 8 ? 0 : -1;
}

/**
 * Decide se una riga di /proc/diskstats va contata nel throughput.
 * Sono esclusi partizioni, loop, ram disk e dispositivi impilati, per non
 * contare due volte gli stessi byte.
 * @return 1 se va contata, 0 se va saltata, -1 in caso di errore.
 */
static int should_count_device(unsigned int major, unsigned int minor,
			       const char *device)
{
	char partition_path[256];
	snprintf(partition_path, sizeof(partition_path),
		 "/sys/dev/block/%u:%u/partition", major, minor);

	errno = 0;
	int partition_access = access(partition_path, F_OK);
	if (partition_access == 0) {
		return 0;
	}
	if (errno != ENOENT) {
		perror("Errore verifica partizione in sysfs");
		return -1;
	}

	if (major == 7) {
		return 0;
	}
	int ram_difference = strncmp(device, "ram", 3);
	if (ram_difference == 0) {
		return 0;
	}

	int stacked = has_slaves(major, minor);
	if (stacked < 0) {
		perror("Errore verifica dispositivi sottostanti");
		return -1;
	}
	return stacked ? 0 : 1;
}

int metrics_read_io(io_stats_t *stats)
{
	FILE *diskstats = fopen("/proc/diskstats", "r");
	char line[512];

	if (diskstats == NULL) {
		perror("Errore apertura /proc/diskstats");
		return -1;
	}

	int block_access = access("/sys/dev/block", F_OK);
	if (block_access != 0) {
		perror("Errore accesso a /sys/dev/block");
		fclose(diskstats);
		return -1;
	}

	stats->read_sectors = 0;
	stats->written_sectors = 0;
	stats->devices = 0;

	char *read_line = fgets(line, sizeof(line), diskstats);

	while (read_line != NULL) {
		unsigned int major;
		unsigned int minor;
		char device[128];
		unsigned long long reads_completed;
		unsigned long long reads_merged;
		unsigned long long sectors_read;
		unsigned long long read_time_ms;
		unsigned long long writes_completed;
		unsigned long long writes_merged;
		unsigned long long sectors_written;

		int fields = sscanf(line,
				    "%u %u %127s %llu %llu %llu %llu %llu %llu %llu",
				    &major, &minor, device, &reads_completed,
				    &reads_merged, &sectors_read, &read_time_ms,
				    &writes_completed, &writes_merged,
				    &sectors_written);
		if (fields != 10) {
			fprintf(stderr, "Formato non valido in /proc/diskstats\n");
			fclose(diskstats);
			return -1;
		}

		int count_device = should_count_device(major, minor, device);
		if (count_device < 0) {
			fclose(diskstats);
			return -1;
		}
		if (count_device) {
			stats->read_sectors += sectors_read;
			stats->written_sectors += sectors_written;
			stats->devices++;
		}

		read_line = fgets(line, sizeof(line), diskstats);
	}

	int read_error = ferror(diskstats);
	if (read_error) {
		perror("Errore lettura /proc/diskstats");
		fclose(diskstats);
		return -1;
	}

	fclose(diskstats);
	return stats->devices > 0 ? 0 : -1;
}

double metrics_cpu_usage_percent(const cpu_times_t *previous,
				  const cpu_times_t *current)
{
	/* Una diminuzione dei contatori invalida il campione, tranne per iowait. */
	int counters_decreased =
		current->user < previous->user ||
		current->nice < previous->nice ||
		current->system < previous->system ||
		current->idle < previous->idle ||
		current->irq < previous->irq ||
		current->softirq < previous->softirq ||
		current->steal < previous->steal;
	if (counters_decreased)
	{
		errno = ERANGE;
		return NAN;
	}

	//counter_delta ritorna la differenza tra il contatore corrente e quello precedente, 
	//oppure zero se il contatore corrente è minore.

	/* Tempo in cui la CPU è rimasta inattiva, escluso iowait. */
	double idle_delta = (double)counter_delta(previous->idle, current->idle);
	/* Tempo inattivo associato all'attesa di I/O; se diminuisce, l'incremento è zero. */
	double iowait_delta = (double)counter_delta(previous->iowait, current->iowait);
	/* Tempo di esecuzione dei processi in modalità utente. */
	double user_delta = (double)counter_delta(previous->user, current->user);
	/* Tempo dei processi in modalità utente con priorità nice modificata. */
	double nice_delta = (double)counter_delta(previous->nice, current->nice);
	/* Tempo di esecuzione del kernel. */
	double system_delta = (double)counter_delta(previous->system, current->system);
	/* Tempo impiegato nella gestione degli interrupt hardware. */
	double irq_delta = (double)counter_delta(previous->irq, current->irq);
	/* Tempo impiegato nella gestione degli interrupt software. */
	double softirq_delta = (double)counter_delta(previous->softirq, current->softirq);
	/* Tempo sottratto alla macchina virtuale dall'hypervisor. */
	double steal_delta = (double)counter_delta(previous->steal, current->steal);

	double idle_time = idle_delta + iowait_delta;
	double busy_time = user_delta + nice_delta + system_delta +
		irq_delta + softirq_delta + steal_delta;
	double total_time = idle_time + busy_time;
	if (total_time == 0)
	{
		errno = ERANGE;
		return NAN;
	}
	return 100.0 * busy_time / total_time;
}

double metrics_io_throughput_mbps(const io_stats_t *previous,
				  const io_stats_t *current,
				  double elapsed_seconds)
{
	int elapsed_is_finite = isfinite(elapsed_seconds);
	if (!elapsed_is_finite || elapsed_seconds <= 0) {
		errno = EINVAL;
		return NAN;
	}
	if (previous->devices != current->devices ||
	    current->read_sectors < previous->read_sectors ||
	    current->written_sectors < previous->written_sectors) {
		errno = ERANGE;
		return NAN;
	}
	double transferred_sectors =
		(double)counter_delta(previous->read_sectors,
				      current->read_sectors) +
		(double)counter_delta(previous->written_sectors,
				      current->written_sectors);

	return transferred_sectors * 512.0 / elapsed_seconds / 1000000.0;
}
