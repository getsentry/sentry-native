#ifndef SENTRY_THREAD_STACKWALK_H_INCLUDED
#define SENTRY_THREAD_STACKWALK_H_INCLUDED

#include "sentry_boot.h"

#include <stddef.h>
#include <stdint.h>

// A platform thread stackwalker is compiled in only for the targets below.
// On any other target `sentry__thread_stackwalk` has no definition.
#if defined(SENTRY_PLATFORM_MACOS) || defined(SENTRY_PLATFORM_WINDOWS)         \
    || defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
#    define SENTRY_HAS_THREAD_STACKWALK 1
#else
#    define SENTRY_HAS_THREAD_STACKWALK 0
#endif

// Listing and walking all threads. Xbox has no API to list the threads of a
// process.
#if SENTRY_HAS_THREAD_STACKWALK && !defined(SENTRY_PLATFORM_XBOX)
#    define SENTRY_HAS_THREAD_LIST 1
#else
#    define SENTRY_HAS_THREAD_LIST 0
#endif

// Windows builds that unwind a copy of the suspended thread's stack after
// resuming it: MSVC and ClangCL, except Xbox. Unwinding the suspended thread
// in place can deadlock: `RtlLookupFunctionEntry` takes loader and function
// table locks the suspended thread may hold. Other Windows builds (MinGW,
// Xbox) walk in place; the copy is not validated there. Exactly these builds
// sample hung threads on Windows.
#if defined(SENTRY_PLATFORM_WINDOWS) && !defined(SENTRY_PLATFORM_XBOX)         \
    && defined(_MSC_VER)                                                       \
    && (defined(_M_IX86) || defined(_M_AMD64) || defined(_M_ARM64)             \
        || defined(_M_ARM64EC))
#    define SENTRY_STACKWALK_FROM_COPY 1
#else
#    define SENTRY_STACKWALK_FROM_COPY 0
#endif

#if SENTRY_HAS_THREAD_STACKWALK
// Captures the call stack of another thread by suspending it, walking its
// stack, and writing the instruction pointers into `ips_out` (IPs only; no
// symbolication while suspended). Returns the number of frames captured.
// `timeout_ms` limits the wait for a thread that does not respond (Linux and
// Android only). Skip it when `sentry__thread_state` reports
// `SENTRY_THREAD_SIGNAL_PENDING`: it would only wait out the timeout.
size_t sentry__thread_stackwalk(uint64_t target_tid, void **ips_out,
    size_t max_frames, uint64_t timeout_ms);

typedef enum {
    // Can be sampled, as far as is known.
    SENTRY_THREAD_RUNNABLE,
    // In uninterruptible sleep (state D, e.g. waiting for disk I/O): on Linux
    // and Android, a sample's signal is only delivered when the wait ends.
    SENTRY_THREAD_UNINTERRUPTIBLE,
    // A signal from an earlier sample is still pending (Linux and Android):
    // sampling again would only wait out the timeout and queue another signal.
    SENTRY_THREAD_SIGNAL_PENDING,
    // Exited.
    SENTRY_THREAD_GONE,
} sentry_thread_state_t;

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
// The real-time signal that interrupts a thread to sample it.
#        define SENTRY_APP_HANG_SIGNAL (SIGRTMIN + 4)
#    endif

// What a sample of the thread could do now. Linux and Android read the
// thread's status. macOS reports `SENTRY_THREAD_GONE` for a thread that is no
// longer listed, else `SENTRY_THREAD_RUNNABLE`; other platforms always report
// `SENTRY_THREAD_RUNNABLE`. Does not allocate or lock.
sentry_thread_state_t sentry__thread_state(uint64_t tid);

#    if defined(SENTRY_PLATFORM_MACOS)
// Releases the thread port that `sentry__thread_state` and
// `sentry__thread_stackwalk` keep between calls. Not thread-safe: those keep it
// for the watchdog thread, which calls this after its last walk.
void sentry__thread_stackwalk_release(void);
#    endif
#endif

#if SENTRY_HAS_THREAD_LIST
#    define SENTRY_THREAD_NAME_MAX 64

typedef struct {
    uint64_t tid;
    char name[SENTRY_THREAD_NAME_MAX];
} sentry_thread_info_t;

// Lists the threads of the current process: at most `max` entries are written
// to `out`. Thread ids use the same id space as `sentry__thread_stackwalk`.
// Names are UTF-8 and empty when unknown. Returns the number of entries.
size_t sentry__thread_list(sentry_thread_info_t *out, size_t max);
#endif

#endif
