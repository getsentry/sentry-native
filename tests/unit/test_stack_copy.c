#include "sentry_stack_copy.h"
#include "sentry_sync.h"
#include "sentry_testsupport.h"
#include "sentry_thread_stackwalk.h"

#include <string.h>

#define WORDS 16

SENTRY_TEST(stack_copy_rewrites_pointers_into_the_stack)
{
    // A fake stack: words that point into it (saved frame pointers), and
    // words that do not (return addresses, data).
    uintptr_t stack[WORDS];
    const uintptr_t lo = (uintptr_t)&stack[0];
    const uintptr_t hi = (uintptr_t)&stack[WORDS];
    for (size_t i = 0; i < WORDS; i++) {
        stack[i] = 0x1000 + i;
    }
    stack[2] = (uintptr_t)&stack[6];
    stack[6] = (uintptr_t)&stack[12];
    stack[12] = hi; // one past the end: not in the stack

    uintptr_t buffer[WORDS];
    sentry_stack_copy_t copy;
    TEST_ASSERT(sentry__stack_copy(&copy, buffer, sizeof(buffer), lo, hi));
    TEST_CHECK(copy.original == lo);
    TEST_CHECK(copy.copy == (uintptr_t)buffer);
    TEST_CHECK_INT_EQUAL(copy.size, sizeof(stack));
    TEST_CHECK(memcmp(buffer, stack, sizeof(stack)) == 0);

    sentry__stack_copy_rewrite(&copy);
    TEST_CHECK(buffer[2] == (uintptr_t)&buffer[6]);
    TEST_CHECK(buffer[6] == (uintptr_t)&buffer[12]);
    TEST_CHECK(buffer[12] == hi);
    TEST_CHECK(buffer[0] == 0x1000);
    TEST_CHECK(buffer[15] == 0x1000 + 15);
    // The original is untouched.
    TEST_CHECK(stack[2] == (uintptr_t)&stack[6]);
}

SENTRY_TEST(stack_copy_translates_registers)
{
    uintptr_t stack[WORDS] = { 0 };
    const uintptr_t lo = (uintptr_t)&stack[0];
    uintptr_t buffer[WORDS];
    sentry_stack_copy_t copy;
    TEST_ASSERT(sentry__stack_copy(
        &copy, buffer, sizeof(buffer), lo, (uintptr_t)&stack[WORDS]));

    TEST_CHECK(sentry__stack_copy_translate(&copy, lo) == (uintptr_t)buffer);
    TEST_CHECK(sentry__stack_copy_translate(&copy, (uintptr_t)&stack[5] + 3)
        == (uintptr_t)&buffer[5] + 3);
    TEST_CHECK(sentry__stack_copy_translate(&copy, lo - 1) == lo - 1);
    TEST_CHECK(sentry__stack_copy_translate(&copy, (uintptr_t)&stack[WORDS])
        == (uintptr_t)&stack[WORDS]);
    TEST_CHECK(sentry__stack_copy_translate(&copy, 0) == 0);
}

SENTRY_TEST(stack_copy_keeps_the_innermost_part)
{
    // A stack larger than the buffer: only the words nearest the stack pointer
    // are copied, and pointers past them stay as they are.
    uintptr_t stack[WORDS] = { 0 };
    stack[1] = (uintptr_t)&stack[3];
    stack[3] = (uintptr_t)&stack[10];
    uintptr_t buffer[4];
    sentry_stack_copy_t copy;
    TEST_ASSERT(sentry__stack_copy(&copy, buffer, sizeof(buffer),
        (uintptr_t)&stack[0], (uintptr_t)&stack[WORDS]));
    TEST_CHECK_INT_EQUAL(copy.size, sizeof(buffer));

    sentry__stack_copy_rewrite(&copy);
    TEST_CHECK(buffer[1] == (uintptr_t)&buffer[3]);
    TEST_CHECK(buffer[3] == (uintptr_t)&stack[10]);

    TEST_CHECK(sentry__stack_copy_contains(&copy, (uintptr_t)&buffer[0], 0));
    TEST_CHECK(sentry__stack_copy_contains(
        &copy, (uintptr_t)&buffer[3], sizeof(uintptr_t)));
    TEST_CHECK(sentry__stack_copy_contains(&copy, (uintptr_t)&buffer[4], 0));
    TEST_CHECK(!sentry__stack_copy_contains(
        &copy, (uintptr_t)&buffer[4], sizeof(uintptr_t)));
    TEST_CHECK(!sentry__stack_copy_contains(
        &copy, (uintptr_t)&buffer[0] - 1, sizeof(uintptr_t)));
}

SENTRY_TEST(stack_copy_aligns_the_stack_pointer)
{
    uintptr_t stack[WORDS] = { 0 };
    uintptr_t buffer[WORDS];
    sentry_stack_copy_t copy;
    // A stack pointer within a word: the copy starts at that word.
    TEST_ASSERT(sentry__stack_copy(&copy, buffer, sizeof(buffer),
        (uintptr_t)&stack[2] + 1, (uintptr_t)&stack[WORDS]));
    TEST_CHECK(copy.original == (uintptr_t)&stack[2]);
    TEST_CHECK_INT_EQUAL(copy.size, (WORDS - 2) * sizeof(uintptr_t));

    // Nothing to copy, less than a word, or no room.
    TEST_CHECK(!sentry__stack_copy(&copy, buffer, sizeof(buffer),
        (uintptr_t)&stack[4], (uintptr_t)&stack[4]));
    TEST_CHECK(!sentry__stack_copy(&copy, buffer, sizeof(buffer),
        (uintptr_t)&stack[4], (uintptr_t)&stack[4] + sizeof(uintptr_t) - 1));
    TEST_CHECK(!sentry__stack_copy(
        &copy, buffer, 0, (uintptr_t)&stack[0], (uintptr_t)&stack[WORDS]));
}

#if defined(SENTRY_PLATFORM_WINDOWS) && SENTRY_HAS_THREAD_STACKWALK
#    if defined(_MSC_VER)
#        define NOINLINE __declspec(noinline)
#    else
#        define NOINLINE __attribute__((noinline))
#    endif

// Each frame takes a little over 4 KiB, so 160 frames take about 650 KiB, more
// than the 512 KiB that a stackwalk copies.
#    define DEEP_FRAMES 160

static volatile long g_deep_ready;
static volatile long g_deep_release;

static NOINLINE long
deep_frame(int depth)
{
    volatile char pad[4096];
    pad[0] = (char)depth;
    long result = 0;
    if (depth > 0) {
        result = deep_frame(depth - 1);
    } else {
        sentry__atomic_store(&g_deep_ready, 1);
        while (!sentry__atomic_fetch(&g_deep_release)) {
            Sleep(1);
        }
    }
    // Used after the call, so the recursion is not a tail call.
    return result + pad[0];
}

SENTRY_THREAD_FN
deep_thread(void *arg)
{
    (void)arg;
    deep_frame(DEEP_FRAMES);
    return 0;
}
#endif

SENTRY_TEST(thread_stackwalk_deep_stack)
{
#if !defined(SENTRY_PLATFORM_WINDOWS) || !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#else
    sentry__atomic_store(&g_deep_ready, 0);
    sentry__atomic_store(&g_deep_release, 0);
    sentry_threadid_t thread;
    TEST_ASSERT(sentry__thread_spawn(&thread, deep_thread, NULL) == 0);
    for (int i = 0; i < 500 && !sentry__atomic_fetch(&g_deep_ready); i++) {
        Sleep(10);
    }
    TEST_ASSERT(sentry__atomic_fetch(&g_deep_ready));

    void *ips[256];
    const size_t n = sentry__thread_stackwalk(
        (uint64_t)GetThreadId(thread), ips, 256, 1000);
    sentry__atomic_store(&g_deep_release, 1);
    sentry__thread_join(thread);
    sentry__thread_free(&thread);

    TEST_MSG("frames: %zu", n);
#    if SENTRY_STACKWALK_FROM_COPY
    // The walk covers the innermost 512 KiB, a little over 120 frames of
    // `deep_frame`, and stops there instead of reading the live stack: the
    // outermost frames found are still the recursion's return address.
    TEST_CHECK(n >= 64);
    TEST_CHECK(n < DEEP_FRAMES);
    TEST_CHECK(n >= 2 && ips[n - 1] == ips[n - 2]);
#    else
    // In place (x86, ARM64EC, MinGW, Xbox): the live stack is walked, so its
    // outermost frames are the thread's start, not the recursion.
    TEST_CHECK(n >= 64);
#    endif
#endif
}
