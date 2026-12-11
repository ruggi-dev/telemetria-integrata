#ifndef SIGNALS_H
#define SIGNALS_H

#include <signal.h>
#include "daemon_log.h"

extern volatile sig_atomic_t stopping;
int report_error(daemon_log_t *log, const char *stderr_message, const char *log_message);
void handle_stop_signal(int signal_number);
int install_stop_handlers(void);

#endif /* SIGNALS_H */
