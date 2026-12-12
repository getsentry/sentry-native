#ifdef _WIN32
#    ifndef WIN32_LEAN_AND_MEAN
#        define WIN32_LEAN_AND_MEAN
#    endif
#    define NOMINMAX
#    define _CRT_SECURE_NO_WARNINGS
#endif

#include "sentry.h"
#if defined(_WIN32) && !defined(__MINGW32__) && !defined(__MINGW64__)
#    include <corecrt.h>
#endif
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifdef NDEBUG
#    undef NDEBUG
#endif

#include <assert.h>

#ifdef SENTRY_PLATFORM_LINUX
#    include <sys/mman.h>
#endif

#ifdef SENTRY_PLATFORM_WINDOWS
#    include <malloc.h>
#    include <process.h>
#    include <synchapi.h>
#    define sleep_s(SECONDS) Sleep((SECONDS) * 1000)
#else

#    include <pthread.h>
#    include <signal.h>
#    include <unistd.h>

#    define sleep_s(SECONDS) sleep(SECONDS)
#endif

#if defined(SENTRY_PLATFORM_WINDOWS)
#    include <windows.h>
#    ifdef HAVE_APPMODEL
#        include <appmodel.h>
#    endif
unsigned long
get_current_thread_id()
{
    return GetCurrentThreadId();
}

#    ifdef HAVE_APPMODEL
static void
print_package_identity(void)
{
    UINT32 length = 0;
    LONG status = GetCurrentPackageFullName(&length, NULL);
    if (status == APPMODEL_ERROR_NO_PACKAGE) {
        printf("PACKAGE_IDENTITY:none\n");
        fflush(stdout);
        return;
    }

    wchar_t *package_name = (wchar_t *)calloc(length, sizeof(wchar_t));
    if (!package_name) {
        printf("PACKAGE_IDENTITY:allocation-failed\n");
        fflush(stdout);
        return;
    }

    status = GetCurrentPackageFullName(&length, package_name);
    if (status == ERROR_SUCCESS) {
        printf("PACKAGE_IDENTITY:present\n");
    } else {
        printf("PACKAGE_IDENTITY:error:%ld\n", status);
    }
    fflush(stdout);
    free(package_name);
}
#    endif
#elif defined(SENTRY_PLATFORM_MACOS)
#    include <pthread.h>
#    include <stdint.h>
uint64_t
get_current_thread_id()
{
    uint64_t tid;
    pthread_threadid_np(NULL, &tid);
    return tid;
}
#else
#    include <stdint.h>
#    include <sys/syscall.h>
#    include <unistd.h>
uint64_t
get_current_thread_id()
{
    return (uint64_t)syscall(SYS_gettid);
}
#endif

static double
traces_sampler_callback(const sentry_transaction_context_t *transaction_ctx,
    sentry_value_t custom_sampling_ctx, const int *parent_sampled,
    void *user_data)
{
    (void)user_data;

    if (parent_sampled != NULL) {
        if (*parent_sampled) {
            return 0.8; // high sample rate for children of sampled transactions
        }
        return 0; // parent is not sampled
    }
    if (strcmp(sentry_transaction_context_get_name(transaction_ctx),
            "little.teapot")
        == 0) {
        if (strcmp(sentry_transaction_context_get_operation(transaction_ctx),
                "Short and stout here is my handle and here is my spout")
            == 0) {
            if (sentry_value_as_int32(
                    sentry_value_get_by_key(custom_sampling_ctx, "b"))
                == 42) {
                return 1;
            }
        }
    }
    return 0;
}

static sentry_value_t
before_send_callback(sentry_value_t event, sentry_hint_t *hint, void *user_data)
{
    (void)user_data;

    char *json = sentry_value_to_json(event);
    sentry_hint_clear_attachments(hint);
    sentry_hint_add_attachment(hint,
        sentry_attachment_from_bytes(json, strlen(json), "before_send.json"));
    sentry_free(json);

    // make our mark on the event
    sentry_value_set_by_key(
        event, "adapted_by", sentry_value_new_string("before_send"));

    // tell the backend to proceed with the event
    return event;
}

static sentry_value_t
discarding_before_send_callback(
    sentry_value_t event, sentry_hint_t *hint, void *user_data)
{
    (void)hint;
    (void)user_data;

    // discard event and signal backend to stop further processing
    sentry_value_decref(event);
    return sentry_value_new_null();
}

static sentry_value_t
discarding_on_crash_callback(const sentry_ucontext_t *uctx,
    sentry_value_t event, sentry_hint_t *hint, void *user_data)
{
    (void)uctx;
    (void)hint;
    (void)user_data;

    // discard event and signal backend to stop further processing
    sentry_value_decref(event);
    return sentry_value_new_null();
}

static sentry_value_t
on_crash_callback(const sentry_ucontext_t *uctx, sentry_value_t event,
    sentry_hint_t *hint, void *user_data)
{
    (void)uctx;

    if (user_data && strcmp(user_data, "crash") == 0) {
        sentry_crash();
    }
    if (user_data && strcmp(user_data, "hang") == 0) {
        for (;;) {
            sleep_s(1);
        }
    }

    char *json = sentry_value_to_json(event);
    sentry_hint_clear_attachments(hint);
    sentry_hint_add_attachment(hint,
        sentry_attachment_from_bytes(json, strlen(json), "on_crash.json"));
    sentry_free(json);

    // tell the backend to retain the event
    return event;
}

static sentry_value_t create_debug_crumb(const char *message);

static void
configure_initial_scope(sentry_scope_t *scope, void *user_data)
{
    sentry_scope_set_tag(scope, "test.initial-tag", "initial-value");

    sentry_value_t context = sentry_value_new_object();
    sentry_value_set_by_key(context, "foo", sentry_value_new_string("bar"));
    sentry_scope_set_context(scope, "initial", context);

    sentry_value_t user
        = sentry_value_new_user("1", "user", "initial@example.com", NULL);
    sentry_scope_set_user(scope, user);

    if (user_data && *(bool *)user_data) {
        sentry_scope_add_breadcrumb(
            scope, create_debug_crumb("initial scope breadcrumb"));
        sentry_scope_attach_file(scope, "CMakeCache.txt");
        sentry_scope_attach_bytes(scope, "\xc0\xff\xee", 3, "bytes.bin");
    }
}

static void
on_crashed_last_run_callback(const sentry_envelope_t *envelope, void *user_data)
{
    (void)user_data;
    const char *event_id = sentry_value_as_string(
        sentry_envelope_get_header(envelope, "event_id"));
    printf("CRASHED_LAST_RUN:%s\n", event_id ? event_id : "");
    sentry_value_t event = sentry_envelope_get_event(envelope);
    sentry_value_t tags = sentry_value_get_by_key(event, "tags");
    const char *initial_tag = sentry_value_as_string(
        sentry_value_get_by_key(tags, "test.initial-tag"));
    if (initial_tag) {
        printf("CRASHED_LAST_RUN_INITIAL_TAG:%s\n", initial_tag);
    }
    sentry_value_t contexts = sentry_value_get_by_key(event, "contexts");
    sentry_value_t initial_context
        = sentry_value_get_by_key(contexts, "initial");
    const char *context_value = sentry_value_as_string(
        sentry_value_get_by_key(initial_context, "foo"));
    if (context_value) {
        printf("CRASHED_LAST_RUN_INITIAL_CONTEXT:%s\n", context_value);
    }
    sentry_value_t user = sentry_value_get_by_key(event, "user");
    const char *user_id
        = sentry_value_as_string(sentry_value_get_by_key(user, "id"));
    if (user_id) {
        printf("CRASHED_LAST_RUN_INITIAL_USER:%s\n", user_id);
    }
    fflush(stdout);
}

static sentry_value_t
restart_on_crash(const sentry_ucontext_t *uctx, sentry_value_t event,
    sentry_hint_t *hint, void *user_data)
{
    (void)uctx;
    (void)hint;

#ifdef SENTRY_PLATFORM_WINDOWS
    wchar_t **argv = user_data;
    if (argv && argv[0]) {
        _wspawnv(_P_NOWAIT, argv[0], (const wchar_t *const *)argv);
    }
#else
    char **argv = user_data;
    if (!argv || !argv[0]) {
        return event;
    }
    if (fork() == 0) {
        // The crashing signal is blocked while the crash handler runs. Do not
        // let the restarted child inherit that mask.
        sigset_t set;
        sigfillset(&set);
        sigprocmask(SIG_UNBLOCK, &set, NULL);

        execv(argv[0], argv);
        _exit(127);
    }
#endif

    return event;
}

// Forward all original arguments except "restart-on-crash"
static void *
restart_args(int argc, char **argv)
{
#ifdef SENTRY_PLATFORM_WINDOWS
    wchar_t **child_argv = calloc((size_t)argc + 1, sizeof(wchar_t *));
    if (!child_argv) {
        return NULL;
    }

    child_argv[0] = calloc(MAX_PATH, sizeof(wchar_t));
    if (!child_argv[0]
        || GetModuleFileNameW(NULL, child_argv[0], MAX_PATH) == 0) {
        return child_argv;
    }

    int child_argc = 1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "restart-on-crash") == 0) {
            continue;
        }

        size_t len = strlen(argv[i]) + 1;
        child_argv[child_argc] = calloc(len, sizeof(wchar_t));
        if (!child_argv[child_argc]) {
            return child_argv;
        }
        mbstowcs(child_argv[child_argc++], argv[i], len);
    }
    return child_argv;
#else
    char **child_argv = calloc((size_t)argc + 1, sizeof(char *));
    if (!child_argv) {
        return NULL;
    }

    int child_argc = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "restart-on-crash") != 0) {
            child_argv[child_argc++] = argv[i];
        }
    }
    return child_argv;
#endif
}

static sentry_value_t
before_transaction_callback(sentry_value_t tx, void *user_data)
{
    (void)user_data;

    sentry_value_set_by_key(
        tx, "transaction", sentry_value_new_string("little.coffeepot"));
    return tx;
}

static sentry_value_t
discarding_before_transaction_callback(sentry_value_t tx, void *user_data)
{
    (void)user_data;
    // throw out any transaction while a tag is active
    if (!sentry_value_is_null(sentry_value_get_by_key(tx, "tags"))) {
        sentry_value_decref(tx);
        return sentry_value_new_null();
    }
    return tx;
}

static sentry_value_t
before_send_log_callback(sentry_value_t log, void *user_data)
{
    (void)user_data;
    sentry_value_t attribute
        = sentry_value_new_attribute(sentry_value_new_string("little"), NULL);
    sentry_value_set_by_key(sentry_value_get_by_key(log, "attributes"),
        "coffeepot.size", attribute);
    return log;
}

static sentry_value_t
discarding_before_send_log_callback(sentry_value_t log, void *user_data)
{
    (void)user_data;
    if (sentry_value_is_null(
            sentry_value_get_by_key(sentry_value_get_by_key(log, "attributes"),
                "sentry.message.template"))) {
        sentry_value_decref(log);
        return sentry_value_new_null();
    }
    return log;
}

static sentry_value_t
before_send_metric_callback(sentry_value_t metric, void *user_data)
{
    (void)user_data;
    sentry_value_t attribute
        = sentry_value_new_attribute(sentry_value_new_string("little"), NULL);
    sentry_value_set_by_key(sentry_value_get_by_key(metric, "attributes"),
        "coffeepot.size", attribute);
    return metric;
}

static sentry_value_t
discarding_before_send_metric_callback(sentry_value_t metric, void *user_data)
{
    (void)user_data;
    sentry_value_decref(metric);
    return sentry_value_new_null();
}

static sentry_value_t
discarding_before_send_feedback_callback(
    sentry_value_t feedback, sentry_hint_t *hint, void *user_data)
{
    (void)hint;
    (void)user_data;
    sentry_value_decref(feedback);
    return sentry_value_new_null();
}

static sentry_value_t
before_breadcrumb_callback(sentry_value_t breadcrumb, void *user_data)
{
    (void)user_data;

    // make our mark on the breadcrumbs
    sentry_value_set_by_key(
        breadcrumb, "category", sentry_value_new_string("before_breadcrumb"));

    return breadcrumb;
}

static sentry_value_t
discarding_before_breadcrumb_callback(
    sentry_value_t breadcrumb, void *user_data)
{
    (void)user_data;

    // discard breadcrumb
    sentry_value_decref(breadcrumb);
    return sentry_value_new_null();
}

// Test logger that outputs in a format the integration tests can parse
static void
test_logger_callback(
    sentry_level_t level, const char *message, va_list args, void *userdata)
{
    (void)level;
    (void)userdata;

    char formatted_message[1024];
    vsnprintf(formatted_message, sizeof(formatted_message), message, args);

    // Output in a format that the Python tests can detect
    printf("SENTRY_LOG:%s\n", formatted_message);
    fflush(stdout);
}

static void
report_trace_header(const char *key, const char *value, void *userdata)
{
    (void)userdata;
    printf("%s: %s\n", key, value);
    sentry_set_extra(key, sentry_value_new_string(value));
}

static void
print_envelope(sentry_envelope_t *envelope, void *unused_state)
{
    (void)unused_state;
    size_t size_out = 0;
    char *s = sentry_envelope_serialize(envelope, &size_out);
    printf("%s", s);
    sentry_free(s);
    sentry_envelope_free(envelope);
}

static bool
has_arg(int argc, char **argv, const char *arg)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], arg) == 0) {
            return true;
        }
    }
    return false;
}

/**
 * Builds a proxy URL from a scheme, optional credentials, host, and a port
 * read from an environment variable (with a fallback default).
 */
static void
make_proxy_url(char *buf, size_t buf_size, const char *scheme,
    const char *credentials, const char *host, const char *port_env_var,
    const char *default_port)
{
    const char *port = getenv(port_env_var);
    if (!port)
        port = default_port;

    if (credentials) {
        snprintf(
            buf, buf_size, "%s://%s@%s:%s", scheme, credentials, host, port);
    } else {
        snprintf(buf, buf_size, "%s://%s:%s", scheme, host, port);
    }
}

static const char *
get_arg_value(int argc, char **argv, const char *arg)
{
    for (int i = 1; i < argc - 1; i++) {
        if (strcmp(argv[i], arg) == 0) {
            return argv[i + 1];
        }
    }
    return NULL;
}

#if defined(SENTRY_PLATFORM_WINDOWS) && !defined(__MINGW32__)                  \
    && !defined(__MINGW64__)

int
call_rffe_many_times()
{
    RaiseFailFastException(NULL, NULL, 0);
    RaiseFailFastException(NULL, NULL, 0);
    RaiseFailFastException(NULL, NULL, 0);
    RaiseFailFastException(NULL, NULL, 0);
    return 1;
}

typedef int (*crash_func)();

void
indirect_call(crash_func func)
{
    // This code always generates CFG guards.
    func();
}

static void
trigger_stack_buffer_overrun()
{
    // Call into the middle of the Crashy function.
    crash_func func = (crash_func)((uintptr_t)(call_rffe_many_times) + 16);
    __try {
        // Generates a STATUS_STACK_BUFFER_OVERRUN exception if CFG triggers.
        indirect_call(func);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // CFG fast fail should never be caught.
        printf(
            "If you see me, then CFG wasn't enabled (compile with /guard:cf)");
    }
    // Should only reach here if CFG is disabled.
    abort();
}

static void
trigger_heap_corruption()
{
    __try {
        if (!HeapSetInformation(
                NULL, HeapEnableTerminationOnCorruption, NULL, 0)) {
            abort();
        }
        HANDLE heap = HeapCreate(0, 0, 0);
        if (!heap) {
            abort();
        }
        void *addr = HeapAlloc(heap, 0, 0x1000);
        if (!addr) {
            abort();
        }

        char *addr_mutable = (char *)addr;
        memset(addr_mutable - sizeof(addr), 0xCC, sizeof(addr));

        HeapFree(heap, 0, addr);
        HeapDestroy(heap);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        printf("Heap corruption exception should not be caught");
    }
    abort();
}

static void
trigger_fastfail_crash()
{
    // this bypasses WINDOWS SEH and will only be caught with the
    // crashpad/native WER module enabled
    RaiseFailFastException(NULL, NULL, 0);
}

static void
trigger_invalid_parameter()
{
    // with no custom handler, this invokes _invoke_watson and fast-fails:
    // https://learn.microsoft.com/en-us/cpp/c-runtime-library/reference/invalid-parameter-functions
    _invalid_parameter_noinfo();
}

#endif

static void
trigger_stack_overflow()
{
    alloca(1024);
    trigger_stack_overflow();
}

static void
limit_process_memory(void)
{
#ifdef SENTRY_PLATFORM_WINDOWS
    // Optionally limit process memory to trigger OOM faster.
    // Set SENTRY_TEST_OOM_LIMIT to the limit in MiB (e.g. "8192" for 8GB).
    // Without this, allocations consume the system-wide commit budget.
    // A Job Object limit only creates allocation pressure in this process.
    const char *oom_limit = getenv("SENTRY_TEST_OOM_LIMIT");
    if (oom_limit) {
        unsigned long long limit = strtoull(oom_limit, NULL, 10) * 1024 * 1024;
        if (limit > 0 && limit <= SIZE_MAX) {
            HANDLE job = CreateJobObjectW(NULL, NULL);
            if (job) {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION info = { 0 };
                info.BasicLimitInformation.LimitFlags
                    = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
                info.ProcessMemoryLimit = (size_t)limit;
                SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                    &info, sizeof(info));
                AssignProcessToJobObject(job, GetCurrentProcess());
            }
        }
    }
#endif
}

static void
trigger_oom(void)
{
    limit_process_memory();

    size_t count = 1024;
    for (;;) {
#ifdef SENTRY_PLATFORM_WINDOWS
        // Avoid the Debug CRT's 0xCD fills, which make large OOM tests slow.
        // HeapAlloc consumes system-wide commit without filling every page.
        void *p = HeapAlloc(GetProcessHeap(), 0, count);
#else
        void *p = malloc(count);
#endif
        if (!p) {
#ifdef SENTRY_PLATFORM_WINDOWS
            RaiseException(0xc000, 0, 0, NULL);
#else
            *((volatile int *)3) = 1;
#endif
        }
        count *= 2;
    }
}

static void
trigger_oom_exhaust(void)
{
    limit_process_memory();

    // keep allocating smaller blocks until almost no memory is left
    for (size_t size = 64 * 1024 * 1024; size >= 64 * 1024; size /= 2) {
        for (;;) {
#ifdef SENTRY_PLATFORM_WINDOWS
            void *p = HeapAlloc(GetProcessHeap(), 0, size);
#else
            void *p = malloc(size);
#endif
            if (!p) {
                break;
            }
            memset(p, 1, size);
        }
    }
#ifdef SENTRY_PLATFORM_WINDOWS
    RaiseException(0xc000, 0, 0, NULL);
#else
    *((volatile int *)3) = 1;
#endif
}

static void
trigger_null_call(void)
{
    // keep a caller frame independent of libc startup
    void (*volatile func)(void) = NULL;
    func();
}

static sentry_value_t
create_debug_crumb(const char *message)
{
    sentry_value_t debug_crumb = sentry_value_new_breadcrumb("http", message);
    sentry_value_set_by_key(
        debug_crumb, "category", sentry_value_new_string("example!"));
    sentry_value_set_by_key(
        debug_crumb, "level", sentry_value_new_string("debug"));

    // extend the `http` crumb with (optional) data properties as documented
    // here:
    // https://develop.sentry.dev/sdk/event-payloads/breadcrumbs/#breadcrumb-types
    sentry_value_t http_data = sentry_value_new_object();
    sentry_value_set_by_key(http_data, "url",
        sentry_value_new_string("https://example.com/api/1.0/users"));
    sentry_value_set_by_key(
        http_data, "method", sentry_value_new_string("GET"));
    sentry_value_set_by_key(
        http_data, "status_code", sentry_value_new_int32(200));
    sentry_value_set_by_key(http_data, "reason", sentry_value_new_string("OK"));
    sentry_value_set_by_key(debug_crumb, "data", http_data);
    return debug_crumb;
}

#define NUM_THREADS 50
#define NUM_TELEMETRY 100 // how many telemetry calls each thread makes
#define TELEMETRY_SLEEP_MS 1 // time (in ms) between telemetry calls

#if defined(SENTRY_PLATFORM_WINDOWS)
#    define sleep_ms(MILLISECONDS) Sleep(MILLISECONDS)
#else
#    define sleep_ms(MILLISECONDS) usleep(MILLISECONDS * 1000)
#endif

#ifdef SENTRY_PLATFORM_WINDOWS
typedef DWORD(WINAPI *thread_func_t)(LPVOID);

DWORD WINAPI
log_thread_func(LPVOID lpParam)
{
    (void)lpParam;
    for (int i = 0; i < NUM_TELEMETRY; i++) {
        sentry_log_debug(
            "thread log %d on thread %lu", i, get_current_thread_id());
        sleep_ms(TELEMETRY_SLEEP_MS);
    }
    return 0;
}

DWORD WINAPI
metric_thread_func(LPVOID lpParam)
{
    (void)lpParam;
    for (int i = 0; i < NUM_TELEMETRY; i++) {
        sentry_metrics_count("thread.counter", 1, sentry_value_new_null());
        sleep_ms(TELEMETRY_SLEEP_MS);
    }
    return 0;
}

static void
run_threads(thread_func_t func)
{
    HANDLE threads[NUM_THREADS];
    for (int t = 0; t < NUM_THREADS; t++) {
        threads[t] = CreateThread(NULL, 0, func, NULL, 0, NULL);
    }
    WaitForMultipleObjects(NUM_THREADS, threads, TRUE, INFINITE);
    for (int t = 0; t < NUM_THREADS; t++) {
        CloseHandle(threads[t]);
    }
}
#else
typedef void *(*thread_func_t)(void *);

void *
log_thread_func(void *arg)
{
    (void)arg;
    for (int i = 0; i < NUM_TELEMETRY; i++) {
        sentry_log_debug(
            "thread log %d on thread %llu", i, get_current_thread_id());
        sleep_ms(TELEMETRY_SLEEP_MS);
    }
    return NULL;
}

void *
metric_thread_func(void *arg)
{
    (void)arg;
    for (int i = 0; i < NUM_TELEMETRY; i++) {
        sentry_metrics_count("thread.counter", 1, sentry_value_new_null());
        sleep_ms(TELEMETRY_SLEEP_MS);
    }
    return NULL;
}

static void
run_threads(thread_func_t func)
{
    pthread_t threads[NUM_THREADS];
    for (int t = 0; t < NUM_THREADS; t++) {
        pthread_create(&threads[t], NULL, func, NULL);
    }
    for (int t = 0; t < NUM_THREADS; t++) {
        pthread_join(threads[t], NULL);
    }
}
#endif

#ifdef SENTRY_TEST_MALLOC_LOCK
void crash_malloc_locked(void (*crash)(void));
#endif

// ===== SPIKE (throwaway, never merge) =====================================
// Hangs the calling thread for `ms` in one of several ways, and reports how
// often the blocking call returned early with EINTR (each sample signals this
// thread on Linux).
#if !defined(_WIN32)
#    include <errno.h>
#    include <poll.h>
#    include <sys/wait.h>
#    include <time.h>

static uint64_t
spike_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static pthread_mutex_t g_spike_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_spike_pipe[2];
static unsigned g_spike_hold_ms;

static void *
spike_holder(void *arg)
{
    // Holds the mutex, or delays the pipe write, for the whole hang.
    const int pipe_mode = arg != NULL;
    if (!pipe_mode) {
        pthread_mutex_lock(&g_spike_mutex);
    }
    struct timespec ts = { g_spike_hold_ms / 1000,
        (long)(g_spike_hold_ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { }
    if (pipe_mode) {
        (void)!write(g_spike_pipe[1], "x", 1);
    } else {
        pthread_mutex_unlock(&g_spike_mutex);
    }
    return NULL;
}

static void
spike_hang(const char *kind, unsigned ms)
{
    const uint64_t start = spike_now_ms();
    const uint64_t end = start + ms;
    unsigned long eintr = 0, calls = 0;
    if (strcmp(kind, "busy") == 0) {
        volatile uint64_t x = 0;
        while (spike_now_ms() < end) {
            for (int i = 0; i < 100000; i++) {
                x += (uint64_t)i;
            }
        }
    } else if (strcmp(kind, "nanosleep") == 0) {
        // One long sleep, restarted with the remaining time after EINTR, as a
        // careful app would. A careless one would just return early.
        struct timespec req = { ms / 1000, (long)(ms % 1000) * 1000000L }, rem;
        calls++;
        while (nanosleep(&req, &rem) == -1 && errno == EINTR) {
            eintr++;
            calls++;
            req = rem;
        }
    } else if (strcmp(kind, "poll") == 0) {
        uint64_t now;
        while ((now = spike_now_ms()) < end) {
            calls++;
            if (poll(NULL, 0, (int)(end - now)) == -1 && errno == EINTR) {
                eintr++;
            }
        }
    } else if (strcmp(kind, "mutex") == 0 || strcmp(kind, "read") == 0) {
        const int pipe_mode = kind[0] == 'r';
        g_spike_hold_ms = ms;
        if (pipe_mode && pipe(g_spike_pipe) != 0) {
            return;
        }
        pthread_t t;
        pthread_create(&t, NULL, spike_holder, pipe_mode ? (void *)1 : NULL);
        if (pipe_mode) {
            char c;
            calls++;
            while (read(g_spike_pipe[0], &c, 1) == -1 && errno == EINTR) {
                eintr++;
                calls++;
            }
        } else {
            // Let the holder take the lock first.
            struct timespec ts = { 0, 20 * 1000000L };
            nanosleep(&ts, NULL);
            calls++;
            pthread_mutex_lock(&g_spike_mutex);
            pthread_mutex_unlock(&g_spike_mutex);
        }
        pthread_join(t, NULL);
    } else if (strcmp(kind, "vfork") == 0) {
        // The parent waits uninterruptibly (state D) until the child exits,
        // like a thread stuck in disk I/O: signals stay pending meanwhile.
        pid_t pid = vfork();
        if (pid == 0) {
            struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
            nanosleep(&ts, NULL);
            _exit(0);
        }
        int status;
        waitpid(pid, &status, 0);
    } else {
        sleep(ms / 1000); // the original fixture: one sleep, no EINTR retry
        calls++;
    }
    fprintf(stderr, "SPIKE hang kind=%s wanted_ms=%u actual_ms=%llu calls=%lu "
                    "eintr=%lu\n",
        kind, ms, (unsigned long long)(spike_now_ms() - start), calls, eintr);
}
#endif
// ===== END SPIKE ==========================================================

int
main(int argc, char **argv)
{
    sentry_options_t *options = sentry_options_new();

    if (has_arg(argc, argv, "disable-backend")) {
        sentry_options_set_backend(options, NULL);
    }

    // this is an example. for real usage, make sure to set this explicitly to
    // an app specific cache location.
    sentry_options_set_database_path(options, ".sentry-native");

    sentry_options_set_auto_session_tracking(options, false);
    const char *symbolize = get_arg_value(argc, argv, "symbolize-stacktraces");
    if (!symbolize || strcmp(symbolize, "default") != 0) {
        sentry_options_set_symbolize_stacktraces(
            options, symbolize ? atoi(symbolize) : true);
    }
    const char *shutdown_timeout
        = get_arg_value(argc, argv, "shutdown-timeout");
    if (shutdown_timeout) {
        sentry_options_set_shutdown_timeout(
            options, strtoull(shutdown_timeout, NULL, 10));
    }
    const char *transfer_timeout
        = get_arg_value(argc, argv, "transfer-timeout");
    if (transfer_timeout) {
        sentry_options_set_transfer_timeout(
            options, strtoull(transfer_timeout, NULL, 10));
    }

    sentry_options_set_environment(options, "development");
    // sentry defaults this to the `SENTRY_RELEASE` env variable
    if (!has_arg(argc, argv, "release-env")) {
        sentry_options_set_release(options, "test-example-release");
    }

    if (has_arg(argc, argv, "log")) {
        sentry_options_set_debug(options, 1);
    }
    if (has_arg(argc, argv, "trace")) {
        sentry_options_set_logger_level(options, SENTRY_LEVEL_TRACE);
    }
    if (has_arg(argc, argv, "warning")) {
        sentry_options_set_logger_level(options, SENTRY_LEVEL_WARNING);
    }

    if (has_arg(argc, argv, "attachment")) {
        // assuming the example / test is run directly from the cmake build
        // directory
        sentry_options_add_attachment(options, "./CMakeCache.txt");
    }

    if (has_arg(argc, argv, "large-attachment")) {
        sentry_options_set_enable_large_attachments(options, 1);
    }

    if (has_arg(argc, argv, "app-hang")) {
        sentry_options_set_enable_app_hang_tracking(options, 1);
        sentry_options_set_app_hang_timeout(options, 1000);
    }

    if (has_arg(argc, argv, "attach-stacktrace")) {
        sentry_options_set_attach_stacktrace(options, 1);
    }

    if (has_arg(argc, argv, "stdout")) {
        sentry_options_set_transport(
            options, sentry_transport_new(print_envelope));
    }

    if (has_arg(argc, argv, "capture-transaction")
        || has_arg(argc, argv, "open-transaction")) {
        sentry_options_set_traces_sample_rate(options, 1.0);
    }

    if (has_arg(argc, argv, "org-id")) {
        sentry_options_set_org_id(options, "123456");
    }

    if (has_arg(argc, argv, "strict-trace-continuation")) {
        sentry_options_set_strict_trace_continuation(options, 1);
    }

    if (has_arg(argc, argv, "child-spans")) {
        sentry_options_set_max_spans(options, 5);
    }

    if (has_arg(argc, argv, "before-send")) {
        sentry_options_set_before_send(options, before_send_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-before-send")) {
        sentry_options_set_before_send(
            options, discarding_before_send_callback, NULL);
    }

    if (has_arg(argc, argv, "on-crash")) {
        sentry_options_set_on_crash(options, on_crash_callback, NULL);
    }

    if (has_arg(argc, argv, "crash-memory-reserve")) {
        sentry_options_set_crash_memory_reserve(options, 4 * 1024 * 1024);
    }

    if (has_arg(argc, argv, "on-crashed-last-run")) {
        sentry_options_set_on_crashed_last_run(
            options, on_crashed_last_run_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-on-crash")) {
        sentry_options_set_on_crash(
            options, discarding_on_crash_callback, NULL);
    }

    if (has_arg(argc, argv, "restart-on-crash")) {
        sentry_options_set_on_crash(
            options, restart_on_crash, restart_args(argc, argv));
    }

    if (has_arg(argc, argv, "crashing-on-crash")) {
        sentry_options_set_on_crash(options, on_crash_callback, "crash");
    }

    if (has_arg(argc, argv, "hanging-on-crash")) {
        sentry_options_set_on_crash(options, on_crash_callback, "hang");
    }

    if (has_arg(argc, argv, "before-transaction")) {
        sentry_options_set_before_transaction(
            options, before_transaction_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-before-transaction")) {
        sentry_options_set_before_transaction(
            options, discarding_before_transaction_callback, NULL);
    }

    if (has_arg(argc, argv, "before-send-log")) {
        sentry_options_set_before_send_log(
            options, before_send_log_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-before-send-log")) {
        sentry_options_set_before_send_log(
            options, discarding_before_send_log_callback, NULL);
    }

    if (has_arg(argc, argv, "traces-sampler")) {
        sentry_options_set_traces_sampler(
            options, traces_sampler_callback, NULL);
    }

    if (has_arg(argc, argv, "override-sdk-name")) {
        sentry_options_set_sdk_name(options, "sentry.native.android.flutter");
    }

    if (has_arg(argc, argv, "http-proxy")) {
        char proxy_url[128];
        make_proxy_url(proxy_url, sizeof(proxy_url), "http", NULL, "127.0.0.1",
            "SENTRY_TEST_PROXY_PORT", "8080");
        sentry_options_set_proxy(options, proxy_url);
    }
    if (has_arg(argc, argv, "http-proxy-auth")) {
        char proxy_url[128];
        make_proxy_url(proxy_url, sizeof(proxy_url), "http", "user:password",
            "127.0.0.1", "SENTRY_TEST_PROXY_PORT", "8080");
        sentry_options_set_proxy(options, proxy_url);
    }
    if (has_arg(argc, argv, "http-proxy-ipv6")) {
        char proxy_url[128];
        make_proxy_url(proxy_url, sizeof(proxy_url), "http", NULL, "[::1]",
            "SENTRY_TEST_PROXY_PORT", "8080");
        sentry_options_set_proxy(options, proxy_url);
    }
    if (has_arg(argc, argv, "proxy-empty")) {
        sentry_options_set_proxy(options, "");
    }
    if (has_arg(argc, argv, "socks5-proxy")) {
        char proxy_url[128];
        make_proxy_url(proxy_url, sizeof(proxy_url), "socks5", NULL,
            "127.0.0.1", "SENTRY_TEST_PROXY_PORT", "1080");
        sentry_options_set_proxy(options, proxy_url);
    }

    if (has_arg(argc, argv, "crashpad-wait-for-upload")) {
        sentry_options_set_crashpad_wait_for_upload(options, true);
    }

    bool initial_scope_payload = has_arg(argc, argv, "initial-scope-payload");
    if (has_arg(argc, argv, "initial-scope")) {
        sentry_options_set_initial_scope(
            options, configure_initial_scope, &initial_scope_payload);
    }

    if (has_arg(argc, argv, "test-logger")) {
        // Set up the test logger for integration tests
        sentry_options_set_logger(options, test_logger_callback, NULL);
    }

    if (has_arg(argc, argv, "disable-logger-when-crashed")) {
        // Disable logging during crash handling
        sentry_options_set_logger_enabled_when_crashed(options, 0);
    }

    if (has_arg(argc, argv, "enable-logger-when-crashed")) {
        // Explicitly enable logging during crash handling (default behavior)
        sentry_options_set_logger_enabled_when_crashed(options, 1);
    }

    if (has_arg(argc, argv, "crash-reporter")) {
#ifdef SENTRY_PLATFORM_WINDOWS
        sentry_options_set_external_crash_reporter_pathw(
            options, L"sentry_crash_reporter.exe");
#else
        sentry_options_set_external_crash_reporter_path(
            options, "./sentry_crash_reporter");
#endif
    }
    if (has_arg(argc, argv, "log-attributes")) {
        sentry_options_set_logs_with_attributes(options, true);
    }
    if (has_arg(argc, argv, "require-user-consent")) {
        sentry_options_set_require_user_consent(options, true);
    }
    if (has_arg(argc, argv, "cache-keep")
        || has_arg(argc, argv, "cache-keep-always")) {
        // true corresponds to SENTRY_CACHE_KEEP_OFFLINE for backwards
        // compatibility with older SDK versions that don't have the enum
        sentry_options_set_cache_keep(options, true);
        sentry_options_set_cache_max_size(options, 16 * 1024 * 1024); // 16 MB
        sentry_options_set_cache_max_age(options, 5 * 24 * 60 * 60); // 5 days
        sentry_options_set_cache_max_items(options, 5);
    }
    if (has_arg(argc, argv, "cache-keep-always")) {
        sentry_options_set_cache_keep(options, SENTRY_CACHE_KEEP_ALWAYS);
    }
    if (has_arg(argc, argv, "http-retry")) {
        sentry_options_set_http_retry(options, true);
    }
    if (has_arg(argc, argv, "no-http-retry")) {
        sentry_options_set_http_retry(options, false);
    }

    if (has_arg(argc, argv, "before-send-metric")) {
        sentry_options_set_before_send_metric(
            options, before_send_metric_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-before-send-metric")) {
        sentry_options_set_before_send_metric(
            options, discarding_before_send_metric_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-before-send-feedback")) {
        sentry_options_set_before_send_feedback(
            options, discarding_before_send_feedback_callback, NULL);
    }

    if (has_arg(argc, argv, "before-breadcrumb")) {
        sentry_options_set_before_breadcrumb(
            options, before_breadcrumb_callback, NULL);
    }

    if (has_arg(argc, argv, "discarding-before-breadcrumb")) {
        sentry_options_set_before_breadcrumb(
            options, discarding_before_breadcrumb_callback, NULL);
    }

    if (has_arg(argc, argv, "crash-mode")) {
        const char *mode = get_arg_value(argc, argv, "crash-mode");
        if (mode != NULL) {
            if (strcmp(mode, "minidump") == 0) {
                sentry_options_set_crash_reporting_mode(
                    options, SENTRY_CRASH_REPORTING_MODE_MINIDUMP);
            } else if (strcmp(mode, "native") == 0) {
                sentry_options_set_crash_reporting_mode(
                    options, SENTRY_CRASH_REPORTING_MODE_NATIVE);
            } else if (strcmp(mode, "native-with-minidump") == 0) {
                sentry_options_set_crash_reporting_mode(
                    options, SENTRY_CRASH_REPORTING_MODE_NATIVE_WITH_MINIDUMP);
            }
        }
    }
    if (has_arg(argc, argv, "async-crash-upload")) {
        sentry_options_set_crash_upload_mode(
            options, SENTRY_CRASH_UPLOAD_MODE_ASYNC);
    }
    const char *minidump_mode = get_arg_value(argc, argv, "minidump-mode");
    if (minidump_mode) {
        sentry_options_set_minidump_mode(options, atoi(minidump_mode));
    }

    // E2E test mode: generate unique test ID for event correlation
    char e2e_test_id[37] = { 0 };
    if (has_arg(argc, argv, "e2e-test")) {
        sentry_uuid_t test_uuid = sentry_uuid_new_v4();
        sentry_uuid_as_string(&test_uuid, e2e_test_id);
    }

    if (0 != sentry_init(options)) {
        return EXIT_FAILURE;
    }

    if (has_arg(argc, argv, "user-consent-revoke")) {
        sentry_user_consent_revoke();
    }
    if (has_arg(argc, argv, "offline-mode-enable")) {
        sentry_set_offline(1);
    }

    if (has_arg(argc, argv, "set-global-attribute")) {
        sentry_set_attribute("global.attribute.bool",
            sentry_value_new_attribute(sentry_value_new_bool(true), NULL));
        sentry_set_attribute("global.attribute.int",
            sentry_value_new_attribute(sentry_value_new_int64(123), NULL));
        sentry_set_attribute("global.attribute.double",
            sentry_value_new_attribute(sentry_value_new_double(1.23), NULL));
        sentry_set_attribute("global.attribute.string",
            sentry_value_new_attribute(
                sentry_value_new_string("my_global_value"), NULL));
        sentry_value_t array = sentry_value_new_list();
        sentry_value_append(array, sentry_value_new_string("item1"));
        sentry_value_append(array, sentry_value_new_string("item2"));
        sentry_set_attribute(
            "global.attribute.array", sentry_value_new_attribute(array, NULL));
        // same key as local attribute; value should be overwritten
        sentry_set_attribute("my.custom.attribute",
            sentry_value_new_attribute(
                sentry_value_new_string("my_global_value"), NULL));
    }

#if defined(SENTRY_PLATFORM_WINDOWS) && defined(HAVE_APPMODEL)
    if (has_arg(argc, argv, "appx")) {
        print_package_identity();
    }
#endif

    // E2E test mode: set tags and output test ID for event correlation
    if (e2e_test_id[0] != '\0') {
        sentry_set_tag("test.id", e2e_test_id);
        sentry_set_tag("test.suite", "e2e");
        printf("TEST_ID:%s\n", e2e_test_id);
        fflush(stdout);
    }

    if (has_arg(argc, argv, "log-attributes")) {
        sentry_value_t attributes = sentry_value_new_object();
        sentry_value_t attr = sentry_value_new_attribute(
            sentry_value_new_string("my_attribute"), NULL);
        sentry_value_t attr_2 = sentry_value_new_attribute(
            sentry_value_new_int64(INT64_MAX), "fermions");
        sentry_value_t attr_3 = sentry_value_new_attribute(
            sentry_value_new_int64(INT64_MIN), "bosons");
        sentry_value_set_by_key(attributes, "my.custom.attribute", attr);
        sentry_value_set_by_key(attributes, "number.first", attr_2);
        sentry_value_set_by_key(attributes, "number.second", attr_3);
        // testing multiple attributes
        sentry_log_debug("logging with %d custom attributes", attributes, 3);
        // testing no attributes
        sentry_log_debug("logging with %s custom attributes",
            sentry_value_new_object(), "no");
        // testing overwriting default attributes
        sentry_value_t param_attributes = sentry_value_new_object();
        sentry_value_t param_attr = sentry_value_new_attribute(
            sentry_value_new_string("parameter"), NULL);
        sentry_value_t param_attr_2 = sentry_value_new_attribute(
            sentry_value_new_string("custom-sdk-name"), NULL);
        sentry_value_set_by_key(
            param_attributes, "sentry.message.parameter.0", param_attr);
        sentry_value_set_by_key(
            param_attributes, "sentry.sdk.name", param_attr_2);
        sentry_log_fatal(
            "logging with a custom parameter attribute", param_attributes);
    }

    if (has_arg(argc, argv, "attachment")) {
        sentry_value_t bytes
            = sentry_attachment_from_bytes("\xc0\xff\xee", 3, "bytes.bin");
        sentry_attachment_set_content_type(bytes, "application/octet-stream");
        sentry_add_attachment(bytes);
    }
    if (has_arg(argc, argv, "attach-view-hierarchy")) {
        // assuming the example / test is run directly from the cmake build
        // directory
        sentry_value_t view_hierarchy
            = sentry_attachment_from_file("./view-hierarchy.json");
        sentry_attachment_set_type(
            view_hierarchy, SENTRY_ATTACHMENT_TYPE_VIEW_HIERARCHY);
        sentry_add_attachment(view_hierarchy);
    }

    if (has_arg(argc, argv, "large-attachment")) {
        const char *large_file = ".sentry-large-attachment";
        FILE *f = fopen(large_file, "wb");
        if (f) {
            // 100 MB = TUS upload threshold
            char zeros[4096];
            memset(zeros, 0, sizeof(zeros));
            size_t remaining = 100 * 1024 * 1024;
            while (remaining > 0) {
                size_t chunk
                    = remaining < sizeof(zeros) ? remaining : sizeof(zeros);
                fwrite(zeros, 1, chunk, f);
                remaining -= chunk;
            }
            fclose(f);
            sentry_value_t attachment = sentry_attachment_from_file(large_file);
            sentry_attachment_set_type(
                attachment, SENTRY_ATTACHMENT_TYPE_GENERIC);
            sentry_add_attachment(attachment);
        }
    }

    if (has_arg(argc, argv, "capture-log")) {
        sentry_log_debug("I'm a log message!");
    }
    if (has_arg(argc, argv, "logs-timer")) {
        for (int i = 0; i < 10; i++) {
            sentry_log_info("Informational log nr.%d", i);
        }
        // sleep >5s to trigger logs timer
        sleep_s(6);
        // we should see two envelopes make its way to Sentry
        sentry_log_debug("post-sleep log");
    }
    if (has_arg(argc, argv, "logs-threads")) {
        run_threads(log_thread_func);
    }

    if (has_arg(argc, argv, "capture-metric")) {
        sentry_metrics_count("test.counter", 1, sentry_value_new_null());
    }
    if (has_arg(argc, argv, "capture-metric-all-types")) {
        sentry_metrics_count("test.counter", 1, sentry_value_new_null());
        sentry_metrics_gauge(
            "test.gauge", 42.5, SENTRY_UNIT_PERCENT, sentry_value_new_null());
        sentry_metrics_distribution("test.distribution", 123.456,
            SENTRY_UNIT_MILLISECOND, sentry_value_new_null());
    }
    if (has_arg(argc, argv, "metric-with-attributes")) {
        sentry_value_t attributes = sentry_value_new_object();
        sentry_value_t attr = sentry_value_new_attribute(
            sentry_value_new_string("my_value"), NULL);
        sentry_value_set_by_key(attributes, "my.custom.attribute", attr);
        sentry_metrics_count("test.counter.with.attributes", 1, attributes);
    }
    if (has_arg(argc, argv, "metrics-timer")) {
        for (int i = 0; i < 10; i++) {
            sentry_metrics_count("batch.counter", 1, sentry_value_new_null());
        }
        sleep_s(6);
        sentry_metrics_count("post.sleep.counter", 1, sentry_value_new_null());
    }
    if (has_arg(argc, argv, "metrics-threads")) {
        run_threads(metric_thread_func);
    }
    if (!has_arg(argc, argv, "no-setup")) {
        sentry_set_transaction("test-transaction");
        sentry_set_level(SENTRY_LEVEL_WARNING);
        sentry_set_extra("extra stuff", sentry_value_new_string("some value"));
        sentry_set_extra("…unicode key…",
            // https://xkcd.com/1813/ :-)
            sentry_value_new_string("őá…–🤮🚀¿ 한글 테스트"));
        sentry_set_tag("expected-tag", "some value");
        sentry_set_tag("not-expected-tag", "some value");
        sentry_remove_tag("not-expected-tag");

        sentry_value_t context = sentry_value_new_object();
        sentry_value_set_by_key(
            context, "type", sentry_value_new_string("runtime"));
        sentry_value_set_by_key(
            context, "name", sentry_value_new_string("testing-runtime"));
        sentry_set_context("runtime", context);

        sentry_set_user(sentry_value_new_user(NULL, "some_name", NULL, NULL));

        sentry_value_t default_crumb
            = sentry_value_new_breadcrumb(NULL, "default level is info");
        sentry_add_breadcrumb(default_crumb);

        sentry_value_t debug_crumb = create_debug_crumb("debug crumb");
        sentry_add_breadcrumb(debug_crumb);

        sentry_value_t nl_crumb
            = sentry_value_new_breadcrumb(NULL, "lf\ncrlf\r\nlf\n...");
        sentry_value_set_by_key(
            nl_crumb, "category", sentry_value_new_string("something else"));
        sentry_add_breadcrumb(nl_crumb);
    }

    if (has_arg(argc, argv, "set-trace")) {
        const char *direct_trace_id = "aaaabbbbccccddddeeeeffff00001111";
        const char *direct_parent_span_id = "f0f0f0f0f0f0f0f0";
        sentry_set_trace(direct_trace_id, direct_parent_span_id);
    }

    if (has_arg(argc, argv, "continue-trace")) {
        // the headers of an upstream app, if given
        const char *sentry_trace = getenv("SENTRY_TEST_SENTRY_TRACE");
        const char *baggage = getenv("SENTRY_TEST_BAGGAGE");
        sentry_continue_trace(sentry_trace
                ? sentry_trace
                : "aaaabbbbccccddddeeeeffff00001111-f0f0f0f0f0f0f0f0-1",
            baggage ? baggage
                    : "sentry-trace_id=aaaabbbbccccddddeeeeffff00001111,"
                      "sentry-environment=upstream,sentry-sample_rand=0.25");
    }

    if (has_arg(argc, argv, "iter-trace-headers")) {
        sentry_iter_trace_propagation_headers(report_trace_header, NULL);
    }

    if (has_arg(argc, argv, "replay-context")) {
        // mimics an embedder (e.g. sentry-unreal) that stages replay clips in
        // `<database>/replays/` and announces the active replay on the scope
        sentry_value_t replay = sentry_value_new_object();
        sentry_value_set_by_key(replay, "replay_id",
            sentry_value_new_string("deadbeefdeadbeefdeadbeefdeadbeef"));
        sentry_set_context("replay", replay);
    }

    if (has_arg(argc, argv, "attach-after-init")) {
        // assuming the example / test is run directly from the cmake build
        // directory
        sentry_attach_file("./CMakeCache.txt");
        sentry_value_t bytes
            = sentry_attachment_from_bytes("\xc0\xff\xee", 3, "bytes.bin");
        sentry_attachment_set_content_type(bytes, "application/octet-stream");
        sentry_add_attachment(bytes);
    }

    if (has_arg(argc, argv, "update-release-env")) {
        sentry_set_release("updated-release");
        sentry_set_environment("updated-environment");
    }

    if (has_arg(argc, argv, "acquire-scope")) {
        sentry_scope_t *scope = sentry_scope_acquire();
        sentry_scope_set_tag(scope, "acquired", "yes");
        sentry_scope_set_release(scope, "scope-release");
        sentry_scope_set_environment(scope, "scope-environment");
        sentry_scope_set_user(
            scope, sentry_value_new_user("scope-user", NULL, NULL, NULL));
        sentry_scope_add_breadcrumb(
            scope, sentry_value_new_breadcrumb(NULL, "acquired breadcrumb"));
        sentry_scope_attach_bytes(scope, "scope", 5, "scope.txt");
        sentry_scope_release(scope);
    }

    if (has_arg(argc, argv, "clear-scope")) {
        sentry_scope_t *scope = sentry_scope_acquire();
        sentry_scope_clear(scope);
        sentry_scope_release(scope);
    }

    if (has_arg(argc, argv, "start-session")) {
        sentry_start_session();
    }

    if (has_arg(argc, argv, "overflow-breadcrumbs")) {
        const char *breadcrumb_count
            = get_arg_value(argc, argv, "breadcrumb-count");
        size_t count
            = breadcrumb_count ? strtoull(breadcrumb_count, NULL, 10) : 101;
        for (size_t i = 0; i < count; i++) {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%zu", i);
            sentry_add_breadcrumb(sentry_value_new_breadcrumb(0, buffer));
        }
    }

    if (has_arg(argc, argv, "clear-attachments")) {
        sentry_clear_attachments();
    }

    if (has_arg(argc, argv, "capture-with-scope")) {
        sentry_scope_t *scope = sentry_local_scope_new();

        sentry_value_t event = sentry_value_new_message_event(
            SENTRY_LEVEL_INFO, NULL, "Hello Scope!");

        sentry_value_t default_crumb
            = sentry_value_new_breadcrumb(NULL, "default level is info");
        sentry_scope_add_breadcrumb(scope, default_crumb);

        sentry_value_t debug_crumb = create_debug_crumb("scoped crumb");
        sentry_scope_add_breadcrumb(scope, debug_crumb);

        if (has_arg(argc, argv, "attach-to-scope")) {
            // assuming the example / test is run directly from the cmake build
            // directory
            sentry_scope_attach_file(scope, "./CMakeCache.txt");
            sentry_value_t bytes
                = sentry_attachment_from_bytes("\xc0\xff\xee", 3, "bytes.bin");
            sentry_attachment_set_content_type(
                bytes, "application/octet-stream");
            sentry_scope_add_attachment(scope, bytes);
        }

        if (has_arg(argc, argv, "set-scope-trace")) {
            const char *scope_trace_id = "11112222333344445555666677778888";
            const char *scope_parent_span_id = "0f0f0f0f0f0f0f0f";
            sentry_scope_set_trace(scope, scope_trace_id, scope_parent_span_id);
        }

        sentry_scope_capture_event(scope, event, NULL);
    }

    if (has_arg(argc, argv, "capture-multiple")) {
        for (size_t i = 0; i < 10; i++) {
            char buffer[10];
            snprintf(buffer, 10, "Event #%zu", i);

            sentry_value_t event = sentry_value_new_message_event(
                SENTRY_LEVEL_INFO, NULL, buffer);
            sentry_capture_event(event);
        }
    }

    if (has_arg(argc, argv, "reinstall")) {
        sentry_reinstall_backend();
    }

    if (has_arg(argc, argv, "attach-custom-filename")) {
        // assuming the example / test is run directly from the cmake build
        // directory
        sentry_value_t attachment
            = sentry_attachment_from_file("./CMakeCache.txt");
        sentry_attachment_set_filename(attachment, "custom-name.log");
        sentry_attachment_set_content_type(attachment, "application/zstd");
        sentry_add_attachment(attachment);
    }

    if (has_arg(argc, argv, "flush")) {
        sentry_flush(10000);
    }

    if (has_arg(argc, argv, "sleep")) {
        sleep_s(10);
    }

    if (has_arg(argc, argv, "app-hang")) {
        printf("app-hang: start\n");
        fflush(stdout);

        // A couple of heartbeats to latch this (main) thread as the monitored
        // thread and keep it fresh.
        for (int i = 0; i < 3; i++) {
            sentry_app_hang_heartbeat();
            sleep_ms(100);
        }

        printf("app-hang: doing some heavy work now (going to sleep)\n");
        fflush(stdout);

        // Block the monitored thread past the configured timeout so the
        // watchdog samples this hung thread and captures an AppHang event.
#if !defined(_WIN32)
        const char *spike_kind = getenv("SPIKE_HANG");
        if (spike_kind && *spike_kind) {
            const char *spike_ms = getenv("SPIKE_HANG_MS");
            spike_hang(spike_kind,
                spike_ms ? (unsigned)strtoul(spike_ms, NULL, 10) : 8000);
        } else
#endif
            sleep_s(3);

        printf("app-hang: finishing\n");
        fflush(stdout);
    }

    if (has_arg(argc, argv, "test-logger-before-crash")) {
        // Output marker directly using printf for test parsing
        printf("pre-crash-log-message\n");
        fflush(stdout);
    }

    if (has_arg(argc, argv, "open-transaction")) {
        // Leave a transaction + nested children unfinished; the crash
        // auto-finalize should close them all.
        sentry_transaction_context_t *otx_ctx
            = sentry_transaction_context_new("open.tx", "op");
        sentry_transaction_t *otx
            = sentry_transaction_start(otx_ctx, sentry_value_new_null());
        sentry_set_transaction_object(otx);
        sentry_span_t *ospan
            = sentry_transaction_start_child(otx, "open.span", NULL);
        sentry_set_span(
            sentry_span_start_child(ospan, "open.grand.span", NULL));
    }

    const char *allocation_mib = get_arg_value(argc, argv, "large-allocation");
    if (allocation_mib) {
        const size_t size = strtoul(allocation_mib, NULL, 10) * 1024 * 1024;
        char *allocation = malloc(size);
        if (allocation) {
            const size_t touched
                = has_arg(argc, argv, "sparse-allocation") ? 32 : size;
            memset(allocation + size - touched, 0xA5, touched);
        }
    }

    if (has_arg(argc, argv, "crash")) {
        sentry_crash();
    }
    if (has_arg(argc, argv, "crash-null")) {
        trigger_null_call();
    }
#ifdef SENTRY_PLATFORM_LINUX
    if (has_arg(argc, argv, "crash-high-address")) {
#    ifdef MAP_FIXED_NOREPLACE
        void *address = (void *)(uintptr_t)0xf1234000;
        size_t page_size = (size_t)sysconf(_SC_PAGESIZE);
        void *page = mmap(address, page_size, PROT_NONE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (page == address) {
            *(volatile char *)page = 1;
        }
        if (page != MAP_FAILED) {
            munmap(page, page_size);
        }
#    endif
        sentry_close();
        return 77;
    }
#endif
    if (has_arg(argc, argv, "stack-overflow")) {
        trigger_stack_overflow();
    }
    if (has_arg(argc, argv, "oom")) {
        trigger_oom();
    }
    if (has_arg(argc, argv, "oom-exhaust")) {
        trigger_oom_exhaust();
    }
#if defined(SENTRY_PLATFORM_WINDOWS) && !defined(__MINGW32__)                  \
    && !defined(__MINGW64__)
    if (has_arg(argc, argv, "fastfail")) {
        trigger_fastfail_crash();
    }
    if (has_arg(argc, argv, "invalid-parameter")) {
        trigger_invalid_parameter();
    }
    if (has_arg(argc, argv, "stack-buffer-overrun")) {
        trigger_stack_buffer_overrun();
    }
    if (has_arg(argc, argv, "heap-corruption")) {
        trigger_heap_corruption();
    }
#endif
    if (has_arg(argc, argv, "assert")) {
        assert(0);
    }
    if (has_arg(argc, argv, "abort")) {
#if defined(_WIN32) && (defined(_MSC_VER) || defined(_UCRT))
        // Suppress the Windows abort dialog that would block CI
        _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
        abort();
    }
#ifdef SENTRY_PLATFORM_UNIX
    if (has_arg(argc, argv, "raise")) {
        raise(SIGSEGV);
    }
    if (has_arg(argc, argv, "kill")) {
        kill(getpid(), SIGSEGV);
    }
#endif
#ifdef SENTRY_TEST_MALLOC_LOCK
    if (has_arg(argc, argv, "crash-malloc-locked")) {
        // returns only if the allocator cannot be locked
        crash_malloc_locked(sentry_crash);
        sentry_close();
        return 77;
    }
#endif

    if (has_arg(argc, argv, "capture-event")) {
        sentry_value_t event = sentry_value_new_message_event(
            SENTRY_LEVEL_INFO, "my-logger", "Hello World!");
        if (has_arg(argc, argv, "add-stacktrace")) {
            sentry_value_t thread
                = sentry_value_new_thread(get_current_thread_id(), "main");
            sentry_value_set_stacktrace(thread, NULL, 0);
            sentry_event_add_thread(event, thread);
        }
        sentry_capture_event(event);
    }
    if (has_arg(argc, argv, "user-consent-give")) {
        sentry_user_consent_give();
        sentry_flush(10000);
    }
    if (has_arg(argc, argv, "offline-mode-disable")) {
        sentry_set_offline(0);
        sentry_flush(10000);
    }
    if (has_arg(argc, argv, "capture-exception")) {
        sentry_value_t exc = sentry_value_new_exception(
            "ParseIntError", "invalid digit found in string");
        if (has_arg(argc, argv, "add-stacktrace")) {
            sentry_value_set_stacktrace(exc, NULL, 0);
        }
        sentry_value_t event = sentry_value_new_event();
        sentry_event_add_exception(event, exc);

        sentry_capture_event(event);
    }
    if (has_arg(argc, argv, "capture-user-feedback")) {
        sentry_value_t user_feedback = sentry_value_new_feedback(
            "some-message", "some-email", "some-name", NULL);

        sentry_capture_feedback(user_feedback);
    }
    if (has_arg(argc, argv, "capture-user-feedback-with-attachment")) {
        sentry_value_t user_feedback = sentry_value_new_feedback(
            "some-message", "some-email", "some-name", NULL);

        // Create a hint and attach both file and byte data
        sentry_hint_t *hint = sentry_hint_new();

        // Create a temporary file for the attachment
        const char *attachment_path = ".sentry-test-feedback-attachment";
        FILE *f = fopen(attachment_path, "w");
        if (f) {
            fprintf(f, "This is feedback attachment content");
            fclose(f);
        }

        // Attach a file
        sentry_hint_attach_file(hint, attachment_path);

        // Attach bytes data (e.g., binary data from memory)
        const char *binary_data = "binary attachment data";
        sentry_hint_attach_bytes(
            hint, binary_data, strlen(binary_data), "additional-info.txt");

        // Capture feedback with attachments
        sentry_capture_feedback_with_hint(user_feedback, hint);

        // Clean up the temporary file
        remove(attachment_path);
    }
    if (has_arg(argc, argv, "capture-transaction")) {
        sentry_transaction_context_t *tx_ctx
            = sentry_transaction_context_new("little.teapot",
                "Short and stout here is my handle and here is my spout");

        if (has_arg(argc, argv, "unsample-tx")) {
            sentry_transaction_context_set_sampled(tx_ctx, 0);
        }

        sentry_value_t custom_sampling_ctx = sentry_value_new_object();
        sentry_value_set_by_key(
            custom_sampling_ctx, "b", sentry_value_new_int32(42));

        if (has_arg(argc, argv, "update-tx-from-header")) {
            const char *trace_header
                = "2674eb52d5874b13b560236d6c79ce8a-a0f9fdf04f1a63df";
            sentry_transaction_context_update_from_header(
                tx_ctx, "sentry-trace", trace_header);
        }
        if (has_arg(argc, argv, "incoming-trace")) {
            sentry_transaction_context_update_from_header(tx_ctx,
                "sentry-trace",
                "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa-bbbbbbbbbbbbbbbb-1");
        }
        if (has_arg(argc, argv, "incoming-baggage")) {
            sentry_transaction_context_update_from_header(tx_ctx, "baggage",
                "sentry-org_id=123456,sentry-environment=upstream,"
                "sentry-release=upstream-app%401.0");
        }
        if (has_arg(argc, argv, "incoming-baggage-mismatch")) {
            sentry_transaction_context_update_from_header(tx_ctx, "baggage",
                "sentry-org_id=99999,sentry-environment=upstream");
        }

        sentry_transaction_t *tx
            = sentry_transaction_start(tx_ctx, custom_sampling_ctx);

        sentry_transaction_set_data(
            tx, "url", sentry_value_new_string("https://example.com"));

        if (has_arg(argc, argv, "error-status")) {
            sentry_transaction_set_status(
                tx, SENTRY_SPAN_STATUS_INTERNAL_ERROR);
        }

        if (has_arg(argc, argv, "child-spans")) {
            sentry_span_t *child
                = sentry_transaction_start_child(tx, "littler.teapot", NULL);
            sentry_span_t *grandchild
                = sentry_span_start_child(child, "littlest.teapot", NULL);

            sentry_span_set_data(
                child, "span_data_says", sentry_value_new_string("hi!"));

            if (has_arg(argc, argv, "error-status")) {
                sentry_span_set_status(child, SENTRY_SPAN_STATUS_NOT_FOUND);
                sentry_span_set_status(
                    grandchild, SENTRY_SPAN_STATUS_ALREADY_EXISTS);
            }

            sentry_span_finish(grandchild);
            sentry_span_finish(child);
        }

        if (has_arg(argc, argv, "scope-transaction-event")) {
            sentry_set_transaction_object(tx);
            sentry_value_t event = sentry_value_new_message_event(
                SENTRY_LEVEL_INFO, "my-logger", "Hello World!");
            sentry_capture_event(event);
            if (has_arg(argc, argv, "logs-scoped-transaction")) {
                sentry_log_debug("logging during scoped transaction event");
            }
            if (has_arg(argc, argv, "metrics-scoped-transaction")) {
                sentry_metrics_count(
                    "scoped.transaction.metric", 1, sentry_value_new_null());
            }
        }

        sentry_transaction_finish(tx);
        if (has_arg(argc, argv, "logs-scoped-transaction")) {
            sentry_log_debug("logging after scoped transaction event");
        }
    }

    if (has_arg(argc, argv, "capture-minidump")) {
        sentry_capture_minidump("minidump.dmp");
    }

    // make sure everything flushes
    sentry_close();

    if (has_arg(argc, argv, "sleep-after-shutdown")) {
        sleep_s(5);
    }

    if (has_arg(argc, argv, "crash-after-shutdown")) {
        sentry_crash();
    }

    return EXIT_SUCCESS;
}
