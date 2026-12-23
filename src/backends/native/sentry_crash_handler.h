#ifndef SENTRY_CRASH_HANDLER_H_INCLUDED
#define SENTRY_CRASH_HANDLER_H_INCLUDED

#include "sentry_boot.h"
#include "sentry_crash_ipc.h"

/**
 * Initialize crash handler (install signal handlers)
 */
int sentry__crash_handler_init(
    sentry_crash_ipc_t *ipc, sentry_handler_strategy_t strategy);

/**
 * Reinstalls crash handlers while retaining IPC and the signal stack.
 */
int sentry__crash_handler_reinstall(void);

/**
 * Captures a crash of the calling thread with the given exception type and
 * value. Returns 0 once it is captured.
 */
int sentry__crash_handler_fatal_error(const char *type, const char *message);

/**
 * Shutdown crash handler (restore previous handlers)
 */
void sentry__crash_handler_shutdown(void);

#endif
