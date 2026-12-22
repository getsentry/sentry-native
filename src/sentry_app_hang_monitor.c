#include "sentry_app_hang_monitor.h"

#include "sentry_alloc.h"
#include "sentry_app_hang_flamegraph.h"
#include "sentry_app_hang_latch.h"
#include "sentry_core.h"
#include "sentry_logger.h"
#include "sentry_options.h"
#include "sentry_path.h"
#include "sentry_string.h"
#include "sentry_sync.h"
#include "sentry_thread_stackwalk.h"
#include "sentry_utils.h"

#include <stdio.h>
#include <string.h>

#if defined(SENTRY_PLATFORM_WINDOWS)
#    include <windows.h>
#elif defined(SENTRY_PLATFORM_DARWIN)
#    include <sys/sysctl.h>
#    include <unistd.h>
#endif

#if SENTRY_APP_HANG_CAN_SAMPLE && defined(SENTRY_PLATFORM_MACOS)
#    include <pthread.h>
#    include <signal.h>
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

    sentry_value_t modules = sentry_get_modules_list();
    if (!sentry_value_is_null(modules)) {
        sentry_value_set_by_key(
            event, "debug_meta", sentry__app_hang_make_debug_meta(modules));
        sentry_value_decref(modules);
    }
    return event;
}

sentry_value_t
sentry__app_hang_make_debug_meta(sentry_value_t modules)
{
    sentry_value_t images = sentry_value_new_list();
    const size_t count = sentry_value_get_length(modules);
    for (size_t i = 0; i < count; i++) {
        sentry_value_t module = sentry_value_get_by_index(modules, i);
        if (sentry__app_hang_module_has_debug_id(module)) {
            sentry_value_append(images, sentry_value_incref(module));
        }
    }
    sentry_value_freeze(images);
    sentry_value_t debug_meta = sentry_value_new_object();
    sentry_value_set_by_key(debug_meta, "images", images);
    return debug_meta;
}

static sentry__app_hang_stackwalk_fn g_stackwalk_override = NULL;

void
sentry__app_hang_monitor_set_stackwalk_fn(sentry__app_hang_stackwalk_fn fn)
{
    g_stackwalk_override = fn;
}

static long g_debugger_override = -1;

void
sentry__app_hang_monitor_set_debugger_attached(long attached)
{
    sentry__atomic_store(&g_debugger_override, attached);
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
// When the watchdog last resumed from a freeze of the whole process: system
// sleep, a debugger break, a suspended process or VM. Time before it is not
// hang time. Only the watchdog thread uses it.
static uint64_t g_resumed_at = 0;

// Waits up to `ms` for `sentry__app_hang_monitor_stop`. Checking the flag under
// the lock that `stop` takes to signal means a stop is never missed. Returns
// the time after the wait: a wait that ended far later than asked means the
// whole process was frozen, this thread included.
static uint64_t
watchdog_wait(uint64_t ms)
{
    // Windows takes the timeout as a 32-bit `DWORD`.
    const uint32_t wait_ms = ms > UINT32_MAX ? UINT32_MAX : (uint32_t)ms;
    const uint64_t before = sentry__monotonic_time();
    sentry__mutex_lock(&g_wait_mutex);
    if (sentry__app_hang_is_active()) {
        sentry__cond_wait_timeout(&g_wait_cond, &g_wait_mutex, wait_ms);
    }
    sentry__mutex_unlock(&g_wait_mutex);
    const uint64_t now = sentry__monotonic_time();
    if (now - before
        > (uint64_t)wait_ms + SENTRY_APP_HANG_FREEZE_TOLERANCE_MS) {
        SENTRY_DEBUGF("app-hang: resumed after %llu ms frozen, not counted as "
                      "hang time",
            (unsigned long long)(now - before - wait_ms));
        g_resumed_at = now;
    }
    return now;
}

void
sentry__app_hang_monitor_freeze(bool frozen)
{
    // The watchdog needs this lock to finish a wait, so holding it stops the
    // watchdog as a freeze of the whole process would.
    if (frozen) {
        sentry__mutex_lock(&g_wait_mutex);
    } else {
        sentry__mutex_unlock(&g_wait_mutex);
    }
}

// Whether the process resumed from a freeze less than `limit` ago, after the
// heartbeat: a hang must then last `limit` again, counted from the resume.
static bool
resumed_within(uint64_t hb, uint64_t now, uint64_t limit)
{
    return g_resumed_at > hb && now - g_resumed_at < limit;
}

// When a hang that started with heartbeat `hb` started to count.
static uint64_t
hang_start(uint64_t hb)
{
    return g_resumed_at > hb ? g_resumed_at : hb;
}

// A hang while a debugger is attached is most likely a breakpoint or a step.
static bool
debugger_attached(void)
{
    const long override = sentry__atomic_fetch(&g_debugger_override);
    if (override >= 0) {
        return override != 0;
    }
#    if defined(SENTRY_PLATFORM_WINDOWS)
    return IsDebuggerPresent() != 0;
#    elif defined(SENTRY_PLATFORM_DARWIN)
    struct kinfo_proc info;
    memset(&info, 0, sizeof(info));
    int mib[] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
    size_t size = sizeof(info);
    return sysctl(mib, sizeof(mib) / sizeof(mib[0]), &info, &size, NULL, 0) == 0
        && (info.kp_proc.p_flag & P_TRACED) != 0;
#    elif defined(SENTRY_PLATFORM_LINUX)
    FILE *status = fopen("/proc/self/status", "r");
    if (!status) {
        return false;
    }
    char line[256];
    long tracer = 0;
    while (fgets(line, sizeof(line), status)) {
        if (sscanf(line, "TracerPid: %ld", &tracer) == 1) {
            break;
        }
    }
    fclose(status);
    return tracer != 0;
#    else
    return false;
#    endif
}

static size_t
stackwalk_thread(uint64_t tid, void **ips, size_t max, uint64_t timeout_ms)
{
    // A test installs an override.
    return g_stackwalk_override != NULL
        ? g_stackwalk_override(tid, ips, max)
        : sentry__thread_stackwalk(tid, ips, max, timeout_ms);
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
    const size_t count
        = sentry__thread_list(threads, SENTRY_APP_HANG_MAX_THREADS);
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
            size_t n = sentry__thread_state(tid) == SENTRY_THREAD_SIGNAL_PENDING
                ? 0
                : stackwalk_thread(tid, ips, SENTRY_APP_HANG_MAX_FRAMES,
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
    void *ips[SENTRY_APP_HANG_MAX_FRAMES];
    size_t n = sentry__thread_state(tid) == SENTRY_THREAD_SIGNAL_PENDING
        ? 0
        : stackwalk_thread(tid, ips, SENTRY_APP_HANG_MAX_FRAMES,
              SENTRY_APP_HANG_HUNG_THREAD_TIMEOUT_MS);
    if (n == 0) {
        SENTRY_DEBUG("app-hang: no frames sampled, skipping event");
        return false;
    }
    sentry_value_t event = sentry__app_hang_make_event(ips, n, hang_time_ms);
#    if SENTRY_HAS_THREAD_LIST
    if (g_attach_all_threads) {
        add_all_threads(event, tid);
    }
#    endif
    sentry__capture_event(event, NULL, NULL);
    return true;
}

#    if SENTRY_APP_HANG_CAN_SAMPLE
// Flamegraph sampling. Only the watchdog thread touches these after `start`.
static bool g_sampling = false;
static uint64_t g_threshold_ms = 0;
static uint64_t g_interval_ms = 0;
static sentry_app_hang_flamegraph_t *g_flamegraph = NULL;
// Frames in the main executable are in-app, as in the Cocoa SDK.
static char *g_executable_name = NULL;
// The first sample of a hang: the event's stack trace if the flamegraph
// cannot be written.
static void *g_first_ips[SENTRY_APP_HANG_MAX_FRAMES];
static size_t g_first_count = 0;

static char *
main_executable_name(void)
{
    sentry_path_t *exe = sentry__path_current_exe();
    char *name = exe ? sentry__string_clone(sentry__path_filename(exe)) : NULL;
    sentry__path_free(exe);
    return name;
}

typedef enum {
    SAMPLING_HANG_ENDED,
    SAMPLING_TIMEOUT_REACHED,
    SAMPLING_PAUSED,
    SAMPLING_STOPPED,
    SAMPLING_THREAD_GONE,
    SAMPLING_FROZEN,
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
    const uint64_t deadline = add_ms(hang_start(hb), g_timeout_ms);
    const uint64_t resumed_at = g_resumed_at;
    uint64_t next = sentry__monotonic_time();
    for (;;) {
        void *ips[SENTRY_APP_HANG_MAX_FRAMES];
        size_t n = 0;
        switch (sentry__thread_state(tid)) {
        case SENTRY_THREAD_GONE:
            return SAMPLING_THREAD_GONE;
        case SENTRY_THREAD_UNINTERRUPTIBLE:
        case SENTRY_THREAD_SIGNAL_PENDING:
            // A new sample's signal would only arrive when the wait ends, or
            // behind the one still pending.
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
            sentry__app_hang_flamegraph_add_sample(g_flamegraph, ips, n);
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
            watchdog_wait(wake > now ? wake - now : 1);
            if (g_resumed_at != resumed_at) {
                return SAMPLING_FROZEN;
            }
        }
    }
}

static void
send_sampled_hang(uint64_t tid, uint64_t hang_time_ms)
{
    if (sentry__app_hang_flamegraph_sample_count(g_flamegraph) == 0) {
        SENTRY_DEBUG("app-hang: no frames sampled, skipping event");
        return;
    }
    sentry_value_t modules = sentry_get_modules_list();
    size_t len = 0;
    char *json = sentry__app_hang_flamegraph_to_json(
        g_flamegraph, tid, modules, g_executable_name, &len);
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
        sentry_value_t attachment
            = sentry_attachment_from_bytes(json, len, "flamegraph.json");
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
    sentry_value_t event = attached
        ? sentry__app_hang_make_event(NULL, 0, hang_time_ms)
        : sentry__app_hang_make_event(g_first_ips, g_first_count, hang_time_ms);
    sentry__capture_event(event, NULL, hint);
}

// Samples one hang and reports it, as the snapshot would be: once it reaches
// `app_hang_timeout`, while still hung. Returns false if the hang should be
// looked at again.
static bool
sample_and_report(sentry_app_hang_latch_t latch)
{
    const uint64_t hb = latch.last_heartbeat_ms;
    switch (sample_hang(hb, latch.target_tid)) {
    case SAMPLING_HANG_ENDED:
        // Before the timeout was seen: dropped, as the snapshot would be.
        SENTRY_DEBUG("app-hang: the hang ended before the timeout, dropping "
                     "samples");
        break;
    case SAMPLING_TIMEOUT_REACHED:
        send_sampled_hang(latch.target_tid,
            sentry__monotonic_time() - hang_start(latch.last_heartbeat_ms));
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
    case SAMPLING_FROZEN:
        // The samples may span the freeze: start over, from the resume.
        SENTRY_DEBUG("app-hang: frozen while sampling, dropping samples");
        return false;
    }
    return true;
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
    if (g_attach_all_threads) {
        // A flamegraph covers the whole hang, a walk of the other threads only
        // the moment it is reported: the two cannot be lined up.
        SENTRY_WARN("app-hang: attaching all threads is not supported in "
                    "flamegraph mode, reporting the hung thread only");
        g_attach_all_threads = false;
    }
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
        if (hb == 0 || hb == last_fired_hb) {
            // No heartbeat yet, or this freeze is already reported: a new
            // heartbeat must be seen before its sampling is due to start.
            return g_threshold_ms < SENTRY_APP_HANG_POLL_MS
                ? g_threshold_ms
                : SENTRY_APP_HANG_POLL_MS;
        }
        const uint64_t start_at = add_ms(hang_start(hb), g_threshold_ms);
        const uint64_t now = sentry__monotonic_time();
        if (start_at <= now) {
            return 1;
        }
        if (start_at - now < SENTRY_APP_HANG_POLL_MS) {
            return start_at - now;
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
    (void)arg;
#    if SENTRY_APP_HANG_CAN_SAMPLE && defined(SENTRY_PLATFORM_MACOS)
    block_async_signals();
#    endif
    uint64_t last_fired_hb = 0;
    while (sentry__app_hang_is_active()) {
        // The time right after the wait, which also notices a freeze: reading
        // it later could include a freeze that the wait did not see.
        const uint64_t now = watchdog_wait(next_wait_ms(last_fired_hb));

        if (!sentry__app_hang_is_active()) {
            break;
        }
#    if defined(SENTRY_PLATFORM_WINDOWS)
        const uint64_t watched_tid
            = sentry__app_hang_current_latch().target_tid;
        if (watched_tid) {
            sentry__thread_stackwalk_pin(watched_tid);
        }
#    endif
        if (sentry__app_hang_is_paused()) {
            continue;
        }

        const sentry_app_hang_latch_t latch = sentry__app_hang_current_latch();
        const uint64_t hb = latch.last_heartbeat_ms;
#    if SENTRY_APP_HANG_CAN_SAMPLE
        const uint64_t limit = g_sampling ? g_threshold_ms : g_timeout_ms;
#    else
        const uint64_t limit = g_timeout_ms;
#    endif
        if (resumed_within(hb, now, limit)
            || !sentry__app_hang_should_capture(
                hb, now, limit, last_fired_hb)) {
            continue;
        }
        if (debugger_attached()) {
            SENTRY_DEBUG("app-hang: a debugger is attached, not reporting "
                         "this hang");
            last_fired_hb = hb;
            continue;
        }
#    if SENTRY_APP_HANG_CAN_SAMPLE
        if (g_sampling) {
            if (sample_and_report(latch)) {
                last_fired_hb = hb;
            }
            continue;
        }
#    endif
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
        if (app_hang_capture(now - hang_start(hb), latch.target_tid)) {
            last_fired_hb = hb;
        }
    }
#    if defined(SENTRY_PLATFORM_MACOS) || defined(SENTRY_PLATFORM_WINDOWS)
    sentry__thread_stackwalk_release();
#    endif
    return 0;
}

int
sentry__app_hang_monitor_start(const sentry_options_t *options)
{
    if (g_running || !options) {
        return 0;
    }

    g_timeout_ms = options->app_hang_timeout;
    g_resumed_at = 0;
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

void
sentry__app_hang_monitor_freeze(bool frozen)
{
    (void)frozen;
}

#endif // SENTRY_HAS_THREAD_STACKWALK
