#ifndef SENTRY_UNWINDER_H_INCLUDED
#define SENTRY_UNWINDER_H_INCLUDED

#include "sentry_boot.h"

#include <stdint.h>

typedef struct {
    uintptr_t lo, hi;
} mem_range_t;

// On arm64(e), return addresses may have Pointer Authentication Code (PAC) bits
// set in the upper bits. These must be stripped before symbolization.
// The mask 0x7fffffffffff keeps the lower 47 bits which is the actual address.
// See:
// https://developer.apple.com/documentation/security/preparing_your_app_to_work_with_pointer_authentication
#if defined(__arm64__)
#    define STRIP_PAC(addr) ((addr) & 0x7fffffffffffull)
#else
#    define STRIP_PAC(addr) (addr)
#endif

#if defined(SENTRY_PLATFORM_LINUX)

#    include <stddef.h>
#    include <sys/types.h>

#    define SENTRY_REMOTE_UNWIND_MAX_REGISTER_NAME 16
#    define SENTRY_REMOTE_UNWIND_MAX_REGISTERS 64
#    define SENTRY_REMOTE_UNWIND_MAX_SYMBOL 256

typedef struct {
    char name[SENTRY_REMOTE_UNWIND_MAX_REGISTER_NAME];
    uint64_t value;
} sentry_remote_register_t;

typedef struct {
    uint64_t ip;
    char symbol[SENTRY_REMOTE_UNWIND_MAX_SYMBOL];
    uint64_t symbol_offset;
} sentry_remote_frame_t;

typedef struct {
    size_t count;
    sentry_remote_register_t values[SENTRY_REMOTE_UNWIND_MAX_REGISTERS];
} sentry_remote_registers_t;

/**
 * Unwinds a thread of another process. Attaches to the thread, or unwinds its
 * saved `context` if given. Returns 0 if no unwinder supports `context`.
 */
size_t sentry__unwind_stack_from_thread(pid_t tid, const ucontext_t *context,
    sentry_remote_frame_t *frames, size_t max_frames,
    sentry_remote_registers_t *registers, bool symbolize);

bool sentry__ptrace_attach_thread(pid_t tid);

#endif

/**
 * Allocates the calling thread's unwinder state up front, so that the unwinder
 * can still handle allocation failures on this thread later, e.g. in a crash.
 */
void sentry__unwind_init(void);

#endif // SENTRY_UNWINDER_H_INCLUDED
