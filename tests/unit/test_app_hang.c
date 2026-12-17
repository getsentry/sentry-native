#include "sentry_app_hang_latch.h"
#include "sentry_app_hang_monitor.h"
#include "sentry_sync.h"
#include "sentry_testsupport.h"
#include "sentry_thread_stackwalk.h"

#if defined(SENTRY_PLATFORM_LINUX)
#    include <stdlib.h>
#    include <string.h>
#endif

SENTRY_TEST(app_hang_should_capture)
{
    // disabled (timeout == 0) -> never captures
    TEST_CHECK(!sentry__app_hang_should_capture(100, 100000, 0, 0));
    // never heartbeated (hb == 0) -> no capture
    TEST_CHECK(!sentry__app_hang_should_capture(0, 100000, 2000, 0));
    // fresh heartbeat (within timeout) -> no capture
    TEST_CHECK(!sentry__app_hang_should_capture(99000, 100000, 2000, 0));
    // stale (now - hb >= timeout) -> capture
    TEST_CHECK(sentry__app_hang_should_capture(98000, 100000, 2000, 0));
    // already fired for this hb -> cooldown, no capture
    TEST_CHECK(!sentry__app_hang_should_capture(98000, 100000, 2000, 98000));
}

SENTRY_TEST(app_hang_latch)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    sentry__app_hang_latch_reset();
    sentry__app_hang_set_active(true);
    sentry_app_hang_latch_t l = sentry__app_hang_current_latch();
    TEST_CHECK(l.target_tid == 0);
    TEST_CHECK(l.last_heartbeat_ms == 0);

    // first heartbeat latches the calling thread + records a timestamp
    sentry_app_hang_heartbeat();
    l = sentry__app_hang_current_latch();
    TEST_CHECK(l.target_tid == sentry__current_tid());
    TEST_CHECK(l.target_tid != 0);
    uint64_t first = l.last_heartbeat_ms;
    TEST_CHECK(first != 0);

    sentry__app_hang_latch_reset();
    l = sentry__app_hang_current_latch();
    TEST_CHECK(l.target_tid == 0);
    sentry__app_hang_set_active(false);
}

SENTRY_TEST(app_hang_pause_resumes_on_heartbeat)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    sentry__app_hang_latch_reset();
    sentry__app_hang_set_active(true);
    sentry_app_hang_heartbeat();

    sentry_app_hang_latch_t l = sentry__app_hang_current_latch();
    uint64_t target = l.target_tid;
    uint64_t first_heartbeat = l.last_heartbeat_ms;
    TEST_CHECK(target != 0);
    TEST_CHECK(first_heartbeat != 0);

    sentry_app_hang_pause();
    l = sentry__app_hang_current_latch();
    TEST_CHECK(sentry__app_hang_is_paused());
    TEST_CHECK(l.target_tid == target);
    TEST_CHECK(l.last_heartbeat_ms == first_heartbeat);

    sleep_ms(1);
    sentry_app_hang_heartbeat();
    l = sentry__app_hang_current_latch();
    TEST_CHECK(!sentry__app_hang_is_paused());
    TEST_CHECK(l.target_tid == target);
    TEST_CHECK(l.last_heartbeat_ms > first_heartbeat);

    sentry__app_hang_latch_reset();
    sentry__app_hang_set_active(false);
}

SENTRY_TEST(app_hang_make_event)
{
    void *ips[2] = { (void *)0x1000, (void *)0x2000 };
    sentry_value_t ev = sentry__app_hang_make_event(ips, 2, 5000);

    sentry_value_t message = sentry_value_get_by_key(ev, "message");
    TEST_CHECK(sentry_value_get_type(message) == SENTRY_VALUE_TYPE_OBJECT);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(message, "formatted")),
        "App hung for at least 5000 ms.");

    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(ev, "exception"), "values"),
        0);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(exc, "type")),
        "AppHang");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_key(exc, "mechanism"), "type")),
        "AppHang");
    TEST_CHECK(sentry_value_is_true(sentry_value_get_by_key(
        sentry_value_get_by_key(exc, "mechanism"), "handled")));
    sentry_value_t frames = sentry_value_get_by_key(
        sentry_value_get_by_key(exc, "stacktrace"), "frames");
    TEST_CHECK(sentry_value_get_length(frames) == 2);

    sentry_value_decref(ev);
}

SENTRY_TEST(app_hang_make_debug_meta)
{
    sentry_value_t modules = sentry_value_new_list();
    sentry_value_t game = sentry_value_new_object();
    sentry_value_set_by_key(
        game, "code_file", sentry_value_new_string("/opt/game/MyGame"));
    sentry_value_set_by_key(game, "debug_id",
        sentry_value_new_string("00000000-0000-0000-0000-000000000001-1"));
    sentry_value_append(modules, game);
    sentry_value_t libc = sentry_value_new_object();
    sentry_value_set_by_key(
        libc, "code_file", sentry_value_new_string("/lib/libc.so.6"));
    sentry_value_append(modules, libc);

    sentry_value_t debug_meta = sentry__app_hang_make_debug_meta(modules);
    sentry_value_t images = sentry_value_get_by_key(debug_meta, "images");
    TEST_CHECK(sentry_value_is_frozen(images));
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(images), 1);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(images, 0), "code_file")),
        "/opt/game/MyGame");
    sentry_value_decref(debug_meta);
    sentry_value_decref(modules);
}

static long g_app_hang_seen;
static char g_app_hang_type[32];

static size_t
fake_stackwalk(uint64_t tid, void **ips, size_t max)
{
    (void)tid;
    if (max < 2) {
        return 0;
    }
    ips[0] = (void *)0x4000;
    ips[1] = (void *)0x5000;
    return 2;
}

static sentry_value_t
capture_before_send(sentry_value_t event, sentry_hint_t *hint, void *data)
{
    (void)hint;
    (void)data;
    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(event, "exception"), "values"),
        0);
    const char *type
        = sentry_value_as_string(sentry_value_get_by_key(exc, "type"));
    if (type) {
        strncpy(g_app_hang_type, type, sizeof(g_app_hang_type) - 1);
    }
    sentry__atomic_store(&g_app_hang_seen, 1);
    sentry_value_decref(event);
    return sentry_value_new_null();
}

SENTRY_TEST(app_hang_monitor_fires)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    g_app_hang_seen = 0;
    g_app_hang_type[0] = '\0';
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(fake_stackwalk);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, capture_before_send, NULL);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 50);
    sentry_init(options);

    sentry_app_hang_heartbeat();

    for (int i = 0; i < 300 && !sentry__atomic_fetch(&g_app_hang_seen); i++) {
        sleep_ms(10);
    }

    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 1);
    TEST_CHECK_STRING_EQUAL(g_app_hang_type, "AppHang");

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_pause_prevents_capture)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    g_app_hang_seen = 0;
    g_app_hang_type[0] = '\0';
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(fake_stackwalk);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, capture_before_send, NULL);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 50);
    sentry_init(options);

    sentry_app_hang_heartbeat();
    sentry_app_hang_pause();

    // Wait beyond the timeout and several poll cycles while the worker is
    // paused.
    sleep_ms(100);
    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 0);

    sentry_app_hang_heartbeat();
    for (int i = 0; i < 300 && !sentry__atomic_fetch(&g_app_hang_seen); i++) {
        sleep_ms(10);
    }

    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 1);
    TEST_CHECK_STRING_EQUAL(g_app_hang_type, "AppHang");

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_disarm_prevents_capture)
{
    // Mirrors app_hang_monitor_fires, but disarms after latching. This is the
    // crash-handler path: once disarmed, the watchdog must not capture an
    // app-hang even though the latched thread stops heart-beating (so a crash
    // is never also reported as an app-hang).
    g_app_hang_seen = 0;
    g_app_hang_type[0] = '\0';
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(fake_stackwalk);

    sentry_options_t *options = sentry_options_new();
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, capture_before_send, NULL);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 50);
    sentry_init(options);

    sentry_app_hang_heartbeat();
    // Simulate entering the crash handler: disable -> never heartbeat again.
    sentry__app_hang_set_active(false);

    // Wait well past several timeout/poll cycles to be sure nothing fires.
    for (int i = 0; i < 50; i++) {
        sleep_ms(10);
    }

    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

static long g_real_seen;
static long g_real_frames;
static volatile long g_keep_spinning;

static sentry_value_t
real_before_send(sentry_value_t event, sentry_hint_t *hint, void *data)
{
    (void)hint;
    (void)data;
    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(event, "exception"), "values"),
        0);
    sentry_value_t frames = sentry_value_get_by_key(
        sentry_value_get_by_key(exc, "stacktrace"), "frames");
    sentry__atomic_store(&g_real_frames, (long)sentry_value_get_length(frames));
    sentry__atomic_store(&g_real_seen, 1);
    sentry_value_decref(event);
    return sentry_value_new_null();
}

SENTRY_THREAD_FN
spinner(void *arg)
{
    (void)arg;
    sentry_app_hang_heartbeat(); // latch this thread
    while (sentry__atomic_fetch(&g_keep_spinning)) {
        // busy-wait: alive & sampleable but never heartbeats again -> hung
        volatile int x = 0;
        for (int i = 0; i < 100000; i++) {
            x += i;
        }
    }
    return 0;
}

SENTRY_TEST(app_hang_end_to_end)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    g_real_seen = 0;
    g_real_frames = 0;
    sentry__atomic_store(&g_keep_spinning, 1);
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL); // use the REAL stackwalker

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, real_before_send, NULL);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 50);
    sentry_init(options);

    sentry_threadid_t t;
    sentry__thread_spawn(&t, spinner, NULL);

    for (int i = 0; i < 500 && !sentry__atomic_fetch(&g_real_seen); i++) {
        sleep_ms(10);
    }

    sentry__atomic_store(&g_keep_spinning, 0);
    sentry__thread_join(t);

    TEST_CHECK(sentry__atomic_fetch(&g_real_seen) == 1);
    TEST_CHECK(sentry__atomic_fetch(&g_real_frames) > 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

typedef struct {
    long seen;
    long crashed_count;
    long crashed_matches_exception;
    long crashed_has_stacktrace;
    long others_with_frames;
} all_threads_result_t;

static sentry_value_t
all_threads_before_send(sentry_value_t event, sentry_hint_t *hint, void *data)
{
    (void)hint;
    all_threads_result_t *result = data;
    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(event, "exception"), "values"),
        0);
    const char *exc_tid
        = sentry_value_as_string(sentry_value_get_by_key(exc, "thread_id"));
    char hung_tid[32];
    snprintf(hung_tid, sizeof(hung_tid), "%llu",
        (unsigned long long)sentry__app_hang_current_latch().target_tid);

    sentry_value_t threads = sentry_value_get_by_key(
        sentry_value_get_by_key(event, "threads"), "values");
    for (size_t i = 0; i < sentry_value_get_length(threads); i++) {
        sentry_value_t thread = sentry_value_get_by_index(threads, i);
        const char *id
            = sentry_value_as_string(sentry_value_get_by_key(thread, "id"));
        sentry_value_t frames = sentry_value_get_by_key(
            sentry_value_get_by_key(thread, "stacktrace"), "frames");
        if (sentry_value_is_true(sentry_value_get_by_key(thread, "crashed"))) {
            result->crashed_count++;
            result->crashed_matches_exception
                = strcmp(id, exc_tid) == 0 && strcmp(id, hung_tid) == 0;
            result->crashed_has_stacktrace = !sentry_value_is_null(frames);
        } else if (sentry_value_get_length(frames) > 0) {
            result->others_with_frames++;
        }
    }

    sentry__atomic_store(&result->seen, 1);
    sentry_value_decref(event);
    return sentry_value_new_null();
}

SENTRY_TEST(app_hang_with_all_threads)
{
#if !SENTRY_HAS_THREAD_LIST
    SKIP_TEST();
#endif
    all_threads_result_t result;
    memset(&result, 0, sizeof(result));
    sentry__atomic_store(&g_keep_spinning, 1);
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, all_threads_before_send, &result);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 50);
    sentry_options_set_app_hang_thread_stackwalk_mode(
        options, SENTRY_THREAD_STACKWALK_MODE_ALL);
    sentry_init(options);

    sentry_threadid_t t;
    sentry__thread_spawn(&t, spinner, NULL);
    for (int i = 0; i < 500 && !sentry__atomic_fetch(&result.seen); i++) {
        sleep_ms(10);
    }
    sentry__atomic_store(&g_keep_spinning, 0);
    sentry__thread_join(t);
    sentry_close();

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.crashed_count == 1);
    TEST_CHECK(result.crashed_matches_exception);
    TEST_CHECK(!result.crashed_has_stacktrace);
    // The test runner thread. Under valgrind, a signal can reach it later than
    // the short wait for threads other than the hung one.
#if defined(SENTRY_PLATFORM_LINUX)
    const char *analyzer = getenv("RUN_ANALYZER");
    if (analyzer && strstr(analyzer, "valgrind")) {
        return;
    }
#endif
    TEST_CHECK(result.others_with_frames >= 1);
}
