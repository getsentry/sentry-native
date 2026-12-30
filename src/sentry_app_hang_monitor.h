#ifndef SENTRY_APP_HANG_MONITOR_H_INCLUDED
#define SENTRY_APP_HANG_MONITOR_H_INCLUDED

#include "sentry_boot.h"
#include "sentry_thread_stackwalk.h"

#include <stddef.h>
#include <stdint.h>

struct sentry_options_s;

// Interval at which the watchdog samples the heartbeat.
#if defined(SENTRY_UNITTEST)
#    define SENTRY_APP_HANG_POLL_MS 10
#else
#    define SENTRY_APP_HANG_POLL_MS 500
#endif

// Smallest timeout the watchdog can resolve meaningfully. A genuine hang fires
// somewhere in [timeout, timeout + POLL_MS) depending on the phase between the
// freeze and the next sample, so we require the timeout to be at least twice
// the poll interval to keep that sampling jitter a minority of the configured
// timeout. `sentry_options_set_app_hang_timeout` clamps non-zero values up to
// this minimum.
#define SENTRY_APP_HANG_MIN_TIMEOUT_MS (2 * SENTRY_APP_HANG_POLL_MS)

// Limits for attaching all threads to an app-hang event. Threads past the
// count limit are dropped. Threads reached after the time budget are listed
// without a stack trace.
#define SENTRY_APP_HANG_MAX_THREADS 256
#define SENTRY_APP_HANG_ALL_THREADS_BUDGET_MS 1000

// How long a stackwalk waits for a thread that does not respond (Linux and
// Android). Other threads get a short wait, so that one stuck thread cannot use
// up the budget.
#define SENTRY_APP_HANG_HUNG_THREAD_TIMEOUT_MS 1000
#define SENTRY_APP_HANG_OTHER_THREAD_TIMEOUT_MS 100

// Platforms where the watchdog samples the hung thread for a flamegraph
// (`SENTRY_APP_HANG_MODE_FLAMEGRAPH`). Elsewhere it takes one snapshot, as in
// the snapshot mode. On macOS, the suspended thread is walked with kernel calls
// only (`thread_get_state`, `mach_vm_read_overwrite`), so the walk cannot wait
// on a lock the thread holds. On Windows with MSVC or ClangCL, its stack is
// copied while it is suspended and the copy is unwound after it is resumed
// (`SENTRY_STACKWALK_FROM_COPY`); other Windows builds take snapshots.
#if (defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID))      \
    || defined(SENTRY_PLATFORM_MACOS) || SENTRY_STACKWALK_FROM_COPY
#    define SENTRY_APP_HANG_CAN_SAMPLE 1
#else
#    define SENTRY_APP_HANG_CAN_SAMPLE 0
#endif

// Sampling limits. On Linux, a sample waits at most 25 ms for the hung thread:
// measured answers take well under 3 ms. macOS and Windows suspend the thread
// instead, which does not wait for it. A sample that takes longer than the
// interval delays the next one instead of being caught up. The tree's size is
// capped by `SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES`.
#define SENTRY_APP_HANG_MIN_SAMPLING_INTERVAL_MS 10

// Below an app's frame time, every gap between two heartbeats would be sampled
// as a possible hang, signaling the thread on every frame. Unit tests use short
// hangs.
#if defined(SENTRY_UNITTEST)
#    define SENTRY_APP_HANG_MIN_SAMPLING_THRESHOLD_MS 10
#else
#    define SENTRY_APP_HANG_MIN_SAMPLING_THRESHOLD_MS 100
#endif
#define SENTRY_APP_HANG_SAMPLE_TIMEOUT_MS 25

int sentry__app_hang_monitor_start(const struct sentry_options_s *options);
void sentry__app_hang_monitor_stop(void);

// A watchdog wait that ends this much later than asked means the whole process
// was frozen: system sleep, a debugger break, a suspended process or VM.
#define SENTRY_APP_HANG_FREEZE_TOLERANCE_MS 500

// Test hook: stops the watchdog until called again with false, as a freeze of
// the whole process would.
void sentry__app_hang_monitor_freeze(bool frozen);

// Test hook: 1 or 0 forces whether a debugger is attached; -1 detects it.
void sentry__app_hang_monitor_set_debugger_attached(long attached);

// Test hook: overrides the platform thread stackwalker used by the watchdog.
typedef size_t (*sentry__app_hang_stackwalk_fn)(
    uint64_t target_tid, void **ips_out, size_t max_frames);
void sentry__app_hang_monitor_set_stackwalk_fn(
    sentry__app_hang_stackwalk_fn fn);

#endif
