#ifndef SENTRY_CUDA_H_INCLUDED
#define SENTRY_CUDA_H_INCLUDED

#include "sentry_boot.h"

/**
 * Adds the machine, the process, and, if known, the NVIDIA GPU to `tags` and
 * `contexts`, with the names used by sentry-python and sentry-gpu-agent.
 *
 * Loads and queries NVML. Must not be called from a signal handler.
 */
void sentry__cuda_add_tags(sentry_value_t tags, sentry_value_t contexts);

#endif
