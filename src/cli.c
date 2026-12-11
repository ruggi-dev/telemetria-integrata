#include "cli.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>

int parse_positive_seconds(const char *text, unsigned int maximum,
			   unsigned int *value)
{
	char *end = NULL;
	const char *first = text;
	int is_space = isspace((unsigned char)*first);
	while (is_space) {
		first++;
		is_space = isspace((unsigned char)*first);
	}
	errno = 0;
	unsigned long parsed = strtoul(text, &end, 10);
	if (errno != 0 || end == text || *end != '\0' ||
	    *first == '-' || parsed == 0 || parsed > maximum) {
		return -1;
	}

	*value = (unsigned int)parsed;
	return 0;
}

int parse_non_negative_int(const char *text, unsigned int maximum,
			   unsigned int *value)
{
	char *end = NULL;
	const char *first = text;
	int is_space = isspace((unsigned char)*first);
	while (is_space) {
		first++;
		is_space = isspace((unsigned char)*first);
	}
	errno = 0;
	unsigned long parsed = strtoul(text, &end, 10);
	if (errno != 0 || end == text || *end != '\0' ||
	    *first == '-' || parsed > maximum) {
		return -1;
	}

	*value = (unsigned int)parsed;
	return 0;
}
