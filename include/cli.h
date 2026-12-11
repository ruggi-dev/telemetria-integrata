#ifndef CLI_H
#define CLI_H

/* Converte secondi interi positivi, rispettando il limite indicato. */
int parse_positive_seconds(const char *text, unsigned int maximum,
			   unsigned int *value);

/* Converte interi non negativi (zero ammesso), rispettando il limite indicato. */
int parse_non_negative_int(const char *text, unsigned int maximum,
			   unsigned int *value);

#endif
