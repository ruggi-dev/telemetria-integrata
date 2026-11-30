#include "metrics.h"

#include <errno.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int has_slaves(unsigned int major, unsigned int minor)
{
	char path[256];
	snprintf(path, sizeof(path), "/sys/dev/block/%u:%u/slaves", major, minor);
	DIR *dir = opendir(path);
	if (dir == NULL)
		return -1;
	int result = 0;
	struct dirent *entry;
	errno = 0;
	while ((entry = readdir(dir)) != NULL) {
		if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
			result = 1;
			break;
		}
	}
	if (entry == NULL && errno != 0)
		result = -1;
	int saved_errno = errno;
	if (closedir(dir) != 0)
		return -1;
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

	if (fgets(line, sizeof(line), stat) == NULL) {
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

int metrics_read_io(io_stats_t *stats)
{
	FILE *diskstats = fopen("/proc/diskstats", "r");
	char line[512];

	if (diskstats == NULL) {
		perror("Errore apertura /proc/diskstats");
		return -1;
	}

	if (access("/sys/dev/block", F_OK) != 0) {
		perror("Errore accesso a /sys/dev/block");
		fclose(diskstats);
		return -1;
	}

	stats->read_sectors = 0;
	stats->written_sectors = 0;
	stats->devices = 0;

	while (fgets(line, sizeof(line), diskstats) != NULL) {
		unsigned int major;
		unsigned int minor;
		unsigned long long reads_completed;
		unsigned long long reads_merged;
		unsigned long long sectors_read;
		unsigned long long read_time_ms;
		unsigned long long writes_completed;
		unsigned long long writes_merged;
		unsigned long long sectors_written;
		char device[128];

		int fields = sscanf(line,
				    "%u %u %127s %llu %llu %llu %llu %llu %llu %llu",
				    &major, &minor, device, &reads_completed,
				    &reads_merged, &sectors_read, &read_time_ms,
				    &writes_completed, &writes_merged,
				    &sectors_written);
		if (fields != 10) {
			fprintf(stderr,
				"Formato non valido in /proc/diskstats\n");
			fclose(diskstats);
			return -1;
		}

		(void)reads_completed;
		(void)reads_merged;
		(void)read_time_ms;
		(void)writes_completed;
		(void)writes_merged;

		char partition_path[256];
		snprintf(partition_path, sizeof(partition_path),
			 "/sys/dev/block/%u:%u/partition", major, minor);

		errno = 0;
		if (access(partition_path, F_OK) == 0) {
			continue;
		}
		if (errno != ENOENT) {
			perror("Errore verifica partizione in sysfs");
			fclose(diskstats);
			return -1;
		}

		/* Avoid counting both stacked devices and their underlying disks. */
		if (major == 7 || strncmp(device, "ram", 3) == 0)
			continue;
		int stacked = has_slaves(major, minor);
		if (stacked < 0) {
			perror("Errore verifica dispositivi sottostanti");
			fclose(diskstats);
			return -1;
		}
		if (stacked)
			continue;

		stats->read_sectors += sectors_read;
		stats->written_sectors += sectors_written;
		stats->devices++;
	}

	if (ferror(diskstats)) {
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
	if (current->user < previous->user || current->nice < previous->nice ||
	    current->system < previous->system || current->idle < previous->idle ||
	    current->irq < previous->irq || current->softirq < previous->softirq ||
	    current->steal < previous->steal) {
		errno = ERANGE;
		return NAN;
	}
	double idle = (double)counter_delta(previous->idle, current->idle) +
		(double)counter_delta(previous->iowait, current->iowait);
	double busy = (double)counter_delta(previous->user, current->user) +
		(double)counter_delta(previous->nice, current->nice) +
		(double)counter_delta(previous->system, current->system) +
		(double)counter_delta(previous->irq, current->irq) +
		(double)counter_delta(previous->softirq, current->softirq) +
		(double)counter_delta(previous->steal, current->steal);
	if (idle + busy == 0) {
		errno = ERANGE;
		return NAN;
	}
	return 100.0 * busy / (idle + busy);
}

double metrics_io_throughput_mbps(const io_stats_t *previous,
				  const io_stats_t *current,
				  double elapsed_seconds)
{
	if (!isfinite(elapsed_seconds) || elapsed_seconds <= 0) {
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
