#include "sentry_stack_copy.h"

#include <string.h>

bool
sentry__stack_copy(sentry_stack_copy_t *out, void *buffer, size_t capacity,
    uintptr_t sp, uintptr_t stack_end)
{
    // Round down to pointer alignment, so the words of the copy line up with
    // those of the stack. This stays within the page of `sp`.
    const uintptr_t start = sp & ~(uintptr_t)(sizeof(uintptr_t) - 1);
    if (!out || !buffer || capacity < sizeof(uintptr_t) || stack_end <= start) {
        return false;
    }
    size_t size = (size_t)(stack_end - start);
    if (size > capacity) {
        size = capacity;
    }
    size &= ~(size_t)(sizeof(uintptr_t) - 1);
    if (size == 0) {
        // Less than a word: an empty copy would leave the walk on the live
        // stack.
        return false;
    }
    memcpy(buffer, (const void *)start, size);
    out->original = start;
    out->copy = (uintptr_t)buffer;
    out->size = size;
    return true;
}

uintptr_t
sentry__stack_copy_translate(const sentry_stack_copy_t *copy, uintptr_t value)
{
    if (value >= copy->original && value - copy->original < copy->size) {
        return copy->copy + (value - copy->original);
    }
    return value;
}

void
sentry__stack_copy_rewrite(const sentry_stack_copy_t *copy)
{
    uintptr_t *words = (uintptr_t *)copy->copy;
    const size_t count = copy->size / sizeof(uintptr_t);
    for (size_t i = 0; i < count; i++) {
        words[i] = sentry__stack_copy_translate(copy, words[i]);
    }
}

bool
sentry__stack_copy_contains(
    const sentry_stack_copy_t *copy, uintptr_t address, size_t size)
{
    return address >= copy->copy && size <= copy->size
        && address - copy->copy <= copy->size - size;
}
