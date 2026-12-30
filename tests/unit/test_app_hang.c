#include "sentry_app_hang_latch.h"
#include "sentry_app_hang_monitor.h"
#include "sentry_attachment.h"
#include "sentry_sync.h"
#include "sentry_testsupport.h"
#include "sentry_thread_stackwalk.h"
#include "sentry_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
#    include <pthread.h>
#    include <signal.h>
#    include <sys/prctl.h>
#    include <sys/syscall.h>
#    include <unistd.h>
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

// How often the fake stackwalker was called since `init_flamegraphs`.
static volatile long g_fake_stackwalks;

static size_t
fake_stackwalk(uint64_t tid, void **ips, size_t max)
{
    (void)tid;
    sentry__atomic_fetch_and_add(&g_fake_stackwalks, 1);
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

SENTRY_TEST(app_hang_make_event_without_frames)
{
    // With a flamegraph, the stack trace is left to Sentry.
    sentry_value_t ev = sentry__app_hang_make_event(NULL, 0, 5000);
    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(ev, "exception"), "values"),
        0);
    TEST_CHECK(
        sentry_value_is_null(sentry_value_get_by_key(exc, "stacktrace")));
    sentry_value_decref(ev);
}

SENTRY_TEST(app_hang_flamegraph_options)
{
    sentry_options_t *options = sentry_options_new();
    TEST_CHECK_INT_EQUAL(sentry_options_get_app_hang_mode(options),
        SENTRY_APP_HANG_MODE_SNAPSHOT);
    TEST_CHECK_INT_EQUAL(
        sentry_options_get_app_hang_sampling_threshold(options), 250);
    TEST_CHECK_INT_EQUAL(
        sentry_options_get_app_hang_sampling_interval(options), 50);

    sentry_options_set_app_hang_mode(options, SENTRY_APP_HANG_MODE_FLAMEGRAPH);
    TEST_CHECK_INT_EQUAL(sentry_options_get_app_hang_mode(options),
        SENTRY_APP_HANG_MODE_FLAMEGRAPH);
    // Out of range: the snapshot, the default.
    sentry_options_set_app_hang_mode(options, (sentry_app_hang_mode_t)7);
    TEST_CHECK_INT_EQUAL(sentry_options_get_app_hang_mode(options),
        SENTRY_APP_HANG_MODE_SNAPSHOT);
    sentry_options_set_app_hang_mode(options, SENTRY_APP_HANG_MODE_FLAMEGRAPH);
    sentry_options_set_app_hang_sampling_threshold(options, 0);
    TEST_CHECK_INT_EQUAL(
        sentry_options_get_app_hang_sampling_threshold(options),
        SENTRY_APP_HANG_MIN_SAMPLING_THRESHOLD_MS);
    sentry_options_set_app_hang_sampling_interval(options, 1);
    TEST_CHECK_INT_EQUAL(sentry_options_get_app_hang_sampling_interval(options),
        SENTRY_APP_HANG_MIN_SAMPLING_INTERVAL_MS);

    sentry_options_free(options);
}

typedef struct {
    long seen;
    long has_stacktrace;
    long has_flamegraph;
    long has_threads;
    long flamegraph_samples;
    long in_app_frames;
    unsigned long long hang_ms;
    char filename[64];
    char content_type[64];
} flamegraph_result_t;

static void
read_flamegraph(flamegraph_result_t *result, sentry_value_t attachment)
{
    result->has_flamegraph = 1;
    snprintf(result->filename, sizeof(result->filename), "%s",
        sentry__attachment_get_filename(attachment));
    const char *content_type = sentry__attachment_get_content_type(attachment);
    snprintf(result->content_type, sizeof(result->content_type), "%s",
        content_type ? content_type : "");
    size_t len = 0;
    const char *bytes = sentry__attachment_get_bytes(attachment, &len);
    sentry_value_t graph = sentry_value_from_json(bytes, len);
    sentry_value_t nodes = sentry_value_get_by_key(graph, "nodes");
    sentry_value_t roots = sentry_value_get_by_key(
        sentry_value_get_by_index(sentry_value_get_by_key(graph, "trees"), 0),
        "roots");
    for (size_t i = 0; i < sentry_value_get_length(roots); i++) {
        sentry_value_t root = sentry_value_get_by_index(nodes,
            (size_t)sentry_value_as_int32(sentry_value_get_by_index(roots, i)));
        result->flamegraph_samples += sentry_value_as_int32(
            sentry_value_get_by_key(root, "sample_count"));
    }
    sentry_value_t frames = sentry_value_get_by_key(graph, "frames");
    for (size_t i = 0; i < sentry_value_get_length(frames); i++) {
        if (sentry_value_is_true(sentry_value_get_by_key(
                sentry_value_get_by_index(frames, i), "in_app"))) {
            result->in_app_frames++;
        }
    }
    sentry_value_decref(graph);
}

static sentry_value_t
flamegraph_before_send(sentry_value_t event, sentry_hint_t *hint, void *data)
{
    flamegraph_result_t *result = data;
    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(event, "exception"), "values"),
        0);
    result->has_stacktrace
        = !sentry_value_is_null(sentry_value_get_by_key(exc, "stacktrace"));
    result->has_threads
        = !sentry_value_is_null(sentry_value_get_by_key(event, "threads"));
    sscanf(sentry_value_as_string(sentry_value_get_by_key(exc, "value")),
        "App hung for at least %llu ms.", &result->hang_ms);
    sentry_value_t attachments = sentry_hint_get_attachments(hint);
    for (size_t i = 0; i < sentry_value_get_length(attachments); i++) {
        sentry_value_t attachment = sentry_value_get_by_index(attachments, i);
        const char *type = sentry__attachment_get_type(attachment);
        if (type && strcmp(type, SENTRY_ATTACHMENT_TYPE_FLAMEGRAPH) == 0) {
            read_flamegraph(result, attachment);
        }
    }
    sentry__atomic_store(&result->seen, 1);
    sentry_value_decref(event);
    return sentry_value_new_null();
}

static void
init_flamegraphs_with_mode(flamegraph_result_t *result, uint64_t timeout_ms,
    uint64_t threshold_ms, uint64_t interval_ms,
    sentry__app_hang_stackwalk_fn stackwalk,
    sentry_thread_stackwalk_mode_t stackwalk_mode)
{
    memset(result, 0, sizeof(*result));
    sentry__atomic_store(&g_fake_stackwalks, 0);
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(stackwalk);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, flamegraph_before_send, result);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, timeout_ms);
    sentry_options_set_app_hang_mode(options, SENTRY_APP_HANG_MODE_FLAMEGRAPH);
    sentry_options_set_app_hang_sampling_threshold(options, threshold_ms);
    sentry_options_set_app_hang_sampling_interval(options, interval_ms);
    sentry_options_set_app_hang_thread_stackwalk_mode(options, stackwalk_mode);
    sentry_init(options);
}

static void
init_flamegraphs(flamegraph_result_t *result, uint64_t timeout_ms,
    uint64_t threshold_ms, uint64_t interval_ms,
    sentry__app_hang_stackwalk_fn stackwalk)
{
    init_flamegraphs_with_mode(result, timeout_ms, threshold_ms, interval_ms,
        stackwalk, SENTRY_THREAD_STACKWALK_MODE_SINGLE);
}

static void
init_with_flamegraphs(flamegraph_result_t *result, uint64_t timeout_ms,
    sentry__app_hang_stackwalk_fn stackwalk)
{
    init_flamegraphs(result, timeout_ms, 10, 10, stackwalk);
}

// Under valgrind or sanitizers the first sample can come late: wait for it,
// not for a fixed time.
static void
wait_for_first_sample(void)
{
    for (int i = 0; i < 200 && !sentry__atomic_fetch(&g_fake_stackwalks); i++) {
        sleep_ms(5);
    }
}

static void
wait_for_event(flamegraph_result_t *result, int max_ms, bool heartbeat)
{
    for (int i = 0; i < max_ms / 5 && !sentry__atomic_fetch(&result->seen);
        i++) {
        if (heartbeat) {
            sentry_app_hang_heartbeat();
        }
        sleep_ms(5);
    }
}

// Freezes the whole "process" for `ms`, as system sleep or a debugger break
// does: the watchdog stops, and this thread sends no heartbeats meanwhile.
static void
freeze_process(int ms)
{
    sentry__app_hang_monitor_freeze(true);
    sleep_ms(ms);
    sentry__app_hang_monitor_freeze(false);
}

SENTRY_TEST(app_hang_freeze_is_not_a_hang)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    g_app_hang_seen = 0;
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(fake_stackwalk);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, capture_before_send, NULL);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 200);
    sentry_init(options);

    // Frozen for five timeouts after a heartbeat. Once resumed, the app's next
    // heartbeat comes a little later, as a sleep it was in finishes.
    sentry_app_hang_heartbeat();
    freeze_process(1000);
    sleep_ms(50);
    for (int i = 0; i < 20; i++) {
        sentry_app_hang_heartbeat();
        sleep_ms(10);
    }
    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 0);

    // A hang after the resume is still reported.
    for (int i = 0; i < 300 && !sentry__atomic_fetch(&g_app_hang_seen); i++) {
        sleep_ms(10);
    }
    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 1);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_debugger_attached_is_not_a_hang)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#endif
    g_app_hang_seen = 0;
    sentry__app_hang_latch_reset();
    sentry__app_hang_monitor_set_stackwalk_fn(fake_stackwalk);
    sentry__app_hang_monitor_set_debugger_attached(1);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(options, capture_before_send, NULL);
    sentry_options_set_enable_app_hang_tracking(options, 1);
    sentry_options_set_app_hang_timeout(options, 50);
    sentry_init(options);

    // Stopped at a breakpoint for six timeouts.
    sentry_app_hang_heartbeat();
    sleep_ms(300);
    TEST_CHECK(sentry__atomic_fetch(&g_app_hang_seen) == 0);

    sentry_close();
    sentry__app_hang_monitor_set_debugger_attached(-1);
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_freeze_is_not_a_hang)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    flamegraph_result_t result;
    init_with_flamegraphs(&result, 500, fake_stackwalk);

    // As in `app_hang_freeze_is_not_a_hang`, now sampling from 10 ms.
    sentry_app_hang_heartbeat();
    freeze_process(1000);
    sleep_ms(50);
    for (int i = 0; i < 20; i++) {
        sentry_app_hang_heartbeat();
        sleep_ms(10);
    }
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);

    // A hang after the resume is still reported.
    wait_for_event(&result, 5000, false);
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.hang_ms >= 500);
    TEST_CHECK(result.hang_ms < 1000);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_freeze_while_sampling_is_not_a_hang)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    flamegraph_result_t result;
    init_with_flamegraphs(&result, 500, fake_stackwalk);

    // Frozen while a slow stretch is already being sampled: the samples span
    // the freeze and are dropped.
    sentry_app_hang_heartbeat();
    wait_for_first_sample();
    freeze_process(1000);
    sleep_ms(50);
    for (int i = 0; i < 20; i++) {
        sentry_app_hang_heartbeat();
        sleep_ms(10);
    }
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_at_timeout)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    flamegraph_result_t result;
    // A 500 ms timeout leaves room for coarse timers (macOS CI runners).
    init_with_flamegraphs(&result, 500, fake_stackwalk);

    // Sampled from the threshold (10 ms) and reported at the timeout, while
    // the hang goes on, as the snapshot is without flamegraphs.
    sentry_app_hang_heartbeat();
    wait_for_event(&result, 5000, false);

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.has_flamegraph);
    TEST_CHECK(!result.has_stacktrace);
    TEST_CHECK_STRING_EQUAL(result.filename, "flamegraph.json");
    TEST_CHECK_STRING_EQUAL(result.content_type, "application/json");
    TEST_CHECK(result.flamegraph_samples >= 2);
    TEST_CHECK(result.hang_ms >= 500);
    // Not held back until the hang ends, which it never does.
    TEST_CHECK(result.hang_ms < 3000);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_ignores_all_threads)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // A flamegraph event describes the hung thread only: asking for all
    // threads adds no `threads` list.
    flamegraph_result_t result;
    init_flamegraphs_with_mode(
        &result, 100, 10, 10, fake_stackwalk, SENTRY_THREAD_STACKWALK_MODE_ALL);

    sentry_app_hang_heartbeat();
    wait_for_event(&result, 5000, false);

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.has_flamegraph);
    TEST_CHECK(!result.has_threads);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_drops_short_hang)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    flamegraph_result_t result;
    init_with_flamegraphs(&result, 2000, fake_stackwalk);

    // Sampled, but shorter than the timeout.
    sentry_app_hang_heartbeat();
    wait_for_first_sample();
    wait_for_event(&result, 300, true);
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);
    TEST_CHECK(sentry__atomic_fetch(&g_fake_stackwalks) > 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_pause_drops_samples)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    flamegraph_result_t result;
    // Without the pause, this hang would be reported at the 1 s timeout, which
    // a late wake-up on a slow machine cannot reach before the pause.
    init_with_flamegraphs(&result, 1000, fake_stackwalk);

    sentry_app_hang_heartbeat();
    wait_for_first_sample();
    sentry_app_hang_pause();
    // Past the timeout: a hang that was not dropped would have been sent.
    sleep_ms(1500);
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

static long g_failing_stackwalks;

// Fails a number of times, as for a thread in uninterruptible sleep, then
// answers.
static size_t
failing_then_fake_stackwalk(uint64_t tid, void **ips, size_t max)
{
    if (sentry__atomic_fetch_and_add(&g_failing_stackwalks, -1) > 0) {
        return 0;
    }
    return fake_stackwalk(tid, ips, max);
}

SENTRY_TEST(app_hang_flamegraph_waits_for_a_sample)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // No sample works until well past the 50 ms timeout (a sample every
    // 10 ms). The hang is not given up on: it is reported once one works.
    sentry__atomic_store(&g_failing_stackwalks, 15);
    flamegraph_result_t result;
    init_with_flamegraphs(&result, 50, failing_then_fake_stackwalk);

    sentry_app_hang_heartbeat();
    wait_for_event(&result, 5000, false);

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.has_flamegraph);
    TEST_CHECK(result.flamegraph_samples >= 1);
    TEST_CHECK(result.hang_ms >= 100);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_retries_first_sample_with_long_interval)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // The first sample fails. With an interval of "never", the next try must
    // still come soon, as a failed snapshot is retried.
    sentry__atomic_store(&g_failing_stackwalks, 1);
    flamegraph_result_t result;
    init_flamegraphs(&result, 100, 10, UINT64_MAX, failing_then_fake_stackwalk);

    sentry_app_hang_heartbeat();
    wait_for_event(&result, 5000, false);

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.flamegraph_samples >= 1);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_close_stops_sampling)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    flamegraph_result_t result;
    init_with_flamegraphs(&result, 60000, fake_stackwalk);

    sentry_app_hang_heartbeat();
    sleep_ms(100);
    // Sampling would run until the one-minute timeout: closing must not wait
    // for it.
    const uint64_t start = sentry__monotonic_time();
    sentry_close();
    TEST_CHECK(sentry__monotonic_time() - start < 2000);
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_threshold_above_timeout)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // A threshold past the timeout (here, one that would also overflow) is
    // lowered to the timeout: the hang is sampled and sent at the timeout.
    flamegraph_result_t result;
    init_flamegraphs(&result, 100, UINT64_MAX, 10, fake_stackwalk);

    sentry_app_hang_heartbeat();
    wait_for_event(&result, 5000, false);

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.has_flamegraph);
    TEST_CHECK(result.flamegraph_samples >= 1);
    TEST_CHECK(result.hang_ms >= 100);
    TEST_CHECK(result.hang_ms < 2000);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_huge_timeout)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // A timeout of "never" must not wrap around to "now".
    flamegraph_result_t result;
    init_flamegraphs(&result, UINT64_MAX, 10, 10, fake_stackwalk);

    sentry_app_hang_heartbeat();
    // A wrapped timeout would report right after the first sample.
    wait_for_first_sample();
    sleep_ms(300);
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);
    TEST_CHECK(sentry__atomic_fetch(&g_fake_stackwalks) > 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

SENTRY_TEST(app_hang_flamegraph_huge_interval)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // An interval of "never" takes one sample, not back-to-back samples.
    flamegraph_result_t result;
    init_flamegraphs(&result, 100, 10, UINT64_MAX, fake_stackwalk);

    sentry_app_hang_heartbeat();
    wait_for_event(&result, 5000, false);

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK_INT_EQUAL(result.flamegraph_samples, 1);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
}

#if SENTRY_APP_HANG_CAN_SAMPLE
SENTRY_THREAD_FN
heartbeat_once(void *arg)
{
    (void)arg;
    sentry_app_hang_heartbeat();
    return 0;
}
#endif

SENTRY_TEST(app_hang_flamegraph_thread_exits)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#else
    // The watched thread exits: sampling stops and nothing is sent, even
    // though the (fake) stackwalker would answer for it. The thread may be
    // sampled before it exits, if it is preempted past the 10 ms threshold:
    // only the event tells whether the exit was noticed.
    flamegraph_result_t result;
    init_flamegraphs(&result, 100, 10, 10, fake_stackwalk);

    sentry_threadid_t t;
    sentry__thread_spawn(&t, heartbeat_once, NULL);
    sentry__thread_join(t);
    sleep_ms(400);
    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 0);

    sentry_close();
    sentry__app_hang_monitor_set_stackwalk_fn(NULL);
#endif
}

#if defined(SENTRY_PLATFORM_MACOS)
static volatile long g_plain_spinning;
static void *g_spin_return_address;

// Spins in a frame of its own, after recording where it returns to: the raw
// return address the stackwalk must report for its caller's frame.
__attribute__((noinline)) static void
spin_in_helper(void)
{
    __atomic_store_n(
        &g_spin_return_address, __builtin_return_address(0), __ATOMIC_RELEASE);
    while (sentry__atomic_fetch(&g_plain_spinning)) {
        volatile int x = 0;
        for (int i = 0; i < 1000; i++) {
            x += i;
        }
    }
}

SENTRY_THREAD_FN
plain_spinner(void *arg)
{
    (void)arg;
    spin_in_helper();
    // Keeps the call above from becoming a tail call, which would leave no
    // return address into this function.
    __asm__ volatile("" ::: "memory");
    return 0;
}
#endif

SENTRY_TEST(app_hang_stackwalk_raw_return_addresses)
{
#if !defined(SENTRY_PLATFORM_MACOS)
    SKIP_TEST();
#else
    // The unwinder subtracts 1 from return addresses; the stackwalk adds it
    // back. The caller's frame must be the exact return address, on arm64 and
    // x86_64 alike.
    g_spin_return_address = NULL;
    sentry__atomic_store(&g_plain_spinning, 1);
    sentry_threadid_t thread;
    TEST_ASSERT(sentry__thread_spawn(&thread, plain_spinner, NULL) == 0);
    uint64_t tid = 0;
    pthread_threadid_np(thread, &tid);
    for (int i = 0;
        i < 500 && !__atomic_load_n(&g_spin_return_address, __ATOMIC_ACQUIRE);
        i++) {
        sleep_ms(2);
    }
    void *ips[64];
    const size_t n = sentry__thread_stackwalk(tid, ips, 64, 1000);
    sentry__atomic_store(&g_plain_spinning, 0);
    sentry__thread_join(thread);

    TEST_ASSERT(!!g_spin_return_address);
    TEST_MSG("return address: %p, frames: %zu", g_spin_return_address, n);
    bool found = false;
    for (size_t i = 1; i < n; i++) {
        found = found || ips[i] == g_spin_return_address;
    }
    TEST_CHECK(found);
#endif
}

SENTRY_TEST(app_hang_thread_state)
{
#if !SENTRY_HAS_THREAD_STACKWALK
    SKIP_TEST();
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    const uint64_t self = (uint64_t)syscall(SYS_gettid);
    TEST_CHECK(sentry__thread_state(self) == SENTRY_THREAD_RUNNABLE);
    // No such thread.
    TEST_CHECK(sentry__thread_state(0x7ffffff0) == SENTRY_THREAD_GONE);
    // The status file starts with the thread's name, which must not be read
    // as its state.
    char name[16] = { 0 };
    prctl(PR_GET_NAME, name, 0, 0, 0);
    prctl(PR_SET_NAME, "State: D", 0, 0, 0);
    TEST_CHECK(sentry__thread_state(self) == SENTRY_THREAD_RUNNABLE);
    prctl(PR_SET_NAME, name, 0, 0, 0);
    // A sampling signal the thread blocks stays pending. qemu-user renumbers
    // real-time signals between guest and host, so `SigPnd` shows another bit
    // there. Android has `sigtimedwait` only from API 23.
#    if !defined(__ANDROID_API__) || __ANDROID_API__ >= 23
    if (!getenv("TEST_QEMU")) {
        sigset_t sampling;
        sigset_t old;
        sigemptyset(&sampling);
        sigaddset(&sampling, SENTRY_APP_HANG_SIGNAL);
        pthread_sigmask(SIG_BLOCK, &sampling, &old);
        syscall(SYS_tgkill, getpid(), (pid_t)self, SENTRY_APP_HANG_SIGNAL);
        TEST_CHECK(sentry__thread_state(self) == SENTRY_THREAD_SIGNAL_PENDING);
        // Taken off the queue before unblocking: no handler may be installed.
        const struct timespec no_wait = { 0, 0 };
        TEST_CHECK(
            sigtimedwait(&sampling, NULL, &no_wait) == SENTRY_APP_HANG_SIGNAL);
        pthread_sigmask(SIG_SETMASK, &old, NULL);
        TEST_CHECK(sentry__thread_state(self) == SENTRY_THREAD_RUNNABLE);
    }
#    endif
#elif defined(SENTRY_PLATFORM_MACOS)
    uint64_t self = 0;
    pthread_threadid_np(NULL, &self);
    TEST_CHECK(sentry__thread_state(self) == SENTRY_THREAD_RUNNABLE);
    // No such thread: thread ids are never reused on macOS.
    TEST_CHECK(sentry__thread_state(UINT64_MAX) == SENTRY_THREAD_GONE);
    // A thread that exits after its port was kept for the next lookup.
    sentry__atomic_store(&g_plain_spinning, 1);
    sentry_threadid_t thread;
    TEST_ASSERT(sentry__thread_spawn(&thread, plain_spinner, NULL) == 0);
    uint64_t tid = 0;
    pthread_threadid_np(thread, &tid);
    TEST_CHECK(sentry__thread_state(tid) == SENTRY_THREAD_RUNNABLE);
    TEST_CHECK(sentry__thread_state(tid) == SENTRY_THREAD_RUNNABLE);
    sentry__atomic_store(&g_plain_spinning, 0);
    sentry__thread_join(thread);
    // The kernel removes the thread shortly after `pthread_join` returns.
    for (int i = 0; i < 200 && sentry__thread_state(tid) != SENTRY_THREAD_GONE;
        i++) {
        sleep_ms(5);
    }
    TEST_CHECK(sentry__thread_state(tid) == SENTRY_THREAD_GONE);
    sentry__thread_stackwalk_release();
#elif defined(SENTRY_PLATFORM_WINDOWS)
    TEST_CHECK(
        sentry__thread_state(GetCurrentThreadId()) == SENTRY_THREAD_RUNNABLE);
    // No such thread: Windows thread ids are multiples of 4.
    TEST_CHECK(sentry__thread_state(1) == SENTRY_THREAD_GONE);
    // A thread that exits while its handle is kept: the handle is signaled.
    sentry__atomic_store(&g_keep_spinning, 1);
    sentry_threadid_t thread;
    TEST_ASSERT(sentry__thread_spawn(&thread, spinner, NULL) == 0);
    const uint64_t tid = GetThreadId(thread);
    TEST_CHECK(sentry__thread_state(tid) == SENTRY_THREAD_RUNNABLE);
    sentry__thread_stackwalk_pin(tid);
    TEST_CHECK(sentry__thread_state(tid) == SENTRY_THREAD_RUNNABLE);
    sentry__atomic_store(&g_keep_spinning, 0);
    sentry__thread_join(thread);
    sentry__thread_free(&thread);
    TEST_CHECK(sentry__thread_state(tid) == SENTRY_THREAD_GONE);
    sentry__thread_stackwalk_release();
    // Pinning an id that no thread has: it stays gone, and is not opened
    // again (by then it could belong to a new thread).
    sentry__thread_stackwalk_pin(1);
    TEST_CHECK(sentry__thread_state(1) == SENTRY_THREAD_GONE);
    void *ip = NULL;
    TEST_CHECK(sentry__thread_stackwalk(1, &ip, 1, 0) == 0);
    sentry__thread_stackwalk_release();
#else
    TEST_CHECK(sentry__thread_state(1) == SENTRY_THREAD_RUNNABLE);
#endif
}

SENTRY_TEST(app_hang_flamegraph_end_to_end)
{
#if !SENTRY_APP_HANG_CAN_SAMPLE
    SKIP_TEST();
#endif
    // The real stackwalker on a spinning thread: the samples land in this
    // test executable, which is in-app. The 500 ms timeout leaves room for
    // slow samples under sanitizers (about 49 at the 10 ms interval).
    flamegraph_result_t result;
    sentry__atomic_store(&g_keep_spinning, 1);
    init_with_flamegraphs(&result, 500, NULL);

    sentry_threadid_t t;
    sentry__thread_spawn(&t, spinner, NULL);
    wait_for_event(&result, 5000, false);
    sentry__atomic_store(&g_keep_spinning, 0);
    sentry__thread_join(t);
    sentry_close();

    TEST_CHECK(sentry__atomic_fetch(&result.seen) == 1);
    TEST_CHECK(result.has_flamegraph);
    TEST_CHECK(result.in_app_frames >= 1);
    // Under valgrind, a sample can take longer than the whole sampling run.
    long min_samples = 2;
#if defined(SENTRY_PLATFORM_LINUX)
    const char *analyzer = getenv("RUN_ANALYZER");
    if (analyzer && strstr(analyzer, "valgrind")) {
        min_samples = 1;
    }
#endif
    TEST_CHECK(result.flamegraph_samples >= min_samples);
}
