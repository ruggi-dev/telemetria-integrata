#ifndef TIME_UTILS_H
#define TIME_UTILS_H

#include <stddef.h>
#include <time.h>

int get_current_timestamp(char *buffer, size_t size);
double seconds_between(const struct timespec *start, const struct timespec *end);
int wait_for_deadline(const struct timespec *deadline);
int advance_deadline(struct timespec *deadline, unsigned int interval, const struct timespec *now, unsigned long *skipped);

#endif /* TIME_UTILS_H */
