#include "sentry_app_hang_monitor.h"

#include "sentry_alloc.h"
#include "sentry_app_hang_flamegraph.h"
#include "sentry_app_hang_latch.h"
#include "sentry_core.h"
#include "sentry_ftrace.h"
#include "sentry_logger.h"
#include "sentry_options.h"
#include "sentry_string.h"
#include "sentry_sync.h"
#include "sentry_thread_stackwalk.h"
#include "sentry_utils.h"

#include <stdio.h>
#include <string.h>

#if SENTRY_APP_HANG_CAN_SAMPLE
#    if defined(SENTRY_PLATFORM_MACOS)
#        include <mach-o/dyld.h>
#        include <pthread.h>
#        include <signal.h>
#    elif defined(SENTRY_PLATFORM_WINDOWS)
#        include <windows.h>
#    else
#        include <unistd.h>
#    endif
#endif

sentry_value_t
sentry__app_hang_make_event(void **ips, size_t frame_count, uint64_t freeze_ms)
{
    char value_buf[128];
    snprintf(value_buf, sizeof(value_buf), "App hung for at least %llu ms.",
        (unsigned long long)freeze_ms);

    sentry_value_t event = sentry_value_new_event();
    sentry_value_set_by_key(event, "level", sentry_value_new_string("error"));

    sentry_value_t message = sentry_value_new_object();
    sentry_value_set_by_key(
        message, "formatted", sentry_value_new_string(value_buf));
    sentry_value_set_by_key(event, "message", message);

    sentry_value_t exc = sentry_value_new_exception("AppHang", value_buf);

    sentry_value_t mechanism = sentry_value_new_object();
    sentry_value_set_by_key(
        mechanism, "type", sentry_value_new_string("AppHang"));
    sentry_value_set_by_key(mechanism, "handled", sentry_value_new_bool(true));
    sentry_value_set_by_key(
        mechanism, "synthetic", sentry_value_new_bool(true));
    sentry_value_set_by_key(exc, "mechanism", mechanism);

    // Without frames, Sentry fills in the stack trace from the flamegraph
    // attachment.
    if (frame_count > 0) {
        sentry_value_set_stacktrace(exc, ips, frame_count);
    }

    sentry_event_add_exception(event, exc);
    return event;
}

static sentry__app_hang_stackwalk_fn g_stackwalk_override = NULL;

void
sentry__app_hang_monitor_set_stackwalk_fn(sentry__app_hang_stackwalk_fn fn)
{
    g_stackwalk_override = fn;
}

// Everything below is the watchdog machinery, which only makes sense where a
// platform thread stackwalker exists. On other platforms the public start/stop
// are no-ops (see below) and these would be unused (which -Werror rejects), so
// they are compiled out entirely.
#if SENTRY_HAS_THREAD_STACKWALK

static bool g_running = false;
static sentry_threadid_t g_thread;
static sentry_mutex_t g_wait_mutex = SENTRY__MUTEX_INIT;
static sentry_cond_t g_wait_cond;
static uint64_t g_timeout_ms = 0;
static bool g_attach_all_threads = false;

// Waits up to `ms` for `sentry__app_hang_monitor_stop`. Checking the flag under
// the lock that `stop` takes to signal means a stop is never missed.
static void
watchdog_wait(uint64_t ms)
{
    // Windows takes the timeout as a 32-bit `DWORD`.
    const uint32_t wait_ms = ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
    sentry__mutex_lock(&g_wait_mutex);
    if (sentry__app_hang_is_active()) {
        sentry__cond_wait_timeout(&g_wait_cond, &g_wait_mutex, wait_ms);
    }
    sentry__mutex_unlock(&g_wait_mutex);
}

static size_t
stackwalk_thread(uint64_t tid, void **ips, size_t max, uint64_t timeout_ms)
{
    SENTRY_FTRACE_BEGIN("stackwalk_thread");
    // A test installs an override.
    const size_t n = g_stackwalk_override != NULL
        ? g_stackwalk_override(tid, ips, max)
        : sentry__thread_stackwalk(tid, ips, max, timeout_ms);
    SENTRY_FTRACE_COUNTER(n, "stackwalk_thread frames");
    SENTRY_FTRACE_END();
    return n;
}

#    if SENTRY_HAS_THREAD_LIST
static const char *
thread_name(const sentry_thread_info_t *threads, size_t count, uint64_t tid)
{
    for (size_t i = 0; i < count; i++) {
        if (threads[i].tid == tid) {
            return threads[i].name[0] ? threads[i].name : NULL;
        }
    }
    return NULL;
}

// Adds every thread except the watchdog to the event. The hung thread gets no
// stack trace: its stack is on the exception, which `thread_id` links to it.
static void
add_all_threads(sentry_value_t event, uint64_t hung_tid)
{
    sentry_thread_info_t *threads = sentry_malloc(
        sizeof(sentry_thread_info_t) * SENTRY_APP_HANG_MAX_THREADS);
    if (!threads) {
        SENTRY_DEBUG("app-hang: failed to allocate the thread list");
        return;
    }
    SENTRY_FTRACE_BEGIN("sentry__thread_list");
    const size_t count
        = sentry__thread_list(threads, SENTRY_APP_HANG_MAX_THREADS);
    SENTRY_FTRACE_END();
    if (count == 0) {
        SENTRY_DEBUG("app-hang: failed to list threads");
        sentry_free(threads);
        return;
    }

    sentry_value_t hung = sentry_value_new_thread(
        hung_tid, thread_name(threads, count, hung_tid));
    sentry_value_set_by_key(hung, "crashed", sentry_value_new_bool(true));
    sentry_value_t hung_id = sentry_value_get_by_key(hung, "id");
    sentry_value_incref(hung_id);
    sentry_value_t exc = sentry_value_get_by_index(
        sentry_value_get_by_key(
            sentry_value_get_by_key(event, "exception"), "values"),
        0);
    sentry_value_set_by_key(exc, "thread_id", hung_id);
    sentry_event_add_thread(event, hung);

    const uint64_t self_tid = sentry__current_tid();
    const uint64_t start = sentry__monotonic_time();
    const uint64_t deadline = start + SENTRY_APP_HANG_ALL_THREADS_BUDGET_MS;
    void *ips[SENTRY_APP_HANG_MAX_FRAMES];
    size_t walked = 0;
    for (size_t i = 0; i < count; i++) {
        const uint64_t tid = threads[i].tid;
        if (tid == hung_tid || tid == self_tid) {
            continue;
        }
        sentry_value_t thread = sentry_value_new_thread(
            tid, threads[i].name[0] ? threads[i].name : NULL);
        const uint64_t now = sentry__monotonic_time();
        if (now < deadline) {
            const uint64_t remaining = deadline - now;
            size_t n = stackwalk_thread(tid, ips, SENTRY_APP_HANG_MAX_FRAMES,
                remaining < SENTRY_APP_HANG_OTHER_THREAD_TIMEOUT_MS
                    ? remaining
                    : SENTRY_APP_HANG_OTHER_THREAD_TIMEOUT_MS);
            if (n > 0) {
                sentry_value_set_stacktrace(thread, ips, n);
                walked++;
            }
        }
        sentry_event_add_thread(event, thread);
    }
    SENTRY_DEBUGF("app-hang: walked %zu of %zu threads in %llu ms", walked,
        count, (unsigned long long)(sentry__monotonic_time() - start));
    sentry_free(threads);
}
#    endif

static bool
app_hang_capture(uint64_t hang_time_ms, uint64_t tid)
{
    SENTRY_FTRACE_BEGIN("app_hang_capture");
    void *ips[SENTRY_APP_HANG_MAX_FRAMES];
    size_t n = stackwalk_thread(tid, ips, SENTRY_APP_HANG_MAX_FRAMES,
        SENTRY_APP_HANG_HUNG_THREAD_TIMEOUT_MS);
    if (n == 0) {
        SENTRY_DEBUG("app-hang: no frames sampled, skipping event");
        SENTRY_FTRACE_END();
        return false;
    }
    SENTRY_FTRACE_BEGIN("sentry__app_hang_make_event");
    sentry_value_t event = sentry__app_hang_make_event(ips, n, hang_time_ms);
    SENTRY_FTRACE_END();
#    if SENTRY_HAS_THREAD_LIST
    if (g_attach_all_threads) {
        SENTRY_FTRACE_BEGIN("add_all_threads");
        add_all_threads(event, tid);
        SENTRY_FTRACE_END();
    }
#    endif
    SENTRY_FTRACE_BEGIN("sentry__capture_event");
    sentry__capture_event(event, NULL, NULL);
    SENTRY_FTRACE_END();
    SENTRY_FTRACE_END();
    return true;
}

#    if SENTRY_APP_HANG_CAN_SAMPLE
// Flamegraph sampling. Only the watchdog thread touches these after `start`.
static bool g_sampling = false;
static uint64_t g_threshold_ms = 0;
static uint64_t g_interval_ms = 0;
static sentry_app_hang_flamegraph_t *g_flamegraph = NULL;
// Frames in the main executable are in-app, as in the Cocoa SDK. Sentry's
// stack trace rules decide the rest.
static char *g_executable_name = NULL;
// The first sample of a hang: the event's stack trace if the flamegraph
// cannot be written.
static void *g_first_ips[SENTRY_APP_HANG_MAX_FRAMES];
static size_t g_first_count = 0;

static char *
main_executable_name(void)
{
#        if defined(SENTRY_PLATFORM_WINDOWS)
    wchar_t wpath[MAX_PATH];
    const DWORD wlen = GetModuleFileNameW(NULL, wpath, MAX_PATH);
    if (wlen == 0 || wlen >= MAX_PATH) {
        return NULL;
    }
    const wchar_t *wname = wpath;
    for (const wchar_t *c = wpath; *c; c++) {
        if (*c == L'\\' || *c == L'/') {
            wname = c + 1;
        }
    }
    return sentry__string_from_wstr(wname);
#        else
    char path[4096];
#            if defined(SENTRY_PLATFORM_MACOS)
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) != 0) {
        return NULL;
    }
#            else
    const ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (len <= 0) {
        return NULL;
    }
    path[len] = '\0';
#            endif
    const char *slash = strrchr(path, '/');
    return sentry__string_clone(slash ? slash + 1 : path);
#        endif
}

typedef enum {
    SAMPLING_HANG_ENDED,
    SAMPLING_TIMEOUT_REACHED,
    SAMPLING_PAUSED,
    SAMPLING_STOPPED,
    SAMPLING_THREAD_GONE,
} sampling_end_t;

// `a + b`, or the largest time if that overflows: options such as a huge
// `app_hang_timeout` must mean "never", not wrap around to "now".
static uint64_t
add_ms(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

// Samples the hung thread every interval into `g_flamegraph`, until the hang
// reaches `app_hang_timeout` with at least one sample, the hang ends,
// detection is paused, the watchdog stops, or the thread exits. A thread that
// cannot be sampled (e.g. in uninterruptible sleep) is sampled past the timeout
// until one sample works, as a failed snapshot is retried.
static sampling_end_t
sample_hang(uint64_t hb, uint64_t tid)
{
    SENTRY_DEBUG("app-hang: sampling the hung thread");
    sentry__app_hang_flamegraph_clear(g_flamegraph);
    g_first_count = 0;
    const uint64_t deadline = add_ms(hb, g_timeout_ms);
    uint64_t next = sentry__monotonic_time();
    for (;;) {
        void *ips[SENTRY_APP_HANG_MAX_FRAMES];
        size_t n = 0;
        switch (sentry__thread_state(tid)) {
        case SENTRY_THREAD_GONE:
            return SAMPLING_THREAD_GONE;
        case SENTRY_THREAD_UNINTERRUPTIBLE:
            // The sample's signal would only arrive when the wait ends.
            break;
        case SENTRY_THREAD_RUNNABLE:
            n = stackwalk_thread(tid, ips, SENTRY_APP_HANG_MAX_FRAMES,
                SENTRY_APP_HANG_SAMPLE_TIMEOUT_MS);
            break;
        }
        if (n > 0) {
            if (g_first_count == 0) {
                memcpy(g_first_ips, ips, n * sizeof(void *));
                g_first_count = n;
            }
            SENTRY_FTRACE_BEGIN("sentry__app_hang_flamegraph_add_sample");
            sentry__app_hang_flamegraph_add_sample(g_flamegraph, ips, n);
            SENTRY_FTRACE_END();
        }
        next = add_ms(next, g_interval_ms);
        const uint64_t sampled_at = sentry__monotonic_time();
        if (next < sampled_at) {
            // A sample took longer than the interval: start the next interval
            // now, rather than sampling back to back to catch up.
            next = add_ms(sampled_at, g_interval_ms);
        }
        if (sentry__app_hang_flamegraph_sample_count(g_flamegraph) == 0) {
            // Retry a failed first sample at least as often as a failed
            // snapshot is retried, whatever the interval.
            const uint64_t retry = add_ms(sampled_at, SENTRY_APP_HANG_POLL_MS);
            next = next < retry ? next : retry;
        }
        for (;;) {
            if (!sentry__app_hang_is_active()) {
                return SAMPLING_STOPPED;
            }
            const sentry_app_hang_latch_t latch
                = sentry__app_hang_current_latch();
            if (latch.target_tid != tid || latch.last_heartbeat_ms != hb) {
                return SAMPLING_HANG_ENDED;
            }
            if (sentry__app_hang_is_paused()) {
                return SAMPLING_PAUSED;
            }
            const uint64_t now = sentry__monotonic_time();
            const bool sampled
                = sentry__app_hang_flamegraph_sample_count(g_flamegraph) > 0;
            if (now >= deadline && sampled) {
                return SAMPLING_TIMEOUT_REACHED;
            }
            if (now >= next) {
                break;
            }
            // Wake at the timeout if it comes before the next sample.
            const uint64_t wake = sampled && deadline < next ? deadline : next;
            SENTRY_FTRACE_BEGIN("watchdog_wait");
            watchdog_wait(wake > now ? wake - now : 1);
            SENTRY_FTRACE_END();
        }
    }
}

static void
send_sampled_hang(uint64_t tid, uint64_t hang_time_ms)
{
    SENTRY_FTRACE_BEGIN("send_sampled_hang");
    if (sentry__app_hang_flamegraph_sample_count(g_flamegraph) == 0) {
        SENTRY_DEBUG("app-hang: no frames sampled, skipping event");
        SENTRY_FTRACE_END();
        return;
    }
    SENTRY_FTRACE_BEGIN("sentry_get_modules_list");
    sentry_value_t modules = sentry_get_modules_list();
    SENTRY_FTRACE_END();
    size_t len = 0;
    SENTRY_FTRACE_BEGIN("sentry__app_hang_flamegraph_to_json");
    char *json = sentry__app_hang_flamegraph_to_json(g_flamegraph, tid, modules,
        (const char *const *)&g_executable_name, g_executable_name ? 1 : 0,
        &len);
    SENTRY_FTRACE_END();
    sentry_value_decref(modules);
    SENTRY_DEBUGF("app-hang: %zu samples, %zu nodes, %zu frames%s",
        sentry__app_hang_flamegraph_sample_count(g_flamegraph),
        sentry__app_hang_flamegraph_node_count(g_flamegraph),
        sentry__app_hang_flamegraph_frame_count(g_flamegraph),
        sentry__app_hang_flamegraph_is_truncated(g_flamegraph) ? " (truncated)"
                                                               : "");

    sentry_hint_t *hint = NULL;
    bool attached = false;
    if (json) {
        SENTRY_FTRACE_BEGIN("sentry_attachment_from_bytes");
        sentry_value_t attachment
            = sentry_attachment_from_bytes(json, len, "flamegraph.json");
        SENTRY_FTRACE_END();
        sentry_free(json);
        if (!sentry_value_is_null(attachment)) {
            sentry_attachment_set_type(
                attachment, SENTRY_ATTACHMENT_TYPE_FLAMEGRAPH);
            hint = sentry_hint_new();
            // Consumes the attachment, also on failure.
            const sentry_uuid_t id
                = sentry_hint_add_attachment(hint, attachment);
            attached = !sentry_uuid_is_nil(&id);
        }
    }

    // Sentry picks the event's stack trace from the flamegraph, so the event
    // goes without frames only when the flamegraph is attached. Otherwise the
    // first sample is the stack trace, as without sampling.
    SENTRY_FTRACE_BEGIN("sentry__app_hang_make_event");
    sentry_value_t event = attached
        ? sentry__app_hang_make_event(NULL, 0, hang_time_ms)
        : sentry__app_hang_make_event(g_first_ips, g_first_count, hang_time_ms);
    SENTRY_FTRACE_END();
#        if SENTRY_HAS_THREAD_LIST
    if (g_attach_all_threads) {
        SENTRY_FTRACE_BEGIN("add_all_threads");
        add_all_threads(event, tid);
        SENTRY_FTRACE_END();
    }
#        endif
    SENTRY_FTRACE_BEGIN("sentry__capture_event");
    sentry__capture_event(event, NULL, hint);
    SENTRY_FTRACE_END();
    SENTRY_FTRACE_END();
}

// Samples one hang and reports it, as the snapshot would be: once it reaches
// `app_hang_timeout`, while still hung.
static void
sample_and_report(sentry_app_hang_latch_t latch)
{
    const uint64_t hb = latch.last_heartbeat_ms;
    SENTRY_FTRACE_BEGIN("sample_hang");
    const sampling_end_t end = sample_hang(hb, latch.target_tid);
    SENTRY_FTRACE_END();
    switch (end) {
    case SAMPLING_HANG_ENDED:
        // Before the timeout was seen: dropped, as the snapshot would be.
        SENTRY_DEBUG("app-hang: the hang ended before the timeout, dropping "
                     "samples");
        break;
    case SAMPLING_TIMEOUT_REACHED:
        send_sampled_hang(latch.target_tid,
            sentry__monotonic_time() - latch.last_heartbeat_ms);
        break;
    case SAMPLING_PAUSED:
        SENTRY_DEBUG("app-hang: paused while sampling, dropping samples");
        break;
    case SAMPLING_STOPPED:
        // Closing or crashing: the samples are lost, as a snapshot would be.
        break;
    case SAMPLING_THREAD_GONE:
        SENTRY_DEBUG("app-hang: the watched thread exited, dropping samples");
        break;
    }
}

static void
start_sampling(const sentry_options_t *options)
{
    if (options->app_hang_mode != SENTRY_APP_HANG_MODE_FLAMEGRAPH) {
        return;
    }
    g_threshold_ms = options->app_hang_sampling_threshold;
    if (g_threshold_ms > g_timeout_ms) {
        // Sampling would start after the hang is due to be reported.
        SENTRY_WARNF("app-hang: sampling threshold of %llu ms is above "
                     "`app_hang_timeout`, sampling from %llu ms",
            (unsigned long long)g_threshold_ms,
            (unsigned long long)g_timeout_ms);
        g_threshold_ms = g_timeout_ms;
    }
    g_interval_ms = options->app_hang_sampling_interval;
    // One sample per interval from the threshold to the timeout, each up to
    // SENTRY_APP_HANG_MAX_FRAMES deep.
    const uint64_t samples = g_timeout_ms > g_threshold_ms
        ? (g_timeout_ms - g_threshold_ms) / g_interval_ms + 1
        : 1;
    const size_t nodes = samples
            > SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES / SENTRY_APP_HANG_MAX_FRAMES
        ? SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES
        : (size_t)samples * SENTRY_APP_HANG_MAX_FRAMES;
    g_flamegraph = sentry__app_hang_flamegraph_new(
        nodes, SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES);
    if (!g_flamegraph) {
        SENTRY_WARN("app-hang: failed to reserve the flamegraph, reporting "
                    "hangs without one");
        return;
    }
    g_executable_name = main_executable_name();
    g_sampling = true;
}

static void
stop_sampling(void)
{
    g_sampling = false;
    sentry__app_hang_flamegraph_free(g_flamegraph);
    g_flamegraph = NULL;
    sentry_free(g_executable_name);
    g_executable_name = NULL;
}
#    endif

// How long the watchdog waits before checking the heartbeat again.
static uint64_t
next_wait_ms(uint64_t last_fired_hb)
{
#    if SENTRY_APP_HANG_CAN_SAMPLE
    if (g_sampling && !sentry__app_hang_is_paused()) {
        // Wake up when sampling should start, not up to a poll interval later.
        const uint64_t hb = sentry__app_hang_current_latch().last_heartbeat_ms;
        if (hb != 0 && hb != last_fired_hb) {
            const uint64_t start_at = add_ms(hb, g_threshold_ms);
            const uint64_t now = sentry__monotonic_time();
            if (start_at <= now) {
                return 1;
            }
            if (start_at - now < SENTRY_APP_HANG_POLL_MS) {
                return start_at - now;
            }
        }
    }
#    else
    (void)last_fired_hb;
#    endif
    return SENTRY_APP_HANG_POLL_MS;
}

#    if SENTRY_APP_HANG_CAN_SAMPLE && defined(SENTRY_PLATFORM_MACOS)
// The watchdog suspends the hung thread for each sample. A signal handler that
// ran on the watchdog meanwhile could wait on a lock the suspended thread
// holds, so asynchronous signals go to other threads. Faults stay unblocked,
// so a crash on the watchdog is still reported.
static void
block_async_signals(void)
{
    sigset_t set;
    sigfillset(&set);
    const int faults[]
        = { SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGABRT, SIGSYS };
    for (size_t i = 0; i < sizeof(faults) / sizeof(faults[0]); i++) {
        sigdelset(&set, faults[i]);
    }
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}
#    endif

SENTRY_THREAD_FN
worker(void *arg)
{
    sentry__thread_setname(sentry__current_thread(), "watchdog");

    (void)arg;
#    if SENTRY_APP_HANG_CAN_SAMPLE && defined(SENTRY_PLATFORM_MACOS)
    block_async_signals();
#    endif
    uint64_t last_fired_hb = 0;
    while (sentry__app_hang_is_active()) {
        watchdog_wait(next_wait_ms(last_fired_hb));

        if (!sentry__app_hang_is_active()) {
            break;
        }
        if (sentry__app_hang_is_paused()) {
            continue;
        }

        const sentry_app_hang_latch_t latch = sentry__app_hang_current_latch();
        uint64_t now = sentry__monotonic_time();
#    if SENTRY_APP_HANG_CAN_SAMPLE
        if (g_sampling) {
            if (sentry__app_hang_should_capture(latch.last_heartbeat_ms, now,
                    g_threshold_ms, last_fired_hb)) {
                sample_and_report(latch);
                last_fired_hb = latch.last_heartbeat_ms;
            }
            continue;
        }
#    endif
        if (sentry__app_hang_should_capture(
                latch.last_heartbeat_ms, now, g_timeout_ms, last_fired_hb)) {
            // Bail if disarmed. Keeps duplicate reporting window minimal
            if (!sentry__app_hang_is_active()) {
                break;
            }
            if (sentry__app_hang_is_paused()) {
                continue;
            }
            // Only mark this freeze as fired when an event was actually
            // captured. A transient stackwalk failure (0 frames) must not
            // suppress retries while the thread remains stuck.
            if (app_hang_capture(
                    now - latch.last_heartbeat_ms, latch.target_tid)) {
                last_fired_hb = latch.last_heartbeat_ms;
            }
        }
    }
    return 0;
}

int
sentry__app_hang_monitor_start(const sentry_options_t *options)
{
    if (g_running || !options) {
        return 0;
    }

    g_timeout_ms = options->app_hang_timeout;
    g_attach_all_threads = options->app_hang_thread_stackwalk_mode
        == SENTRY_THREAD_STACKWALK_MODE_ALL;
#    if !SENTRY_HAS_THREAD_LIST
    if (g_attach_all_threads) {
        SENTRY_WARN("app-hang: attaching all threads is not supported on this "
                    "platform");
        g_attach_all_threads = false;
    }
#    endif
#    if SENTRY_APP_HANG_CAN_SAMPLE
    start_sampling(options);
#    else
    if (options->app_hang_mode == SENTRY_APP_HANG_MODE_FLAMEGRAPH) {
        SENTRY_WARN("app-hang: flamegraphs are not supported on this platform "
                    "yet, reporting hangs without them");
    }
#    endif
    sentry__cond_init(&g_wait_cond);
    // Arm before spawning: the worker uses is_active() as its run condition, so
    // it must already be true when the new thread first evaluates the loop.
    sentry__app_hang_set_active(true);
    if (sentry__thread_spawn(&g_thread, worker, NULL) != 0) {
        sentry__app_hang_set_active(false);
        sentry__cond_free(&g_wait_cond);
#    if SENTRY_APP_HANG_CAN_SAMPLE
        stop_sampling();
#    endif
        SENTRY_WARN("app-hang: failed to spawn watchdog thread");
        return 1;
    }

    g_running = true;
    SENTRY_DEBUG("app-hang watchdog started");
    return 0;
}

void
sentry__app_hang_monitor_stop(void)
{
    if (!g_running) {
        return;
    }
    sentry__app_hang_set_active(false);
    sentry__mutex_lock(&g_wait_mutex);
    sentry__cond_wake(&g_wait_cond);
    sentry__mutex_unlock(&g_wait_mutex);
    sentry__thread_join(g_thread);
    sentry__thread_free(&g_thread);
    sentry__cond_free(&g_wait_cond);
    sentry__app_hang_latch_reset();
#    if SENTRY_APP_HANG_CAN_SAMPLE
    stop_sampling();
#    endif
    g_running = false;
    // g_timeout_ms and g_attach_all_threads are intentionally NOT cleared here:
    // the worker (now joined) is their only reader, and start() always re-sets
    // them.
    SENTRY_DEBUG("app-hang watchdog stopped");
}

#else // !SENTRY_HAS_THREAD_STACKWALK

// No thread stackwalker on this platform: a fired hang could only produce
// frameless events, so the watchdog is never started and stop is a no-op.
int
sentry__app_hang_monitor_start(const sentry_options_t *options)
{
    (void)options;
    SENTRY_DEBUG(
        "app-hang: no thread stackwalker for this platform, not starting");
    return 0;
}

void
sentry__app_hang_monitor_stop(void)
{
}

#endif // SENTRY_HAS_THREAD_STACKWALK
