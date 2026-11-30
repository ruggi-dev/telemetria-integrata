#ifndef METRICS_H
#define METRICS_H

typedef struct {
    unsigned long long user;
    unsigned long long nice;
    unsigned long long system;
    unsigned long long idle;
    unsigned long long iowait;
    unsigned long long irq;
    unsigned long long softirq;
    unsigned long long steal;
} cpu_times_t;

typedef struct {
    unsigned long long read_sectors;
    unsigned long long written_sectors;
    unsigned int devices;
} io_stats_t;

/* Legge i contatori CPU da /proc/stat. Ritorna 0 su successo, -1 su errore. */
int metrics_read_cpu(cpu_times_t *times);

/* Legge le statistiche I/O da /proc/diskstats. Ritorna 0 su successo, -1 su errore. */
int metrics_read_io(io_stats_t *stats);

/* Restituisce NAN se i contatori non permettono un calcolo valido. */
double metrics_cpu_usage_percent(const cpu_times_t *previous,
                                 const cpu_times_t *current);

/* Calcola MB/s con il tempo effettivo; restituisce NAN per campioni invalidi. */
double metrics_io_throughput_mbps(const io_stats_t *previous,
                                  const io_stats_t *current,
                                  double elapsed_seconds);

#endif /* METRICS_H */
