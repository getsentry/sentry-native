#include "sentry_sync.h"
#include "sentry_testsupport.h"
#include "sentry_thread_stackwalk.h"
#include "sentry_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef SENTRY_PLATFORM_WINDOWS
#    include <windows.h>
#endif

#ifdef _MSC_VER
#    define BENCH_NOINLINE __declspec(noinline)
#else
#    define BENCH_NOINLINE __attribute__((noinline))
#endif

// temporary benchmark: how long one stack walk takes on the sampling thread,
// and how long it keeps the sampled thread from running its own code

#define DEPTH 32
#define SAMPLES 200
#define INTERVAL_MS 50
#define GAP_NS 500
#define MAX_GAPS 200000
#define MAX_FRAMES 128

typedef struct {
    uint64_t start;
    uint64_t len;
} gap_t;

static gap_t g_gaps[MAX_GAPS];
static size_t g_gap_count;
static long g_spin;
static long g_ready;
static uint64_t g_target_tid;

static uint64_t
now_ns(void)
{
#ifdef SENTRY_PLATFORM_WINDOWS
    LARGE_INTEGER freq;
    LARGE_INTEGER count;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&count);
    return (uint64_t)((double)count.QuadPart * 1e9 / (double)freq.QuadPart);
#elif defined(SENTRY_PLATFORM_MACOS)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

// records every gap between two clock reads, i.e. time spent off its own code
static BENCH_NOINLINE void
spin(void)
{
    uint64_t prev = now_ns();
    while (sentry__atomic_fetch(&g_spin)) {
        const uint64_t now = now_ns();
        if (now - prev >= GAP_NS && g_gap_count < MAX_GAPS) {
            g_gaps[g_gap_count].start = prev;
            g_gaps[g_gap_count].len = now - prev;
            g_gap_count++;
        }
        prev = now;
    }
}

static int recurse(int depth);
// called through a pointer so that no frame is optimized away
static int (*volatile g_recurse)(int) = recurse;

static BENCH_NOINLINE int
recurse(int depth)
{
    if (depth == 0) {
        spin();
        return 0;
    }
    volatile int result = g_recurse(depth - 1);
    return result + 1;
}

SENTRY_THREAD_FN
target(void *arg)
{
    (void)arg;
    g_target_tid = sentry__current_tid();
    sentry__atomic_store(&g_ready, 1);
    g_recurse(DEPTH);
    return 0;
}

static int
compare_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a;
    const uint64_t y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static void
print_stats(const char *name, uint64_t *values, size_t count)
{
    qsort(values, count, sizeof(uint64_t), compare_u64);
    uint64_t total = 0;
    for (size_t i = 0; i < count; i++) {
        total += values[i];
    }
    printf("  %-26s median %8.1f us  p90 %8.1f us  max %8.1f us  "
           "mean %8.1f us\n",
        name, values[count / 2] / 1e3, values[count * 9 / 10] / 1e3,
        values[count - 1] / 1e3, (double)total / (double)count / 1e3);
}

SENTRY_TEST(app_hang_stackwalk_overhead)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#else
    static uint64_t walk[SAMPLES];
    static uint64_t stall[SAMPLES];
    static uint64_t frames[SAMPLES];
    static uint64_t starts[SAMPLES];
    void *ips[MAX_FRAMES];

    g_gap_count = 0;
    sentry__atomic_store(&g_ready, 0);
    sentry__atomic_store(&g_spin, 1);
    sentry_threadid_t thread;
    sentry__thread_spawn(&thread, target, NULL);
    while (!sentry__atomic_fetch(&g_ready)) {
        sleep_ms(1);
    }
    sleep_ms(100);

    for (size_t i = 0; i < SAMPLES; i++) {
        const uint64_t start = now_ns();
        const size_t n
            = sentry__thread_stackwalk(g_target_tid, ips, MAX_FRAMES, 25);
        const uint64_t end = now_ns();
        starts[i] = start;
        walk[i] = end - start;
        frames[i] = n;
        sleep_ms(INTERVAL_MS);
    }
    sentry__atomic_store(&g_spin, 0);
    sentry__thread_join(thread);

    // a gap that overlaps a walk is the walk's doing, including the time the
    // sampling thread takes over the sampled thread's core before it walks
    size_t g = 0;
    for (size_t i = 0; i < SAMPLES; i++) {
        stall[i] = 0;
        while (
            g < g_gap_count && g_gaps[g].start + g_gaps[g].len <= starts[i]) {
            g++;
        }
        while (g < g_gap_count && g_gaps[g].start <= starts[i] + walk[i]) {
            stall[i] += g_gaps[g].len;
            g++;
        }
    }

    printf("\n%d frames deep, %d samples every %d ms\n", DEPTH, SAMPLES,
        INTERVAL_MS);
    printf("  first sample: walk %.1f us, stall %.1f us, %llu frames\n",
        walk[0] / 1e3, stall[0] / 1e3, (unsigned long long)frames[0]);
    printf("  rest:\n");
    print_stats("walk (sampling thread)", walk + 1, SAMPLES - 1);
    print_stats("stall (sampled thread)", stall + 1, SAMPLES - 1);
    qsort(frames + 1, SAMPLES - 1, sizeof(uint64_t), compare_u64);
    printf("  frames: min %llu, median %llu\n", (unsigned long long)frames[1],
        (unsigned long long)frames[SAMPLES / 2]);
    TEST_CHECK(frames[1] >= DEPTH);
#endif
}
