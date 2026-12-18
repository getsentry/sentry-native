#ifndef SENTRY_STACK_COPY_H_INCLUDED
#define SENTRY_STACK_COPY_H_INCLUDED

#include "sentry_boot.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * A copy of the top of another thread's stack.
 *
 * Unwinding a suspended thread in place can deadlock: on Windows,
 * `RtlLookupFunctionEntry` takes loader locks that the suspended thread may
 * hold. Instead, the stack is copied while the thread is suspended (a memory
 * copy only), and the copy is unwound after the thread is resumed. Pointers
 * into the copied range (saved frame pointers, registers) are rewritten to
 * point into the copy, so the unwinder never touches the live stack.
 */
typedef struct {
    // Start of the copied range in the thread's stack (its stack pointer,
    // rounded down to pointer alignment).
    uintptr_t original;
    // Where the range was copied to.
    uintptr_t copy;
    // Bytes copied: the whole stack above `original`, or the buffer capacity
    // if the stack is larger. Then only its innermost part is copied.
    size_t size;
} sentry_stack_copy_t;

/**
 * Copies the stack range `[sp, stack_end)` into `buffer`, at most `capacity`
 * bytes, starting from `sp` (the innermost frames). Does not allocate, lock or
 * log, so it can run while the thread is suspended. Returns false if there is
 * nothing to copy.
 */
bool sentry__stack_copy(sentry_stack_copy_t *out, void *buffer, size_t capacity,
    uintptr_t sp, uintptr_t stack_end);

/**
 * Returns `value` moved into the copy if it points into the copied range, and
 * `value` unchanged otherwise. For registers that may hold stack addresses.
 */
uintptr_t sentry__stack_copy_translate(
    const sentry_stack_copy_t *copy, uintptr_t value);

/**
 * Rewrites every pointer-aligned word of the copy that points into the copied
 * range to point into the copy. Runs after the thread is resumed.
 */
void sentry__stack_copy_rewrite(const sentry_stack_copy_t *copy);

/**
 * Whether the `size` bytes at `address` lie within the copy.
 */
bool sentry__stack_copy_contains(
    const sentry_stack_copy_t *copy, uintptr_t address, size_t size);

#endif
