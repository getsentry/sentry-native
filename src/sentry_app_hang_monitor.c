#include "sentry_app_hang_monitor.h"

#include "sentry_alloc.h"
#include "sentry_app_hang_latch.h"
#include "sentry_core.h"
#include "sentry_logger.h"
#include "sentry_options.h"
#include "sentry_sync.h"
#include "sentry_thread_stackwalk.h"
#include "sentry_utils.h"
#include "sentry_value.h" // SPIKE: sentry__value_to_json

#include <stdio.h>
#include <string.h>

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

    sentry_value_set_stacktrace(exc, ips, frame_count);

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

    const uint64_t self_tid = sentry__app_hang_current_tid();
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

// ===== SPIKE (throwaway, never merge) =====================================
// Milestone 1 validation spike for hang flamegraphs. When SPIKE_SAMPLES > 0,
// the watchdog samples the hung thread SPIKE_SAMPLES times every
// SPIKE_INTERVAL_MS, prints timing stats to stderr, builds a flamegraph.json
// and sends it with the AppHang event. Static buffers, no care for allocation:
// this measures cost and validates the backend path, nothing more.
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_MACOS)
#        include <dlfcn.h>
#        include <stdlib.h>
#        include <time.h>

#        define SPIKE_MAX_SAMPLES 1000
#        define SPIKE_MAX_NODES 100000
#        define SPIKE_MAX_FRAMES 10000

typedef struct {
    size_t n;
    void *ips[SENTRY_APP_HANG_MAX_FRAMES];
} spike_sample_t;

typedef struct {
    uint32_t frame;
    uint32_t count;
    int32_t first_child;
    int32_t next_sibling;
} spike_node_t;

static spike_sample_t g_spike_samples[SPIKE_MAX_SAMPLES];
static uint64_t g_spike_ns[SPIKE_MAX_SAMPLES];
static spike_node_t g_spike_nodes[SPIKE_MAX_NODES];
static uintptr_t g_spike_frames[SPIKE_MAX_FRAMES];
static size_t g_spike_node_count;
static size_t g_spike_frame_count;
static int32_t g_spike_first_root;

static uint64_t
spike_env(const char *name, uint64_t def)
{
    const char *v = getenv(name);
    return v && *v ? strtoull(v, NULL, 10) : def;
}

static uint64_t
spike_clock_ns(clockid_t clock)
{
    struct timespec ts;
    clock_gettime(clock, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void
spike_sleep_until_ns(uint64_t deadline)
{
    for (;;) {
        uint64_t now = spike_clock_ns(CLOCK_MONOTONIC);
        if (now >= deadline) {
            return;
        }
        uint64_t d = deadline - now;
        struct timespec ts
            = { (time_t)(d / 1000000000ull), (long)(d % 1000000000ull) };
        nanosleep(&ts, NULL);
    }
}

// In-app, like Cocoa's `inAppIncludes`: a frame is in-app when the file name
// of its binary starts with one of the prefixes, case-insensitively.
// SPIKE_IN_APP is a comma-separated list; unset means the main executable;
// "none" turns the flag off.
#        include <ctype.h>
#        include <unistd.h>

static bool
spike_prefix_ci(const char *name, const char *prefix, size_t prefix_len)
{
    for (size_t i = 0; i < prefix_len; i++) {
        if (!name[i]
            || tolower((unsigned char)name[i])
                != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

static const char *
spike_basename(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// Returns -1 when the flag should not be sent, else 0 or 1.
static int
spike_in_app(const char *module_path)
{
    static char includes[1024];
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        const char *env = getenv("SPIKE_IN_APP");
        if (env) {
            snprintf(includes, sizeof(includes), "%s", env);
        } else {
            char exe[512];
            ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
            if (len > 0) {
                exe[len] = '\0';
                snprintf(includes, sizeof(includes), "%s", spike_basename(exe));
            }
        }
    }
    if (strcmp(includes, "none") == 0) {
        return -1;
    }
    if (!module_path) {
        return 0;
    }
    const char *name = spike_basename(module_path);
    for (const char *p = includes; *p;) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len && spike_prefix_ci(name, p, len)) {
            return 1;
        }
        p += len + (comma ? 1 : 0);
    }
    return 0;
}

static int
spike_cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static uint32_t
spike_frame_id(uintptr_t addr)
{
    for (size_t i = 0; i < g_spike_frame_count; i++) {
        if (g_spike_frames[i] == addr) {
            return (uint32_t)i;
        }
    }
    if (g_spike_frame_count == SPIKE_MAX_FRAMES) {
        return UINT32_MAX;
    }
    g_spike_frames[g_spike_frame_count] = addr;
    return (uint32_t)g_spike_frame_count++;
}

// Finds or adds the child of `parent` (-1: a root) for `frame`.
static int32_t
spike_child(int32_t parent, uint32_t frame)
{
    int32_t *link
        = parent < 0 ? &g_spike_first_root : &g_spike_nodes[parent].first_child;
    int32_t i = *link;
    for (; i >= 0; i = g_spike_nodes[i].next_sibling) {
        if (g_spike_nodes[i].frame == frame) {
            return i;
        }
    }
    if (g_spike_node_count == SPIKE_MAX_NODES) {
        return -1;
    }
    int32_t idx = (int32_t)g_spike_node_count++;
    g_spike_nodes[idx] = (spike_node_t) { frame, 0, -1, *link };
    *link = idx;
    return idx;
}

// Merges samples into the call tree, root (outermost) first. ips[0] is the
// interrupted PC; every caller frame holds a return address.
static void
spike_build_tree(size_t count)
{
    g_spike_node_count = 0;
    g_spike_frame_count = 0;
    g_spike_first_root = -1;
    const bool adjust = spike_env("SPIKE_ADJUST", 0) != 0;
    for (size_t s = 0; s < count; s++) {
        const spike_sample_t *sample = &g_spike_samples[s];
        int32_t parent = -1;
        for (size_t k = sample->n; k-- > 0;) {
            // Raw addresses, as Relay expects. SPIKE_ADJUST=1 moves return
            // addresses back by one, the convention we first tried.
            uintptr_t addr
                = (uintptr_t)sample->ips[k] - (adjust && k > 0 ? 1 : 0);
            uint32_t frame = spike_frame_id(addr);
            int32_t node
                = frame == UINT32_MAX ? -1 : spike_child(parent, frame);
            if (node < 0) {
                break; // full: the rest of this sample is dropped
            }
            g_spike_nodes[node].count++;
            parent = node;
        }
    }
}

static sentry_value_t
spike_int_list_from(int32_t first)
{
    sentry_value_t list = sentry_value_new_list();
    for (int32_t i = first; i >= 0; i = g_spike_nodes[i].next_sibling) {
        sentry_value_append(list, sentry_value_new_int32(i));
    }
    return list;
}

static sentry_value_t
spike_flamegraph(uint64_t tid)
{
    sentry_value_t fg = sentry_value_new_object();
    sentry_value_set_by_key(fg, "version", sentry_value_new_string("1"));
    sentry_value_set_by_key(fg, "platform", sentry_value_new_string("native"));

    sentry_value_t frames = sentry_value_new_list();
    for (size_t i = 0; i < g_spike_frame_count; i++) {
        char buf[32];
        snprintf(
            buf, sizeof(buf), "0x%llx", (unsigned long long)g_spike_frames[i]);
        sentry_value_t f = sentry_value_new_object();
        sentry_value_set_by_key(
            f, "instruction_addr", sentry_value_new_string(buf));
        // After sampling, so dladdr's lock can't deadlock with the hung
        // thread. The real version would use the SDK's module list.
        Dl_info info;
        const char *module
            = dladdr((void *)g_spike_frames[i], &info) ? info.dli_fname : NULL;
        if (module) {
            sentry_value_set_by_key(
                f, "package", sentry_value_new_string(module));
        }
        int in_app = spike_in_app(module);
        if (in_app >= 0) {
            sentry_value_set_by_key(
                f, "in_app", sentry_value_new_bool(in_app == 1));
        }
        sentry_value_append(frames, f);
    }
    sentry_value_set_by_key(fg, "frames", frames);

    sentry_value_t nodes = sentry_value_new_list();
    for (size_t i = 0; i < g_spike_node_count; i++) {
        const spike_node_t *n = &g_spike_nodes[i];
        sentry_value_t node = sentry_value_new_object();
        sentry_value_set_by_key(
            node, "frame_id", sentry_value_new_int32((int32_t)n->frame));
        sentry_value_set_by_key(
            node, "sample_count", sentry_value_new_int32((int32_t)n->count));
        if (n->first_child >= 0) {
            sentry_value_set_by_key(
                node, "children", spike_int_list_from(n->first_child));
        }
        sentry_value_append(nodes, node);
    }
    sentry_value_set_by_key(fg, "nodes", nodes);

    sentry_value_t tree = sentry_value_new_object();
    // Relay requires a string: a number makes the whole attachment invalid.
    char tid_buf[32];
    snprintf(tid_buf, sizeof(tid_buf), "%llu", (unsigned long long)tid);
    sentry_value_set_by_key(
        tree, "thread_id", sentry_value_new_string(tid_buf));
    sentry_value_set_by_key(
        tree, "thread_attributed", sentry_value_new_bool(true));
    sentry_value_set_by_key(
        tree, "roots", spike_int_list_from(g_spike_first_root));
    sentry_value_t trees = sentry_value_new_list();
    sentry_value_append(trees, tree);
    sentry_value_set_by_key(fg, "trees", trees);

    sentry_value_t debug_meta = sentry_value_new_object();
    sentry_value_set_by_key(debug_meta, "images", sentry_get_modules_list());
    sentry_value_set_by_key(fg, "debug_meta", debug_meta);
    return fg;
}

// Writes "<module path> 0x<offset>" per unique frame, the input format of
// `llvm-symbolizer`, to count inline frames per address offline.
static void
spike_dump_frames(const char *path)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        return;
    }
    for (size_t i = 0; i < g_spike_frame_count; i++) {
        Dl_info info;
        if (dladdr((void *)g_spike_frames[i], &info) && info.dli_fname) {
            fprintf(f, "%s 0x%llx\n", info.dli_fname,
                (unsigned long long)(g_spike_frames[i]
                    - (uintptr_t)info.dli_fbase));
        } else {
            // Keeps one line per frame id.
            fprintf(
                f, "unknown 0x%llx\n", (unsigned long long)g_spike_frames[i]);
        }
    }
    fclose(f);
}

static bool
spike_capture(uint64_t hang_time_ms, uint64_t tid)
{
    const size_t want = (size_t)spike_env("SPIKE_SAMPLES", 0);
    const size_t count = want < SPIKE_MAX_SAMPLES ? want : SPIKE_MAX_SAMPLES;
    const uint64_t interval_ns
        = spike_env("SPIKE_INTERVAL_MS", 50) * 1000000ull;
    const uint64_t wait_ms = spike_env("SPIKE_WAIT_MS", 1000);

    const uint64_t cpu0 = spike_clock_ns(CLOCK_THREAD_CPUTIME_ID);
    const uint64_t start = spike_clock_ns(CLOCK_MONOTONIC);
    size_t ok = 0, failed_fast = 0, failed_slow = 0, total_frames = 0;
    for (size_t i = 0; i < count; i++) {
        spike_sleep_until_ns(start + i * interval_ns);
        const uint64_t t0 = spike_clock_ns(CLOCK_MONOTONIC);
        spike_sample_t *s = &g_spike_samples[ok];
        s->n = stackwalk_thread(
            tid, s->ips, SENTRY_APP_HANG_MAX_FRAMES, wait_ms);
        const uint64_t dt = spike_clock_ns(CLOCK_MONOTONIC) - t0;
        if (s->n > 0) {
            g_spike_ns[ok++] = dt;
            total_frames += s->n;
        } else if (dt < 1000000ull) {
            failed_fast++; // skipped, e.g. a signal is still pending
        } else {
            failed_slow++; // waited and timed out
        }
    }
    const uint64_t wall = spike_clock_ns(CLOCK_MONOTONIC) - start;
    const uint64_t cpu = spike_clock_ns(CLOCK_THREAD_CPUTIME_ID) - cpu0;

    static uint64_t sorted[SPIKE_MAX_SAMPLES];
    memcpy(sorted, g_spike_ns, ok * sizeof(uint64_t));
    qsort(sorted, ok, sizeof(uint64_t), spike_cmp_u64);
    fprintf(stderr,
        "SPIKE samples: wanted=%zu ok=%zu skipped=%zu timed_out=%zu "
        "avg_frames=%.1f\n",
        count, ok, failed_fast, failed_slow,
        ok ? (double)total_frames / (double)ok : 0.0);
    if (ok) {
        fprintf(stderr,
            "SPIKE per-sample us: min=%.1f p50=%.1f p95=%.1f max=%.1f\n",
            (double)sorted[0] / 1e3, (double)sorted[ok / 2] / 1e3,
            (double)sorted[(ok * 95) / 100 < ok ? (ok * 95) / 100 : ok - 1]
                / 1e3,
            (double)sorted[ok - 1] / 1e3);
    }
    fprintf(stderr, "SPIKE watchdog: wall_ms=%.1f thread_cpu_ms=%.2f\n",
        (double)wall / 1e6, (double)cpu / 1e6);

    if (ok == 0) {
        return false;
    }
    spike_build_tree(ok);
    sentry_value_t fg = spike_flamegraph(tid);
    size_t json_len = 0;
    char *json = sentry__value_to_json(fg, &json_len);
    sentry_value_decref(fg);
    fprintf(stderr, "SPIKE flamegraph: nodes=%zu frames=%zu json_bytes=%zu\n",
        g_spike_node_count, g_spike_frame_count, json_len);
    const char *dump = getenv("SPIKE_DUMP_FRAMES");
    if (dump && *dump) {
        spike_dump_frames(dump);
    }
    const char *json_out = getenv("SPIKE_DUMP_JSON");
    if (json && json_out && *json_out) {
        FILE *f = fopen(json_out, "w");
        if (f) {
            fwrite(json, 1, json_len, f);
            fclose(f);
        }
    }

    // The snapshot stack trace on the exception: the first sample, as today.
    sentry_value_t event = sentry__app_hang_make_event(
        g_spike_samples[0].ips, g_spike_samples[0].n, hang_time_ms);
    if (spike_env("SPIKE_DROP_STACKTRACE", 0)) {
        sentry_value_t exc = sentry_value_get_by_index(
            sentry_value_get_by_key(
                sentry_value_get_by_key(event, "exception"), "values"),
            0);
        sentry_value_remove_by_key(exc, "stacktrace");
    }
    sentry_hint_t *hint = sentry_hint_new();
    if (json) {
        sentry_value_t att
            = sentry_attachment_from_bytes(json, json_len, "flamegraph.json");
        sentry_attachment_set_type(att, "event.flamegraph");
        sentry_attachment_set_content_type(att, "application/json");
        sentry_hint_add_attachment(hint, att);
        sentry_free(json);
    }
    sentry_uuid_t id = sentry__capture_event(event, NULL, hint);
    char id_str[37];
    sentry_uuid_as_string(&id, id_str);
    fprintf(stderr, "SPIKE sent event %s\n", id_str);
    return true;
}
#    endif
// ===== END SPIKE ==========================================================

static bool
app_hang_capture(uint64_t hang_time_ms, uint64_t tid)
{
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_MACOS)
    if (spike_env("SPIKE_SAMPLES", 0) > 0) {
        return spike_capture(hang_time_ms, tid);
    }
#    endif
    void *ips[SENTRY_APP_HANG_MAX_FRAMES];
    size_t n = stackwalk_thread(tid, ips, SENTRY_APP_HANG_MAX_FRAMES,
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

SENTRY_THREAD_FN
worker(void *arg)
{
    (void)arg;
    uint64_t last_fired_hb = 0;
    while (sentry__app_hang_is_active()) {
        sentry__mutex_lock(&g_wait_mutex);
        sentry__cond_wait_timeout(
            &g_wait_cond, &g_wait_mutex, SENTRY_APP_HANG_POLL_MS);
        sentry__mutex_unlock(&g_wait_mutex);

        if (!sentry__app_hang_is_active()) {
            break;
        }
        if (sentry__app_hang_is_paused()) {
            continue;
        }

        const sentry_app_hang_latch_t latch = sentry__app_hang_current_latch();
        uint64_t now = sentry__monotonic_time();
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
    sentry__cond_init(&g_wait_cond);
    // Arm before spawning: the worker uses is_active() as its run condition, so
    // it must already be true when the new thread first evaluates the loop.
    sentry__app_hang_set_active(true);
    if (sentry__thread_spawn(&g_thread, worker, NULL) != 0) {
        sentry__app_hang_set_active(false);
        sentry__cond_free(&g_wait_cond);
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
