#include "sentry_scope.h"
#include "sentry_alloc.h"
#include "sentry_attachment.h"
#include "sentry_backend.h"
#include "sentry_core.h"
#include "sentry_cuda.h"
#include "sentry_database.h"
#include "sentry_envelope.h"
#include "sentry_options.h"
#include "sentry_os.h"
#include "sentry_ringbuffer.h"
#include "sentry_string.h"
#include "sentry_symbolizer.h"
#include "sentry_sync.h"
#include "sentry_tracing.h"
#include "sentry_transport.h"
#include "sentry_uuid.h"
#include "sentry_value.h"

#include <math.h>
#include <stdlib.h>

#ifdef SENTRY_BACKEND_CRASHPAD
#    define SENTRY_BACKEND "crashpad"
#elif defined(SENTRY_BACKEND_BREAKPAD)
#    define SENTRY_BACKEND "breakpad"
#elif defined(SENTRY_BACKEND_INPROC)
#    define SENTRY_BACKEND "inproc"
#elif defined(SENTRY_BACKEND_NATIVE)
#    define SENTRY_BACKEND "native"
#endif

static const sentry_level_t SENTRY_LEVEL_NONE = SENTRY_LEVEL_TRACE - 1;

struct sentry_scope_data_s {
    sentry_rwlock_t rwlock;

    sentry_value_t release;
    sentry_value_t environment;
    sentry_value_t transaction;
    sentry_value_t fingerprint;
    sentry_value_t user;
    sentry_value_t tags;
    sentry_value_t extra;
    sentry_value_t attributes;
    sentry_value_t contexts;
    sentry_value_t propagation_context;
    sentry_ringbuffer_t *breadcrumbs;
    sentry_value_t dynamic_sampling_context;
    sentry_level_t level;
    sentry_uuid_t last_event_id;
    sentry_value_t client_sdk;
    sentry_value_t attachments;

    // The span attached to this scope, if any.
    //
    // Conceptually, every transaction is a span, so it should be possible to
    // attach spans or transactions to a scope. But sentry_span_t and
    // sentry_transaction_t are unrelated types in the native SDK, so we need
    // two distinct pointers. At most one of them should ever be non-null.
    // Whenever possible, `transaction` should pull its value from the
    // `name` property nested in transaction_object or span.
    sentry_transaction_t *transaction_object;
    sentry_span_t *span;
    bool trace_managed;
};

typedef struct scope_access_s {
    sentry_scope_data_t *data;
    size_t depth;
    bool write;
    bool pooled;
    struct scope_access_s *next;
} scope_access_t;

static long g_scope_initialized = 0;
static sentry_scope_data_t g_scope_data = { 0 };
static sentry_scope_t g_scope = { .refcount = -1, .data = &g_scope_data };
static sentry_scope_t *g_isolation_scope = NULL;
// keep common scope access off the heap during capture:
// 1. global scope
// 2. isolation scope
// 3. local or user scope
// 4. a nested user scope, e.g. a clone batched inside its source's batch
// deeper nesting falls back to the heap
#define SCOPE_ACCESS_POOL_SIZE 4
#ifdef _MSC_VER
static __declspec(thread) scope_access_t *g_scope_access;
static __declspec(thread) scope_access_t
    g_scope_access_pool[SCOPE_ACCESS_POOL_SIZE];
#    define SCOPE_ACCESS_NOINLINE __declspec(noinline)
#else
static __thread scope_access_t *g_scope_access;
static __thread scope_access_t g_scope_access_pool[SCOPE_ACCESS_POOL_SIZE];
#    define SCOPE_ACCESS_NOINLINE __attribute__((noinline))
#endif

// the first TLS access on a thread may allocate (e.g. on macOS), so keep it out
// of line where compilers cannot hoist it above the signal handler checks
static SCOPE_ACCESS_NOINLINE scope_access_t **
scope_access_list(void)
{
    return &g_scope_access;
}

static SCOPE_ACCESS_NOINLINE scope_access_t *
scope_access_pool(void)
{
    return g_scope_access_pool;
}

#ifdef SENTRY__MUTEX_INIT_DYN
SENTRY__MUTEX_INIT_DYN(g_lock)
#else
static sentry_mutex_t g_lock = SENTRY__MUTEX_INIT;
#endif

static scope_access_t *
scope_data_get_access(const sentry_scope_data_t *data)
{
#ifndef SENTRY_PLATFORM_WINDOWS
    // avoid dynamic TLS access during signal handling
    if (!sentry__block_for_signal_handler()) {
        return NULL;
    }
#endif
    for (scope_access_t *access = *scope_access_list(); access;
        access = access->next) {
        if (access->data == data) {
            return access;
        }
    }
    return NULL;
}

static bool
scope_data_read_lock(const sentry_scope_data_t *data)
{
    if (scope_data_get_access(data)) {
        return false;
    }
    sentry__rwlock_read_lock((sentry_rwlock_t *)&data->rwlock);
    return true;
}

static void
scope_data_read_unlock(const sentry_scope_data_t *data, bool locked)
{
    if (locked) {
        sentry__rwlock_read_unlock((sentry_rwlock_t *)&data->rwlock);
    }
}

static bool
scope_data_write_lock(sentry_scope_data_t *data)
{
    scope_access_t *access = scope_data_get_access(data);
    assert(!access || access->write);
    if (access && access->write) {
        return false;
    }
    sentry__rwlock_write_lock(&data->rwlock);
    return true;
}

static void
scope_data_write_unlock(sentry_scope_data_t *data, bool locked)
{
    if (locked) {
        sentry__rwlock_write_unlock(&data->rwlock);
    }
}

#define SENTRY_SCOPE_READ_LOCK(Data)                                           \
    for (const sentry_scope_data_t *_locked_data = (Data); _locked_data;       \
        _locked_data = NULL)                                                   \
        for (bool _lock_acquired = scope_data_read_lock(_locked_data),         \
                  _locked_once = true;                                         \
            _locked_once;                                                      \
            scope_data_read_unlock(_locked_data, _lock_acquired),              \
                  _locked_once = false)

#define SENTRY_SCOPE_WRITE_LOCK(Data)                                          \
    for (sentry_scope_data_t *_locked_data = (Data); _locked_data;             \
        _locked_data = NULL)                                                   \
        for (bool _lock_acquired = scope_data_write_lock(_locked_data),        \
                  _locked_once = true;                                         \
            _locked_once;                                                      \
            scope_data_write_unlock(_locked_data, _lock_acquired),             \
                  _locked_once = false)

static size_t begin_scope_notify(sentry_scope_t *scope);
static void end_scope_notify(sentry_scope_t *scope);
static sentry_options_t *ref_options(const sentry_scope_t *scope);

// notify observers registered before this notification started
#define SENTRY_SCOPE_NOTIFY(scope, callback, ...)                              \
    do {                                                                       \
        size_t _end = begin_scope_notify(scope);                               \
        for (size_t _i = 0; _i < _end && _i < (scope)->num_observers; _i++) {  \
            sentry_scope_observer_t *_observer = (scope)->observers[_i];       \
            if (_observer && _observer->callback) {                            \
                _observer->callback(_observer->data, __VA_ARGS__);             \
            }                                                                  \
        }                                                                      \
        end_scope_notify(scope);                                               \
    } while (0)

#define SENTRY_SCOPE_NOTIFY_OWNED(Scope, Callback, Value)                      \
    do {                                                                       \
        sentry_value_t _notify_value = (Value);                                \
        SENTRY_SCOPE_NOTIFY(Scope, Callback, _notify_value);                   \
        sentry_value_decref(_notify_value);                                    \
    } while (0)

static sentry_value_t
get_client_sdk(void)
{
    sentry_value_t client_sdk = sentry_value_new_object();

    // the SDK is not initialized yet, fallback to build-time value
    sentry_value_t sdk_name = sentry_value_new_string(SENTRY_SDK_NAME);
    sentry_value_set_by_key(client_sdk, "name", sdk_name);

    sentry_value_t version = sentry_value_new_string(SENTRY_SDK_VERSION);
    sentry_value_set_by_key(client_sdk, "version", version);

    sentry_value_t package = sentry_value_new_object();

    sentry_value_t package_name
        = sentry_value_new_string("github:getsentry/sentry-native");
    sentry_value_set_by_key(package, "name", package_name);

    sentry_value_incref(version);
    sentry_value_set_by_key(package, "version", version);

    sentry_value_t packages = sentry_value_new_list();
    sentry_value_append(packages, package);
    sentry_value_set_by_key(client_sdk, "packages", packages);

#ifdef SENTRY_BACKEND
    sentry_value_t integrations = sentry_value_new_list();
    sentry_value_append(integrations, sentry_value_new_string(SENTRY_BACKEND));
    sentry_value_set_by_key(client_sdk, "integrations", integrations);
#endif

    return client_sdk;
}

static void
init_scope_data(sentry_scope_data_t *data, size_t max_breadcrumbs)
{
    data->release = sentry_value_new_null();
    data->environment = sentry_value_new_null();
    data->transaction = sentry_value_new_null();
    data->fingerprint = sentry_value_new_null();
    data->user = sentry_value_new_null();
    data->tags = sentry_value_new_object();
    data->extra = sentry_value_new_object();
    data->attributes = sentry_value_new_object();
    data->contexts = sentry_value_new_object();
    data->propagation_context = sentry_value_new_object();
    data->breadcrumbs = sentry__ringbuffer_new(max_breadcrumbs);
    data->dynamic_sampling_context = sentry_value_new_object();
    data->level = SENTRY_LEVEL_NONE;
    data->last_event_id = sentry_uuid_nil();
    data->client_sdk = sentry_value_new_null();
    data->attachments = sentry_value_new_list();
    data->transaction_object = NULL;
    data->span = NULL;
    data->trace_managed = true;
}

static void
cleanup_scope_data(sentry_scope_data_t *data)
{
    sentry_value_decref(data->release);
    sentry_value_decref(data->environment);
    sentry_value_decref(data->transaction);
    sentry_value_decref(data->fingerprint);
    sentry_value_decref(data->user);
    sentry_value_decref(data->tags);
    sentry_value_decref(data->extra);
    sentry_value_decref(data->attributes);
    sentry_value_decref(data->contexts);
    sentry_value_decref(data->propagation_context);
    sentry__ringbuffer_free(data->breadcrumbs);
    sentry_value_decref(data->dynamic_sampling_context);
    sentry_value_decref(data->client_sdk);
    sentry_value_decref(data->attachments);
    sentry__transaction_decref(data->transaction_object);
    sentry__span_decref(data->span);
}

static sentry_scope_data_t *
new_scope_data(void)
{
    sentry_scope_data_t *data = SENTRY_MAKE(sentry_scope_data_t);
    if (data) {
        sentry__rwlock_init(&data->rwlock);
        init_scope_data(data, SENTRY_BREADCRUMBS_MAX);
    }
    return data;
}

static void
free_scope_data(sentry_scope_data_t *data)
{
    if (!data) {
        return;
    }
    cleanup_scope_data(data);
    sentry__rwlock_free(&data->rwlock);
    sentry_free(data);
}

static void
clear_scope_data(sentry_scope_data_t *data)
{
    SENTRY_SCOPE_WRITE_LOCK (data) {
        // Keep the propagation and dynamic sampling contexts across clears so
        // telemetry captured afterwards continues on the same trace.
        bool trace_managed = data->trace_managed;
        sentry_value_t propagation_context
            = sentry_value_incref(data->propagation_context);
        sentry_value_t dynamic_sampling_context
            = sentry_value_incref(data->dynamic_sampling_context);

        size_t max_breadcrumbs = data->breadcrumbs ? data->breadcrumbs->max_size
                                                   : SENTRY_BREADCRUMBS_MAX;
        cleanup_scope_data(data);
        init_scope_data(data, max_breadcrumbs);

        sentry_value_decref(data->propagation_context);
        sentry_value_decref(data->dynamic_sampling_context);
        data->propagation_context = propagation_context;
        data->dynamic_sampling_context = dynamic_sampling_context;
        data->trace_managed = trace_managed;
    }
}

static sentry_scope_data_t *
clone_scope_data(const sentry_scope_data_t *source)
{
    sentry_scope_data_t *clone = SENTRY_MAKE(sentry_scope_data_t);
    if (!clone) {
        return NULL;
    }

    sentry__rwlock_init(&clone->rwlock);
    SENTRY_SCOPE_READ_LOCK (source) {
        clone->release = sentry__value_clone(source->release);
        clone->environment = sentry__value_clone(source->environment);
        clone->transaction = sentry__value_clone(source->transaction);
        clone->fingerprint = sentry__value_clone(source->fingerprint);
        clone->user = sentry__value_clone(source->user);
        clone->tags = sentry__value_clone(source->tags);
        clone->extra = sentry__value_clone(source->extra);
        clone->attributes = sentry__value_clone(source->attributes);
        clone->contexts = sentry__value_clone(source->contexts);
        clone->propagation_context
            = sentry__value_clone(source->propagation_context);
        clone->breadcrumbs = sentry__ringbuffer_clone(source->breadcrumbs);
        clone->dynamic_sampling_context
            = sentry__value_clone(source->dynamic_sampling_context);
        if (sentry_value_is_frozen(source->dynamic_sampling_context)) {
            sentry_value_freeze(clone->dynamic_sampling_context);
        }
        clone->level = source->level;
        clone->last_event_id = source->last_event_id;
        clone->client_sdk = sentry__value_clone(source->client_sdk);
        clone->attachments = sentry__attachments_clone(source->attachments);
        clone->transaction_object = source->transaction_object;
        sentry__transaction_incref(clone->transaction_object);
        clone->span = source->span;
        sentry__span_incref(clone->span);
        clone->trace_managed = source->trace_managed;
    }

    return clone;
}

static void
generate_propagation_context(sentry_value_t propagation_context)
{
    sentry_value_set_by_key(
        propagation_context, "trace", sentry_value_new_object());
    sentry_uuid_t trace_id = sentry_uuid_new_v4();
    sentry_uuid_t span_id = sentry_uuid_new_v4();
    sentry_value_set_by_key(
        sentry_value_get_by_key(propagation_context, "trace"), "trace_id",
        sentry__value_new_internal_uuid(&trace_id));
    sentry_value_set_by_key(
        sentry_value_get_by_key(propagation_context, "trace"), "span_id",
        sentry__value_new_span_uuid(&span_id));
    sentry__generate_sample_rand(
        sentry_value_get_by_key(propagation_context, "trace"));
}

void
sentry__scope_update_dsc(sentry_scope_t *scope, const sentry_options_t *options)
{
    sentry_scope_data_t *data = scope->data;
    sentry_value_t dsc = sentry_value_new_object();

    if (options->dsn) {
        sentry_value_set_by_key(dsc, "public_key",
            sentry_value_new_string(options->dsn->public_key));
    }
    const char *org_id = sentry__options_get_org_id(options);
    if (org_id) {
        sentry_value_set_by_key(dsc, "org_id", sentry_value_new_string(org_id));
    }
    sentry_value_set_by_key(dsc, "sample_rate",
        sentry_value_new_double(options->traces_sample_rate));
    if (options->traces_sampler) {
        sentry_value_set_by_key(
            dsc, "sample_rate", sentry_value_new_double(1.0));
    }

    sentry_value_t parent_trace = scope->parent
        ? sentry__scope_load_trace_context(scope->parent)
        : sentry_value_new_null();
    SENTRY_SCOPE_WRITE_LOCK (data) {
        sentry_value_t trace
            = sentry_value_get_by_key(data->propagation_context, "trace");
        sentry_value_t sample_rand
            = sentry_value_get_by_key_owned(trace, "sample_rand");
        if (sentry_value_is_null(trace) && scope->parent) {
            sample_rand
                = sentry_value_get_by_key_owned(parent_trace, "sample_rand");
        }
        sentry_value_set_by_key(dsc, "sample_rand", sample_rand);
        sentry__value_replace(&data->dynamic_sampling_context, dsc);
    }
    sentry_value_decref(parent_trace);
}

static bool
value_has_span_id(sentry_value_t value, const char *span_id)
{
    const char *value_span_id
        = sentry_value_as_string(sentry_value_get_by_key(value, "span_id"));
    return sentry__string_eq(value_span_id, span_id);
}

static bool
init_scope(sentry_scope_t *scope, sentry_scope_data_t *data)
{
    scope->refcount = 1;
    scope->data = data ? data : new_scope_data();
    if (!scope->data) {
        return false;
    }
    scope->observers = NULL;
    scope->num_observers = 0;
    scope->is_notifying = 0;
    scope->pending_flush = false;
    scope->state = NULL;
    scope->parent = NULL;
    sentry__mutex_init(&scope->observers_lock);
    scope->one_shot = false;
    return true;
}

static const sentry_scope_t *
get_global_scope(void)
{
    if (sentry__atomic_fetch(&g_scope_initialized)) {
        return &g_scope;
    }
#ifndef SENTRY_PLATFORM_WINDOWS
    if (!sentry__block_for_signal_handler()) {
        return NULL;
    }
#endif
    SENTRY__MUTEX_INIT_DYN_ONCE(g_lock);
    sentry__mutex_lock(&g_lock);
    if (!sentry__atomic_fetch(&g_scope_initialized)) {
        sentry_scope_data_t *data = &g_scope_data;
        sentry__rwlock_init(&data->rwlock);
        init_scope_data(data, 0);
        data->level = SENTRY_LEVEL_ERROR;
        data->trace_managed = false;
        sentry_value_t contexts = data->contexts;
        sentry_value_t sdk = get_client_sdk();
        if (sentry_value_is_null(contexts) || sentry_value_is_null(sdk)) {
            cleanup_scope_data(data);
            sentry__rwlock_free(&data->rwlock);
            sentry_value_decref(sdk);
            sentry__mutex_unlock(&g_lock);
            return NULL;
        }
        sentry_value_t defaults = sentry__build_contexts();
        sentry__value_merge_objects(contexts, defaults);
        sentry_value_decref(defaults);
        sentry_value_freeze(contexts);
        sentry_value_freeze(sdk);
        sentry__value_replace(&data->client_sdk, sdk);
        sentry__mutex_init(&g_scope.observers_lock);
        sentry__atomic_store(&g_scope_initialized, 1);
    }
    sentry__mutex_unlock(&g_lock);
    return &g_scope;
}

static bool
init_global_scope(const sentry_options_t *options)
{
    const sentry_scope_t *scope = get_global_scope();
    if (!scope) {
        return false;
    }
    sentry_value_t sdk = get_client_sdk();
    if (sentry_value_is_null(sdk)) {
        return false;
    }
    if (options->sdk_name) {
        sentry_value_set_by_key(
            sdk, "name", sentry_value_new_string(options->sdk_name));
    }
    sentry_value_t integrations = sentry_value_get_by_key(sdk, "integrations");
    for (size_t i = 0; i < options->num_integrations; i++) {
        const char *name = options->integrations[i]->name;
        if (!name) {
            continue;
        }
        if (sentry_value_is_null(integrations)) {
            sentry_value_set_by_key(
                sdk, "integrations", sentry_value_new_list());
            integrations = sentry_value_get_by_key(sdk, "integrations");
        }
        sentry_value_append(integrations, sentry_value_new_string(name));
    }
    sentry_value_freeze(sdk);
    sentry_value_t attachments
        = sentry__attachments_clone(options->attachments);
    sentry_value_freeze(attachments);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(&scope->data->client_sdk, sdk);
        sentry__value_replace(&scope->data->attachments, attachments);
        sentry__value_replace(
            &scope->data->release, sentry_value_new_string(options->release));
        sentry__value_replace(&scope->data->environment,
            sentry_value_new_string(options->environment));
    }
    return true;
}

static void
reset_global_scope(void)
{
    if (!sentry__atomic_fetch(&g_scope_initialized)) {
        return;
    }
    sentry_value_t sdk = get_client_sdk();
    sentry_value_freeze(sdk);
    sentry_scope_data_t *data = &g_scope_data;
    SENTRY_SCOPE_WRITE_LOCK (data) {
        sentry__value_replace(&data->client_sdk, sdk);
        sentry__value_replace(&data->attachments, sentry_value_new_list());
        sentry__value_replace(&data->release, sentry_value_new_null());
        sentry__value_replace(&data->environment, sentry_value_new_null());
    }
}

static sentry_scope_t *
alloc_scope(void)
{
    sentry_scope_t *scope = SENTRY_MAKE(sentry_scope_t);
    if (!scope) {
        return NULL;
    }

    if (!init_scope(scope, NULL)) {
        sentry_free(scope);
        return NULL;
    }
    return scope;
}

static sentry_scope_t *
new_isolation_scope(void)
{
    const sentry_scope_t *global = get_global_scope();
    if (!global) {
        return NULL;
    }
    sentry_scope_t *scope = alloc_scope();
    if (scope) {
        scope->parent = sentry__scope_incref(global);
    }
    return scope;
}

bool
sentry__scope_init(const sentry_options_t *options)
{
    if (!init_global_scope(options)) {
        return false;
    }
    sentry_scope_t *scope = new_isolation_scope();
    if (!scope) {
        reset_global_scope();
        return false;
    }

    SENTRY__MUTEX_INIT_DYN_ONCE(g_lock);
    sentry__mutex_lock(&g_lock);
    sentry_scope_t *old_scope = g_isolation_scope;
    g_isolation_scope = scope;
    sentry__mutex_unlock(&g_lock);
    sentry__scope_decref(old_scope);
    return true;
}

static void
cleanup_observers(sentry_scope_t *scope)
{
    for (size_t i = 0; i < scope->num_observers; i++) {
        sentry_free(scope->observers[i]);
    }
    sentry_free(scope->observers);
    scope->observers = NULL;
    scope->num_observers = 0;
    scope->is_notifying = 0;
    scope->pending_flush = false;
}

static void
cleanup_scope(sentry_scope_t *scope)
{
    free_scope_data(scope->data);
    scope->data = NULL;
    cleanup_observers(scope);
    sentry__mutex_free(&scope->observers_lock);
    sentry__scope_decref((sentry_scope_t *)scope->parent);
}

sentry_scope_t *
sentry__scope_incref(const sentry_scope_t *scope)
{
    if (scope && sentry__atomic_fetch((long *)&scope->refcount) >= 0) {
        sentry__atomic_fetch_and_add((long *)&scope->refcount, 1);
    }
    return (sentry_scope_t *)scope;
}

void
sentry__scope_decref(sentry_scope_t *scope)
{
    if (!scope || sentry__atomic_fetch(&scope->refcount) < 0) {
        return;
    }

    if (sentry__atomic_fetch_and_add(&scope->refcount, -1) != 1) {
        return;
    }
    cleanup_scope(scope);
    sentry_free(scope);
}

void
sentry__scope_cleanup(void)
{
    // a concurrent init may have completed since close released the options
    if (sentry__options_lock()) {
        sentry__options_unlock();
        return;
    }
    reset_global_scope();
    SENTRY__MUTEX_INIT_DYN_ONCE(g_lock);
    sentry__mutex_lock(&g_lock);
    sentry__options_unlock();
    sentry_scope_t *scope = g_isolation_scope;
    g_isolation_scope = NULL;
    sentry__mutex_unlock(&g_lock);
    sentry__scope_decref(scope);
}

sentry_scope_t *
sentry_scope_acquire(void)
{
#ifndef SENTRY_PLATFORM_WINDOWS
    // avoid dynamic mutex initialization in the signal handler
    if (!sentry__block_for_signal_handler()) {
        return sentry__scope_incref(g_isolation_scope);
    }
#endif
    SENTRY__MUTEX_INIT_DYN_ONCE(g_lock);
    sentry__mutex_lock(&g_lock);
    if (!g_isolation_scope) {
        g_isolation_scope = new_isolation_scope();
    }
    sentry_scope_t *scope = sentry__scope_incref(g_isolation_scope);
    sentry__mutex_unlock(&g_lock);
    return scope;
}

static void
flush_scope(sentry_scope_t *scope)
{
    if (!scope) {
        return;
    }

    sentry__mutex_lock(&scope->observers_lock);
    scope_access_t *access = scope_data_get_access(scope->data);
    if (scope->pending_flush && !scope->is_notifying
        && (!access || !access->write)) {
        scope->pending_flush = false;
        size_t end = begin_scope_notify(scope);
        for (size_t i = 0; i < end && i < scope->num_observers; i++) {
            sentry_scope_observer_t *observer = scope->observers[i];
            if (observer && observer->flush) {
                observer->flush(observer->data);
            }
        }
        end_scope_notify(scope);
    }
    sentry__mutex_unlock(&scope->observers_lock);
}

void
sentry__scope_set_state(sentry_scope_t *scope, void *state)
{
    sentry__mutex_lock(&scope->observers_lock);
    scope->state = state;
    sentry__mutex_unlock(&scope->observers_lock);
}

void
sentry__scope_flush(sentry_scope_t *scope)
{
    sentry__mutex_lock(&scope->observers_lock);
    scope->pending_flush = true;
    sentry__mutex_unlock(&scope->observers_lock);
}

sentry_scope_observer_t *
sentry__scope_observer_new(void)
{
    return SENTRY_MAKE(sentry_scope_observer_t);
}

bool
sentry__scope_add_observer(
    sentry_scope_t *scope, sentry_scope_observer_t *observer)
{
    return sentry__scope_add_observer_with_init(scope, observer, NULL);
}

bool
sentry__scope_add_observer_with_init(sentry_scope_t *scope,
    sentry_scope_observer_t *observer,
    bool (*init)(void *data, const sentry_scope_t *scope))
{
    if (!observer) {
        return false;
    }

    sentry__mutex_lock(&scope->observers_lock);
    size_t new_count = scope->num_observers + 1;
    sentry_scope_observer_t **new_array
        = sentry__calloc(new_count, sizeof(sentry_scope_observer_t *));
    if (!new_array) {
        sentry__mutex_unlock(&scope->observers_lock);
        sentry_free(observer);
        return false;
    }
    if (scope->observers) {
        memcpy(new_array, scope->observers,
            scope->num_observers * sizeof(sentry_scope_observer_t *));
        sentry_free(scope->observers);
    }
    new_array[scope->num_observers] = observer;
    scope->observers = new_array;
    scope->num_observers = new_count;
    if (init && !init(observer->data, scope)) {
        sentry__scope_remove_observer(scope, observer);
        sentry__mutex_unlock(&scope->observers_lock);
        return false;
    }
    sentry__mutex_unlock(&scope->observers_lock);
    return true;
}

void
sentry__scope_remove_observer(
    sentry_scope_t *scope, sentry_scope_observer_t *observer)
{
    if (!observer) {
        return;
    }

    sentry__mutex_lock(&scope->observers_lock);
    if (!scope->observers) {
        sentry__mutex_unlock(&scope->observers_lock);
        return;
    }

    for (size_t i = 0; i < scope->num_observers; i++) {
        if (scope->observers[i] != observer) {
            continue;
        }

        sentry_free(observer);
        if (scope->is_notifying) {
            // avoid shifting the array while SENTRY_SCOPE_NOTIFY is iterating
            scope->observers[i] = NULL;
            sentry__mutex_unlock(&scope->observers_lock);
            return;
        }
        for (size_t j = i + 1; j < scope->num_observers; j++) {
            scope->observers[j - 1] = scope->observers[j];
        }
        scope->num_observers--;
        if (scope->num_observers == 0) {
            sentry_free(scope->observers);
            scope->observers = NULL;
        }
        sentry__mutex_unlock(&scope->observers_lock);
        return;
    }
    sentry__mutex_unlock(&scope->observers_lock);
}

static void
lock_scope_notify(sentry_scope_t *scope)
{
    sentry__mutex_lock(&scope->observers_lock);
}

static void
unlock_scope_notify(sentry_scope_t *scope)
{
    sentry__mutex_unlock(&scope->observers_lock);
}

static size_t
begin_scope_notify(sentry_scope_t *scope)
{
    scope->is_notifying++;
    return scope->num_observers;
}

static void
end_scope_notify(sentry_scope_t *scope)
{
    if (--scope->is_notifying > 0 || !scope->observers) {
        return;
    }

    // removals during notification leave tombstones to avoid shifting the array
    // while it is being iterated
    size_t j = 0;
    for (size_t i = 0; i < scope->num_observers; i++) {
        if (scope->observers[i]) {
            scope->observers[j++] = scope->observers[i];
        }
    }
    scope->num_observers = j;
    if (scope->num_observers == 0) {
        sentry_free(scope->observers);
        scope->observers = NULL;
    }
}

sentry_scope_t *
sentry_scope_new(void)
{
    sentry_scope_t *scope = alloc_scope();
    if (!scope) {
        return NULL;
    }
    scope->parent = sentry_scope_acquire();
    if (!scope->parent) {
        sentry_scope_free(scope);
        return NULL;
    }
    return scope;
}

static int
scope_begin(const sentry_scope_t *scope, bool write)
{
    if (!scope) {
        return 1;
    }
#ifndef SENTRY_PLATFORM_WINDOWS
    if (!sentry__block_for_signal_handler()) {
        return 0;
    }
#endif

    sentry_scope_data_t *data = scope->data;
    scope_access_t *access = scope_data_get_access(data);
    if (access) {
        if (write && !access->write) {
            return 1;
        }
        access->depth++;
        return 0;
    }

    // depth == 0 marks a free slot
    scope_access_t *pool = scope_access_pool();
    for (size_t i = 0; i < SCOPE_ACCESS_POOL_SIZE; i++) {
        if (pool[i].depth == 0) {
            access = &pool[i];
            access->pooled = true;
            break;
        }
    }
    if (!access) {
        access = SENTRY_MAKE(scope_access_t);
    }
    if (!access) {
        return 1;
    }

    if (write) {
        lock_scope_notify((sentry_scope_t *)scope);
        sentry__rwlock_write_lock(&data->rwlock);
    } else {
        sentry__rwlock_read_lock(&data->rwlock);
    }
    access->data = data;
    access->depth = 1;
    access->write = write;
    scope_access_t **list = scope_access_list();
    access->next = *list;
    *list = access;
    return 0;
}

int
sentry_scope_begin_read(const sentry_scope_t *scope)
{
    if (!scope) {
        return 1;
    }
    if (scope->parent && sentry_scope_begin_read(scope->parent)) {
        return 1;
    }
    if (!scope_begin(scope, false)) {
        return 0;
    }
    if (scope->parent) {
        sentry_scope_end_read(scope->parent);
    }
    return 1;
}

int
sentry_scope_begin_write(sentry_scope_t *scope)
{
    if (!scope) {
        return 1;
    }
    if (scope->parent && sentry_scope_begin_read(scope->parent)) {
        return 1;
    }
    if (!scope_begin(scope, true)) {
        return 0;
    }
    if (scope->parent) {
        sentry_scope_end_read(scope->parent);
    }
    return 1;
}

static void
scope_end(const sentry_scope_t *scope)
{
    if (!scope) {
        return;
    }
#ifndef SENTRY_PLATFORM_WINDOWS
    if (!sentry__block_for_signal_handler()) {
        return;
    }
#endif

    scope_access_t **link = scope_access_list();
    while (*link && (*link)->data != scope->data) {
        link = &(*link)->next;
    }
    scope_access_t *access = *link;
    if (!access) {
        assert(false);
        return;
    }
    if (--access->depth > 0) {
        return;
    }

    *link = access->next;
    bool write = access->write;
    if (!access->pooled) {
        sentry_free(access);
    }
    if (!write) {
        sentry__rwlock_read_unlock(&scope->data->rwlock);
        return;
    }
    sentry__rwlock_write_unlock(&scope->data->rwlock);

    flush_scope((sentry_scope_t *)scope);
    unlock_scope_notify((sentry_scope_t *)scope);
}

void
sentry_scope_end_read(const sentry_scope_t *scope)
{
    if (!scope) {
        return;
    }
    scope_end(scope);
    if (scope->parent) {
        sentry_scope_end_read(scope->parent);
    }
}

void
sentry_scope_end_write(sentry_scope_t *scope)
{
    sentry_scope_end_read(scope);
}

void
sentry_scope_free(sentry_scope_t *scope)
{
    flush_scope(scope);
    sentry__scope_decref(scope);
}

void
sentry_scope_release(sentry_scope_t *scope)
{
    sentry_scope_free(scope);
}

bool
sentry__scope_is_one_shot(const sentry_scope_t *scope)
{
    return scope && scope->one_shot;
}

void
sentry__scope_set_one_shot(sentry_scope_t *scope, bool one_shot)
{
    if (!scope) {
        return;
    }
    scope->one_shot = one_shot;
}

void
sentry__scope_free_one_shot(sentry_scope_t *scope)
{
    if (sentry__scope_is_one_shot(scope)) {
        sentry_scope_free(scope);
    }
}

sentry_scope_t *
sentry_local_scope_new(void)
{
    sentry_scope_t *scope = sentry_scope_new();
    if (scope) {
        sentry__scope_set_one_shot(scope, true);
    }
    return scope;
}

void
sentry__scope_apply_options(sentry_scope_t *scope, sentry_options_t *options)
{
    sentry_scope_data_t *data = scope->data;
    SENTRY_SCOPE_WRITE_LOCK (data) {
        generate_propagation_context(data->propagation_context);
        sentry__ringbuffer_set_max_size(
            data->breadcrumbs, options->max_breadcrumbs);
    }
    sentry__scope_update_dsc(scope, options);

    if (options->enable_cuda_tags) {
        // read without the scope lock, because the driver may be slow
        sentry_value_t tags = sentry_value_new_object();
        sentry_value_t contexts = sentry_value_new_object();
        sentry__cuda_add_tags(tags, contexts);
        SENTRY_SCOPE_WRITE_LOCK (data) {
            sentry__value_merge_objects(data->tags, tags);
            sentry__value_merge_objects(data->contexts, contexts);
        }
        sentry_value_decref(tags);
        sentry_value_decref(contexts);
    }

    if (options->initial_scope_func) {
        options->initial_scope_func(scope, options->initial_scope_data);
    }
}

void
sentry_scope_clear(sentry_scope_t *scope)
{
    if (!scope) {
        return;
    }

    lock_scope_notify(scope);
    size_t end = begin_scope_notify(scope);
    for (size_t i = 0; i < end && i < scope->num_observers; i++) {
        sentry_scope_observer_t *observer = scope->observers[i];
        if (observer && observer->clear) {
            observer->clear(observer->data);
        }
    }

    sentry__scope_clear_attachments(scope);
    clear_scope_data(scope->data);
    end_scope_notify(scope);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

sentry_scope_t *
sentry_scope_clone(const sentry_scope_t *scope)
{
    if (!scope) {
        return NULL;
    }

    sentry_scope_t *clone = SENTRY_MAKE(sentry_scope_t);
    if (!clone) {
        return NULL;
    }

    sentry_scope_data_t *data = clone_scope_data(scope->data);
    if (!data) {
        sentry_free(clone);
        return NULL;
    }
    if (!init_scope(clone, data)) {
        free_scope_data(data);
        sentry_free(clone);
        return NULL;
    }
    clone->parent = sentry__scope_incref(scope->parent);
    return clone;
}

sentry_value_t
sentry__scope_load_propagation_context(const sentry_scope_t *scope)
{
    sentry_value_t propagation_context = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        if (!scope->parent
            || sentry_value_get_length(scope->data->propagation_context)) {
            propagation_context
                = sentry__value_clone(scope->data->propagation_context);
        }
    }
    if (scope->parent) {
        sentry_value_t parent
            = sentry__scope_load_propagation_context(scope->parent);
        if (sentry_value_is_null(propagation_context)) {
            return parent;
        }
        sentry__value_merge_objects_shallow(propagation_context, parent);
        sentry_value_decref(parent);
    }
    return propagation_context;
}

static void
notify_trace(sentry_scope_t *scope)
{
    lock_scope_notify(scope);
    bool observed = false;
    for (size_t i = 0; i < scope->num_observers; i++) {
        if (scope->observers[i] && scope->observers[i]->set_trace) {
            observed = true;
            break;
        }
    }
    if (!observed) {
        unlock_scope_notify(scope);
        return;
    }
    sentry_value_t span = sentry__scope_load_span_or_transaction(scope);
    sentry_value_t trace = sentry__value_get_trace_context(span);
    if (!sentry_value_is_null(trace)) {
        sentry_value_t data = sentry_value_get_by_key(span, "data");
        if (!sentry_value_is_null(data)) {
            sentry_value_set_by_key(trace, "data", sentry_value_incref(data));
        }
    } else {
        sentry_value_t contexts = sentry__scope_load_contexts(scope);
        trace = sentry__value_clone(sentry_value_get_by_key(contexts, "trace"));
        sentry_value_decref(contexts);
        sentry_value_t propagation = sentry__scope_load_trace_context(scope);
        if (sentry_value_is_null(trace)) {
            trace = propagation;
        } else {
            sentry__value_merge_objects(trace, propagation);
            sentry_value_decref(propagation);
        }
    }
    SENTRY_SCOPE_NOTIFY(scope, set_trace, trace);
    sentry_value_decref(trace);
    sentry_value_decref(span);
    unlock_scope_notify(scope);
}

void
sentry__scope_set_propagation_context(
    sentry_scope_t *scope, const char *key, sentry_value_t value)
{
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry_value_set_by_key(scope->data->propagation_context, key, value);
    }
    notify_trace(scope);
    sentry__scope_flush(scope);
}

void
sentry__scope_regenerate_propagation_context(sentry_scope_t *scope)
{
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        generate_propagation_context(scope->data->propagation_context);
    }
    notify_trace(scope);
}

sentry_value_t
sentry__scope_load_trace_context(const sentry_scope_t *scope)
{
    sentry_value_t trace_context = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        trace_context = sentry__value_clone(
            sentry_value_get_by_key(scope->data->propagation_context, "trace"));
    }
    if (sentry_value_is_null(trace_context) && scope->parent) {
        return sentry__scope_load_trace_context(scope->parent);
    }
    return trace_context;
}

void
sentry__scope_set_trace_context(
    sentry_scope_t *scope, const char *key, sentry_value_t value)
{
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry_value_set_by_key(
            sentry_value_get_by_key(scope->data->propagation_context, "trace"),
            key, value);
    }
    notify_trace(scope);
}

bool
sentry__scope_is_trace_managed(const sentry_scope_t *scope)
{
    bool managed = false;
    bool has_trace = false;
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        managed = scope->data->trace_managed;
        has_trace = !sentry_value_is_null(
            sentry_value_get_by_key(scope->data->propagation_context, "trace"));
    }
    if (!has_trace && scope->parent) {
        return sentry__scope_is_trace_managed(scope->parent);
    }
    return managed;
}

void
sentry__scope_set_trace_managed(sentry_scope_t *scope, bool managed)
{
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        scope->data->trace_managed = managed;
    }
}

sentry_value_t
sentry__scope_load_dsc(const sentry_scope_t *scope)
{
    sentry_value_t dsc = sentry_value_new_null();
    bool frozen = false;
    for (const sentry_scope_t *cur = scope; cur; cur = cur->parent) {
        bool inherit = false;
        SENTRY_SCOPE_READ_LOCK (cur->data) {
            frozen
                = sentry_value_is_frozen(cur->data->dynamic_sampling_context);
            inherit = !frozen && cur->parent
                && !sentry_value_get_length(
                    cur->data->dynamic_sampling_context);
            if (!inherit) {
                dsc = sentry__value_clone(cur->data->dynamic_sampling_context);
            }
        }
        if (!inherit) {
            break;
        }
    }
    if (!frozen && sentry_value_get_type(dsc) == SENTRY_VALUE_TYPE_OBJECT) {
        sentry_value_t release = sentry__scope_ref_release(scope);
        if (sentry_value_is_null(release)) {
            sentry_value_remove_by_key(dsc, "release");
        } else {
            sentry_value_set_by_key(dsc, "release", release);
        }
        sentry_value_t environment = sentry__scope_ref_environment(scope);
        if (sentry_value_is_null(environment)) {
            sentry_value_remove_by_key(dsc, "environment");
        } else {
            sentry_value_set_by_key(dsc, "environment", environment);
        }
    }
    return dsc;
}

static sentry_value_t
make_dsc(const sentry_scope_t *scope, const sentry_options_t *options)
{
    sentry_value_t dsc = sentry__scope_load_dsc(scope);
    sentry_value_t trace_context = sentry__scope_load_trace_context(scope);
    double sample_rand = sentry_value_as_double(
        sentry_value_get_by_key(trace_context, "sample_rand"));
    sentry_value_t sampled
        = sentry_value_get_by_key_owned(trace_context, "sampled");
    sentry_value_decref(trace_context);
    if (!sentry_value_is_null(dsc)) {
        if (!sentry_value_is_null(sampled)) {
            // inherit the incoming sampling decision
            sentry_value_set_by_key(dsc, "sampled",
                sentry_value_new_string(
                    sentry_value_is_true(sampled) ? "true" : "false"));
        } else if (!isnan(sample_rand)) {
            if (sample_rand >= options->traces_sample_rate) {
                sentry_value_set_by_key(
                    dsc, "sampled", sentry_value_new_string("false"));
            } else {
                sentry_value_set_by_key(
                    dsc, "sampled", sentry_value_new_string("true"));
            }
        } else {
            // only for testing; in production, the SDK should always have a
            // non-null sample_rand. We don't set "sampled" to keep dsc empty
            SENTRY_WARN("couldn't retrieve sample_rand from scope to apply to "
                        "the dynamic sampling context");
        }
    }
    sentry_value_decref(sampled);
    return dsc;
}

void
sentry__scope_foreach_dsc(const sentry_scope_t *scope,
    sentry_value_foreach_key_value_function_t callback, void *userdata)
{
    if (sentry_scope_begin_read(scope)) {
        return;
    }
    sentry_value_t dsc = sentry__scope_load_dsc(scope);
    sentry_value_foreach_key_value(dsc, callback, userdata);
    sentry_value_decref(dsc);
    sentry_scope_end_read(scope);
}

void
sentry__scope_freeze_dsc(sentry_scope_t *scope, sentry_value_t incoming)
{
    sentry_value_t dsc = sentry_value_new_object();
    sentry__value_merge_objects(dsc, incoming);
    sentry_value_freeze(dsc);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(&scope->data->dynamic_sampling_context, dsc);
    }
}

#if !defined(SENTRY_PLATFORM_NX)
static void
sentry__foreach_stacktrace(
    sentry_value_t event, void (*func)(sentry_value_t stacktrace))
{
    // We have stacktraces at the following locations:
    // * `exception[.values].X.stacktrace`:
    //   https://develop.sentry.dev/sdk/event-payloads/exception/
    // * `threads[.values].X.stacktrace`:
    //   https://develop.sentry.dev/sdk/event-payloads/threads/

    sentry_value_t exception = sentry_value_get_by_key(event, "exception");
    if (sentry_value_get_type(exception) == SENTRY_VALUE_TYPE_OBJECT) {
        exception = sentry_value_get_by_key(exception, "values");
    }
    if (sentry_value_get_type(exception) == SENTRY_VALUE_TYPE_LIST) {
        size_t len = sentry_value_get_length(exception);
        for (size_t i = 0; i < len; i++) {
            sentry_value_t stacktrace = sentry_value_get_by_key(
                sentry_value_get_by_index(exception, i), "stacktrace");
            if (!sentry_value_is_null(stacktrace)) {
                func(stacktrace);
            }
        }
    }

    sentry_value_t threads = sentry_value_get_by_key(event, "threads");
    if (sentry_value_get_type(threads) == SENTRY_VALUE_TYPE_OBJECT) {
        threads = sentry_value_get_by_key(threads, "values");
    }
    if (sentry_value_get_type(threads) == SENTRY_VALUE_TYPE_LIST) {
        size_t len = sentry_value_get_length(threads);
        for (size_t i = 0; i < len; i++) {
            sentry_value_t stacktrace = sentry_value_get_by_key(
                sentry_value_get_by_index(threads, i), "stacktrace");
            if (!sentry_value_is_null(stacktrace)) {
                func(stacktrace);
            }
        }
    }
}

static void
sentry__symbolize_frame(const sentry_frame_info_t *info, void *data)
{
    // See https://develop.sentry.dev/sdk/event-payloads/stacktrace/
    sentry_value_t frame = *(sentry_value_t *)data;

    if (info->symbol
        && sentry_value_is_null(sentry_value_get_by_key(frame, "function"))) {
        sentry_value_set_by_key(
            frame, "function", sentry_value_new_string(info->symbol));
    }

    if (info->object_name
        && sentry_value_is_null(sentry_value_get_by_key(frame, "package"))) {
        sentry_value_set_by_key(
            frame, "package", sentry_value_new_string(info->object_name));
    }

    if (info->symbol_addr
        && sentry_value_is_null(
            sentry_value_get_by_key(frame, "symbol_addr"))) {
        sentry_value_set_by_key(frame, "symbol_addr",
            sentry__value_new_addr((uint64_t)(size_t)info->symbol_addr));
    }

    if (info->load_addr
        && sentry_value_is_null(sentry_value_get_by_key(frame, "image_addr"))) {
        sentry_value_set_by_key(frame, "image_addr",
            sentry__value_new_addr((uint64_t)(size_t)info->load_addr));
    }
}

static void
sentry__symbolize_stacktrace(sentry_value_t stacktrace)
{
    sentry_value_t frames = sentry_value_get_by_key(stacktrace, "frames");
    if (sentry_value_get_type(frames) != SENTRY_VALUE_TYPE_LIST) {
        return;
    }

    size_t len = sentry_value_get_length(frames);
    for (size_t i = 0; i < len; i++) {
        sentry_value_t frame = sentry_value_get_by_index(frames, i);

        sentry_value_t addr_value
            = sentry_value_get_by_key(frame, "instruction_addr");
        if (sentry_value_is_null(addr_value)) {
            continue;
        }

        // The addr is saved as a hex-number inside the value.
        size_t addr
            = (size_t)strtoll(sentry_value_as_string(addr_value), NULL, 0);
        if (!addr) {
            continue;
        }
        sentry__symbolize((void *)addr, sentry__symbolize_frame, &frame);
    }
}
#endif

static sentry_value_t
load_span_or_transaction_trace_context(const sentry_scope_t *scope)
{
    // prep contexts sourced from scope; data about transaction on scope needs
    // to be extracted and inserted
    sentry_value_t value = sentry_value_new_null();
    sentry_span_t *span = sentry__scope_ref_span(scope);
    sentry_transaction_t *transaction = NULL;
    if (span) {
        value = span->inner;
    } else {
        transaction = sentry__scope_ref_transaction_object(scope);
        if (transaction) {
            value = transaction->inner;
        }
    }

    sentry_value_t trace = sentry__value_get_trace_context(value);
    if (!sentry_value_is_null(trace)) {
        sentry_value_t data = sentry_value_get_by_key(value, "data");
        if (!sentry_value_is_null(data)) {
            sentry_value_set_by_key(trace, "data", sentry__value_clone(data));
        }
    }
    sentry__span_decref(span);
    sentry__transaction_decref(transaction);
    return trace;
}

#ifdef SENTRY_UNITTEST
bool
sentry__scope_has_observers(const sentry_scope_t *scope)
{
    sentry__mutex_lock((sentry_mutex_t *)&scope->observers_lock);
    bool has_observers = scope->num_observers > 0;
    sentry__mutex_unlock((sentry_mutex_t *)&scope->observers_lock);
    return has_observers;
}
#endif

void
sentry__scope_apply_to_event(const sentry_scope_t *scope,
    const sentry_options_t *options, sentry_value_t event,
    sentry_scope_mode_t mode)
{
    if (sentry_scope_begin_read(scope)) {
        return;
    }

#define IS_NULL(Key) sentry_value_is_null(sentry_value_get_by_key(event, Key))
#define SET(Key, Value) sentry_value_set_by_key(event, Key, Value)
#define PLACE_STRING(Key, Source)                                              \
    do {                                                                       \
        if (IS_NULL(Key) && !sentry__string_empty(Source)) {                   \
            SET(Key, sentry_value_new_string(Source));                         \
        }                                                                      \
    } while (0)
#define PLACE_STRING_VALUE(Key, Source)                                        \
    do {                                                                       \
        if (IS_NULL(Key) && sentry_value_get_length(Source) > 0) {             \
            SET(Key, sentry_value_incref(Source));                             \
        }                                                                      \
    } while (0)
#define PLACE_VALUE(Key, Source)                                               \
    do {                                                                       \
        if (IS_NULL(Key) && !sentry_value_is_null(Source)) {                   \
            sentry_value_incref(Source);                                       \
            SET(Key, Source);                                                  \
        }                                                                      \
    } while (0)
#define PLACE_CLONED_VALUE(Key, Source)                                        \
    do {                                                                       \
        if (IS_NULL(Key) && !sentry_value_is_null(Source)) {                   \
            SET(Key, sentry__value_clone(Source));                             \
        }                                                                      \
    } while (0)

    bool is_transaction = sentry__event_is_transaction(event);
    sentry_value_t event_contexts = sentry_value_get_by_key(event, "contexts");
    sentry_value_t release = sentry__scope_ref_release(scope);
    sentry_value_t environment = sentry__scope_ref_environment(scope);
    sentry_level_t level = sentry__scope_get_level(scope);
    sentry_value_t user = sentry__scope_ref_user(scope);
    sentry_value_t fingerprint = sentry__scope_ref_fingerprint(scope);
    sentry_value_t transaction = sentry__scope_ref_transaction(scope);
    sentry_value_t client_sdk = sentry__scope_ref_client_sdk(scope);
    sentry_value_t tags = sentry__scope_load_tags(scope);
    sentry_value_t extra = sentry__scope_load_extra(scope);
    sentry_value_t contexts = sentry__scope_load_contexts(scope);
    sentry_value_t scope_trace = sentry_value_new_null();
    sentry_value_t propagation_context = sentry_value_new_null();
    sentry_value_t scope_breadcrumbs = sentry_value_new_null();
    sentry_value_t dsc = sentry_value_new_null();

    if (!is_transaction) {
        scope_trace = load_span_or_transaction_trace_context(scope);
        if (sentry_value_is_null(scope_trace)
            && sentry_value_is_null(
                sentry_value_get_by_key(event_contexts, "trace"))) {
            propagation_context = sentry__scope_load_propagation_context(scope);
        }
        if (mode & SENTRY_SCOPE_DSC) {
            dsc = make_dsc(scope, options);
        }
    }
    if (mode & SENTRY_SCOPE_BREADCRUMBS) {
        scope_breadcrumbs = sentry__scope_breadcrumbs_to_list(scope);
    }
    sentry_scope_end_read(scope);

    sentry_value_t event_tags = sentry_value_get_by_key(event, "tags");
    if (sentry_value_is_null(event_tags)) {
        sentry_value_set_by_key(event, "tags", tags);
    } else {
        sentry__value_merge_objects(event_tags, tags);
        sentry_value_decref(tags);
    }

    sentry_value_t event_extra = sentry_value_get_by_key(event, "extra");
    if (sentry_value_is_null(event_extra)) {
        sentry_value_set_by_key(event, "extra", extra);
    } else {
        sentry__value_merge_objects(event_extra, extra);
        sentry_value_decref(extra);
    }

    PLACE_STRING("platform", "native");

    PLACE_STRING_VALUE("release", release);
    sentry_value_decref(release);

    PLACE_STRING("dist", options->dist);

    PLACE_STRING_VALUE("environment", environment);
    sentry_value_decref(environment);

    // is not transaction and has no level
    if (IS_NULL("type") && IS_NULL("level")) {
        SET("level", sentry__value_new_level(level));
    }

    if (sentry_value_get_type(user) == SENTRY_VALUE_TYPE_OBJECT) {
        if (options->run && options->run->installation_id) {
            // ensure event has a user object
            if (IS_NULL("user")) {
                SET("user", sentry__value_clone(user));
            }
            // patch missing user ID with installation ID
            sentry_value_t event_user = sentry_value_get_by_key(event, "user");
            if (sentry_value_get_type(event_user) == SENTRY_VALUE_TYPE_OBJECT
                && sentry_value_is_null(
                    sentry_value_get_by_key(event_user, "id"))) {
                sentry_value_set_by_key(event_user, "id",
                    sentry_value_new_string(options->run->installation_id));
            }
        } else if (sentry_value_get_length(user) > 0) {
            PLACE_CLONED_VALUE("user", user);
        }
    }
    sentry_value_decref(user);

    PLACE_CLONED_VALUE("fingerprint", fingerprint);
    sentry_value_decref(fingerprint);

    PLACE_STRING_VALUE("transaction", transaction);
    sentry_value_decref(transaction);

    PLACE_VALUE("sdk", client_sdk);
    sentry_value_decref(client_sdk);

    PLACE_VALUE("dsc", dsc);
    sentry_value_decref(dsc);

    if (is_transaction && !sentry_value_is_null(contexts)) {
        sentry_value_remove_by_key(contexts, "trace");
    }

    if (!sentry_value_is_null(scope_trace)) {
        if (sentry_value_is_null(contexts)) {
            contexts = sentry_value_new_object();
        }
        sentry_value_set_by_key(contexts, "trace", scope_trace);
    }

    // merge contexts sourced from scope into the event
    // merge propagation context only when no scoped span or event trace exists
    if (!is_transaction && sentry_value_is_null(scope_trace)
        && sentry_value_is_null(
            sentry_value_get_by_key(event_contexts, "trace"))) {
        sentry__value_merge_objects(contexts, propagation_context);
    }
    sentry_value_decref(propagation_context);
    if (sentry_value_is_null(event_contexts)) {
        PLACE_VALUE("contexts", contexts);
    } else {
        sentry__value_merge_objects(event_contexts, contexts);
    }
    sentry_value_decref(contexts);

    if (mode & SENTRY_SCOPE_BREADCRUMBS) {
        sentry_value_t event_breadcrumbs
            = sentry_value_get_by_key(event, "breadcrumbs");
        sentry_value_set_by_key(event, "breadcrumbs",
            sentry__value_merge_breadcrumbs(event_breadcrumbs,
                scope_breadcrumbs, options->max_breadcrumbs));
        sentry_value_decref(scope_breadcrumbs);
    }

#if !defined(SENTRY_PLATFORM_NX)
    if (mode & SENTRY_SCOPE_STACKTRACES) {
        sentry__foreach_stacktrace(event, sentry__symbolize_stacktrace);
    }
#endif

#undef PLACE_CLONED_VALUE
#undef PLACE_VALUE
#undef PLACE_STRING_VALUE
#undef PLACE_STRING
#undef SET
#undef IS_NULL

    if (options->run && options->run->installation_id) {
        sentry_value_t usr = sentry_value_get_by_key(event, "user");
        if (sentry_value_is_null(usr)) {
            sentry_value_set_by_key(event, "user", sentry_value_new_object());
            usr = sentry_value_get_by_key(event, "user");
        }
        if (sentry_value_get_type(usr) == SENTRY_VALUE_TYPE_OBJECT
            && sentry_value_is_null(sentry_value_get_by_key(usr, "id"))) {
            sentry_value_set_by_key(usr, "id",
                sentry_value_new_string(options->run->installation_id));
        }
    }
}

void
sentry_scope_add_breadcrumb(sentry_scope_t *scope, sentry_value_t breadcrumb)
{
    sentry_options_t *options = ref_options(scope);
    breadcrumb = sentry__invoke_before_breadcrumb(options, breadcrumb);
    sentry_options_free(options);
    if (sentry_value_is_null(breadcrumb)) {
        return;
    }

    bool added = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        added = sentry__ringbuffer_append(scope->data->breadcrumbs, breadcrumb)
            == 0;
        if (added) {
            sentry_value_incref(breadcrumb);
        }
    }
    if (added) {
        SENTRY_SCOPE_NOTIFY_OWNED(scope, add_breadcrumb, breadcrumb);
    }
    unlock_scope_notify(scope);
}

sentry_value_t
sentry__scope_breadcrumbs_to_list(const sentry_scope_t *scope)
{
    sentry_value_t breadcrumbs = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        breadcrumbs = sentry__ringbuffer_to_list(scope->data->breadcrumbs);
    }
    if (scope->parent) {
        sentry_value_t parent
            = sentry__scope_breadcrumbs_to_list(scope->parent);
        if (sentry_value_get_length(parent)) {
            sentry__value_replace(&breadcrumbs,
                sentry__value_merge_breadcrumbs(breadcrumbs, parent, SIZE_MAX));
        }
        sentry_value_decref(parent);
    }
    return breadcrumbs;
}

sentry_value_t
sentry__scope_ref_user(const sentry_scope_t *scope)
{
    sentry_value_t user = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        user = sentry_value_incref(scope->data->user);
    }
    if (sentry_value_is_null(user) && scope->parent) {
        return sentry__scope_ref_user(scope->parent);
    }
    return user;
}

void
sentry_scope_set_user(sentry_scope_t *scope, sentry_value_t user)
{
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(&scope->data->user, sentry_value_incref(user));
    }
    SENTRY_SCOPE_NOTIFY_OWNED(scope, set_user, user);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

sentry_value_t
sentry__scope_load_tags(const sentry_scope_t *scope)
{
    sentry_value_t tags = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        if (!scope->parent || sentry_value_get_length(scope->data->tags)) {
            tags = sentry__value_clone(scope->data->tags);
        }
    }
    if (scope->parent) {
        sentry_value_t parent = sentry__scope_load_tags(scope->parent);
        if (sentry_value_is_null(tags)) {
            return parent;
        }
        sentry__value_merge_objects(tags, parent);
        sentry_value_decref(parent);
    }
    return tags;
}

void
sentry_scope_set_tag(sentry_scope_t *scope, const char *key, const char *value)
{
    sentry_value_t tag_value = sentry_value_new_string(value);
    sentry_value_t stored_value = sentry_value_incref(tag_value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        did_set = sentry_value_set_by_key(scope->data->tags, key, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_tag, key, tag_value);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_value_decref(tag_value);
}

void
sentry_scope_set_tag_n(sentry_scope_t *scope, const char *key, size_t key_len,
    const char *value, size_t value_len)
{
    sentry_value_t tag_value = sentry_value_new_string_n(value, value_len);
    char *notify_key = sentry__string_clone_n(key, key_len);
    if (!notify_key) {
        sentry_value_decref(tag_value);
        return;
    }

    sentry_value_t stored_value = sentry_value_incref(tag_value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        did_set = sentry_value_set_by_key_n(
                      scope->data->tags, key, key_len, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_tag, notify_key, tag_value);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(notify_key);
    sentry_value_decref(tag_value);
}

static int
set_tag_value(const char *key, sentry_value_t value, void *userdata)
{
    if (sentry_value_get_type(value) != SENTRY_VALUE_TYPE_STRING) {
        SENTRY_WARNF("set_tags: ignoring non-string value for tag `%s`", key);
        return 0;
    }
    sentry_scope_set_tag_n((sentry_scope_t *)userdata, key,
        sentry__guarded_strlen(key), sentry_value_as_string(value),
        sentry_value_get_length(value));
    return 0;
}

void
sentry_scope_set_tags(sentry_scope_t *scope, sentry_value_t tags)
{
    if (sentry_value_get_type(tags) != SENTRY_VALUE_TYPE_OBJECT
        || sentry_value_get_length(tags) == 0) {
        sentry_value_decref(tags);
        return;
    }

    lock_scope_notify(scope);
    begin_scope_notify(scope);
    sentry_value_foreach_key_value(tags, set_tag_value, scope);
    sentry_value_decref(tags);
    end_scope_notify(scope);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_remove_tag(sentry_scope_t *scope, const char *key)
{
    bool removed = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed = sentry_value_remove_by_key(scope->data->tags, key) == 0;
    }
    if (removed) {
        SENTRY_SCOPE_NOTIFY(scope, remove_tag, key);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_remove_tag_n(
    sentry_scope_t *scope, const char *key, size_t key_len)
{
    char *removed_key = NULL;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed_key = sentry__value_remove_and_take_key_n(
            scope->data->tags, key, key_len);
    }
    if (removed_key) {
        SENTRY_SCOPE_NOTIFY(scope, remove_tag, removed_key);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(removed_key);
}

sentry_value_t
sentry__scope_load_extra(const sentry_scope_t *scope)
{
    sentry_value_t extra = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        if (!scope->parent || sentry_value_get_length(scope->data->extra)) {
            extra = sentry__value_clone(scope->data->extra);
        }
    }
    if (scope->parent) {
        sentry_value_t parent = sentry__scope_load_extra(scope->parent);
        if (sentry_value_is_null(extra)) {
            return parent;
        }
        sentry__value_merge_objects(extra, parent);
        sentry_value_decref(parent);
    }
    return extra;
}

void
sentry_scope_set_extra(
    sentry_scope_t *scope, const char *key, sentry_value_t value)
{
    sentry_value_t stored_value = sentry_value_incref(value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        did_set = sentry_value_set_by_key(scope->data->extra, key, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_extra, key, value);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_value_decref(value);
}

void
sentry_scope_set_extra_n(sentry_scope_t *scope, const char *key, size_t key_len,
    sentry_value_t value)
{
    char *notify_key = sentry__string_clone_n(key, key_len);
    if (!notify_key) {
        sentry_value_decref(value);
        return;
    }

    sentry_value_t stored_value = sentry_value_incref(value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        did_set = sentry_value_set_by_key_n(
                      scope->data->extra, key, key_len, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_extra, notify_key, value);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(notify_key);
    sentry_value_decref(value);
}

void
sentry_scope_remove_extra(sentry_scope_t *scope, const char *key)
{
    bool removed = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed = sentry_value_remove_by_key(scope->data->extra, key) == 0;
    }
    if (removed) {
        SENTRY_SCOPE_NOTIFY(scope, remove_extra, key);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_remove_extra_n(
    sentry_scope_t *scope, const char *key, size_t key_len)
{
    char *removed_key = NULL;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed_key = sentry__value_remove_and_take_key_n(
            scope->data->extra, key, key_len);
    }
    if (removed_key) {
        SENTRY_SCOPE_NOTIFY(scope, remove_extra, removed_key);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(removed_key);
}

void
sentry_scope_set_attribute(
    sentry_scope_t *scope, const char *key, sentry_value_t attribute)
{
    sentry_scope_set_attribute_n(
        scope, key, sentry__guarded_strlen(key), attribute);
}

void
sentry_scope_set_attribute_n(sentry_scope_t *scope, const char *key,
    size_t key_len, sentry_value_t attribute)
{
    if (sentry_value_is_null(sentry_value_get_by_key(attribute, "value"))
        || sentry_value_is_null(sentry_value_get_by_key(attribute, "type"))) {
        SENTRY_DEBUG("Cannot set attribute with missing 'value' or 'type'");
        sentry_value_decref(attribute);
        return;
    }
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry_value_set_by_key_n(
            scope->data->attributes, key, key_len, attribute);
    }
    sentry__scope_flush(scope);
}

sentry_value_t
sentry__scope_load_attributes(const sentry_scope_t *scope)
{
    sentry_value_t attributes = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        if (!scope->parent
            || sentry_value_get_length(scope->data->attributes)) {
            attributes = sentry__value_clone(scope->data->attributes);
        }
    }
    if (scope->parent) {
        sentry_value_t parent = sentry__scope_load_attributes(scope->parent);
        if (sentry_value_is_null(attributes)) {
            return parent;
        }
        sentry__value_merge_objects_shallow(attributes, parent);
        sentry_value_decref(parent);
    }
    return attributes;
}

void
sentry_scope_remove_attribute(sentry_scope_t *scope, const char *key)
{
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry_value_remove_by_key(scope->data->attributes, key);
    }
    sentry__scope_flush(scope);
}

void
sentry_scope_remove_attribute_n(
    sentry_scope_t *scope, const char *key, size_t key_len)
{
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry_value_remove_by_key_n(scope->data->attributes, key, key_len);
    }
    sentry__scope_flush(scope);
}

sentry_value_t
sentry__scope_load_contexts(const sentry_scope_t *scope)
{
    sentry_value_t contexts = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        if (!scope->parent || sentry_value_get_length(scope->data->contexts)) {
            contexts = sentry__value_clone(scope->data->contexts);
        }
    }
    if (scope->parent) {
        sentry_value_t parent = sentry__scope_load_contexts(scope->parent);
        if (sentry_value_is_null(contexts)) {
            return parent;
        }
        sentry__value_merge_objects(contexts, parent);
        sentry_value_decref(parent);
    }
    return contexts;
}

void
sentry_scope_set_context(
    sentry_scope_t *scope, const char *key, sentry_value_t value)
{
    sentry_value_t stored_value = sentry_value_incref(value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        did_set
            = sentry_value_set_by_key(scope->data->contexts, key, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_context, key, value);
        if (sentry__string_eq(key, "trace")) {
            notify_trace(scope);
        }
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_value_decref(value);
}

void
sentry_scope_set_context_n(sentry_scope_t *scope, const char *key,
    size_t key_len, sentry_value_t value)
{
    char *notify_key = sentry__string_clone_n(key, key_len);
    if (!notify_key) {
        sentry_value_decref(value);
        return;
    }

    sentry_value_t stored_value = sentry_value_incref(value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        did_set = sentry_value_set_by_key_n(
                      scope->data->contexts, key, key_len, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_context, notify_key, value);
        if (key_len == 5 && memcmp(key, "trace", 5) == 0) {
            notify_trace(scope);
        }
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(notify_key);
    sentry_value_decref(value);
}

void
sentry_scope_remove_context(sentry_scope_t *scope, const char *key)
{
    bool removed = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed = sentry_value_remove_by_key(scope->data->contexts, key) == 0;
    }
    if (removed) {
        SENTRY_SCOPE_NOTIFY(scope, remove_context, key);
        if (sentry__string_eq(key, "trace")) {
            notify_trace(scope);
        }
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_remove_context_n(
    sentry_scope_t *scope, const char *key, size_t key_len)
{
    char *removed_key = NULL;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed_key = sentry__value_remove_and_take_key_n(
            scope->data->contexts, key, key_len);
    }
    if (removed_key) {
        SENTRY_SCOPE_NOTIFY(scope, remove_context, removed_key);
        if (key_len == 5 && memcmp(removed_key, "trace", 5) == 0) {
            notify_trace(scope);
        }
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(removed_key);
}

void
sentry_scope_update_context(
    sentry_scope_t *scope, const char *key, sentry_value_t value)
{
    sentry_scope_update_context_n(
        scope, key, sentry__guarded_strlen(key), value);
}

void
sentry_scope_update_context_n(sentry_scope_t *scope, const char *key,
    size_t key_len, sentry_value_t value)
{
    char *notify_key = sentry__string_clone_n(key, key_len);
    if (!notify_key) {
        sentry_value_decref(value);
        return;
    }

    sentry_value_t stored_value = sentry_value_incref(value);
    bool did_set = false;
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry_value_t context
            = sentry_value_get_by_key_n(scope->data->contexts, key, key_len);
        if (!sentry_value_is_null(context)) {
            sentry__value_merge_objects(stored_value, context);
        }
        did_set = sentry_value_set_by_key_n(
                      scope->data->contexts, key, key_len, stored_value)
            == 0;
    }
    if (did_set) {
        SENTRY_SCOPE_NOTIFY(scope, set_context, notify_key, value);
        if (key_len == 5 && memcmp(key, "trace", 5) == 0) {
            notify_trace(scope);
        }
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_free(notify_key);
    sentry_value_decref(value);
}

void
sentry_scope_set_release_n(
    sentry_scope_t *scope, const char *release, size_t release_len)
{
    sentry_value_t value = sentry_value_new_string_n(release, release_len);
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(
            &scope->data->release, sentry_value_incref(value));
    }
    SENTRY_SCOPE_NOTIFY_OWNED(scope, set_release, value);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_set_release(sentry_scope_t *scope, const char *release)
{
    sentry_scope_set_release_n(scope, release, sentry__guarded_strlen(release));
}

void
sentry_scope_set_environment_n(
    sentry_scope_t *scope, const char *environment, size_t environment_len)
{
    sentry_value_t value
        = sentry_value_new_string_n(environment, environment_len);
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(
            &scope->data->environment, sentry_value_incref(value));
    }
    SENTRY_SCOPE_NOTIFY_OWNED(scope, set_environment, value);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_set_environment(sentry_scope_t *scope, const char *environment)
{
    sentry_scope_set_environment_n(
        scope, environment, sentry__guarded_strlen(environment));
}

void
sentry_scope_set_transaction_n(
    sentry_scope_t *scope, const char *transaction, size_t transaction_len)
{
    sentry_value_t value
        = sentry_value_new_string_n(transaction, transaction_len);
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(
            &scope->data->transaction, sentry_value_incref(value));
        if (scope->data->transaction_object) {
            sentry_transaction_set_name_n(
                scope->data->transaction_object, transaction, transaction_len);
        }
    }
    SENTRY_SCOPE_NOTIFY_OWNED(scope, set_transaction, value);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_set_transaction(sentry_scope_t *scope, const char *transaction)
{
    sentry_scope_set_transaction_n(
        scope, transaction, sentry__guarded_strlen(transaction));
}

sentry_value_t
sentry__scope_ref_fingerprint(const sentry_scope_t *scope)
{
    sentry_value_t fingerprint = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        fingerprint = sentry_value_incref(scope->data->fingerprint);
    }
    if (sentry_value_is_null(fingerprint) && scope->parent) {
        return sentry__scope_ref_fingerprint(scope->parent);
    }
    return fingerprint;
}

void
sentry__scope_set_fingerprint_va(
    sentry_scope_t *scope, const char *fingerprint, va_list va)
{
    sentry_value_t fingerprint_value = sentry_value_new_list();
    for (; fingerprint; fingerprint = va_arg(va, const char *)) {
        sentry_value_append(
            fingerprint_value, sentry_value_new_string(fingerprint));
    }

    sentry_scope_set_fingerprints(scope, fingerprint_value);
}

void
sentry__scope_set_fingerprint_nva(sentry_scope_t *scope,
    const char *fingerprint, size_t fingerprint_len, va_list va)
{
    sentry_value_t fingerprint_value = sentry_value_new_list();
    while (fingerprint) {
        sentry_value_append(fingerprint_value,
            sentry_value_new_string_n(fingerprint, fingerprint_len));
        fingerprint = va_arg(va, const char *);
        if (fingerprint) {
            fingerprint_len = va_arg(va, size_t);
        }
    }

    sentry_scope_set_fingerprints(scope, fingerprint_value);
}

void
sentry_scope_set_fingerprint(
    sentry_scope_t *scope, const char *fingerprint, ...)
{
    va_list va;
    va_start(va, fingerprint);

    sentry__scope_set_fingerprint_va(scope, fingerprint, va);

    va_end(va);
}

void
sentry_scope_set_fingerprint_n(
    sentry_scope_t *scope, const char *fingerprint, size_t fingerprint_len, ...)
{
    va_list va;
    va_start(va, fingerprint_len);

    sentry__scope_set_fingerprint_nva(scope, fingerprint, fingerprint_len, va);

    va_end(va);
}

void
sentry_scope_set_fingerprints(
    sentry_scope_t *scope, sentry_value_t fingerprints)
{
    if (sentry_value_get_type(fingerprints) != SENTRY_VALUE_TYPE_LIST) {
        SENTRY_WARN("invalid fingerprints type, expected list");
        return;
    }

    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(
            &scope->data->fingerprint, sentry_value_incref(fingerprints));
    }
    SENTRY_SCOPE_NOTIFY_OWNED(scope, set_fingerprint, fingerprints);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_remove_fingerprint(sentry_scope_t *scope)
{
    sentry_value_t fingerprint = sentry_value_new_null();
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__value_replace(
            &scope->data->fingerprint, sentry_value_incref(fingerprint));
    }
    SENTRY_SCOPE_NOTIFY_OWNED(scope, set_fingerprint, fingerprint);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

// the options attached to the isolation scope, available already while
// `sentry_init` applies the initial scope, or the global options
static sentry_options_t *
ref_options(const sentry_scope_t *scope)
{
    sentry_options_t *options = NULL;
    for (; scope && !options; scope = scope->parent) {
        sentry__mutex_lock((sentry_mutex_t *)&scope->observers_lock);
        options = sentry__options_incref(scope->state);
        sentry__mutex_unlock((sentry_mutex_t *)&scope->observers_lock);
    }
    return options ? options : (sentry_options_t *)sentry__options_getref();
}

void
sentry_scope_set_trace(
    sentry_scope_t *scope, const char *trace_id, const char *parent_span_id)
{
    sentry_scope_set_trace_n(scope, trace_id, sentry__guarded_strlen(trace_id),
        parent_span_id, sentry__guarded_strlen(parent_span_id));
}

void
sentry_scope_set_trace_n(sentry_scope_t *scope, const char *trace_id,
    size_t trace_id_len, const char *parent_span_id, size_t parent_span_id_len)
{
    sentry_value_t context = sentry_value_new_object();

    sentry_value_set_by_key(context, "type", sentry_value_new_string("trace"));

    sentry_value_set_by_key(
        context, "trace_id", sentry_value_new_string_n(trace_id, trace_id_len));
    if (parent_span_id && parent_span_id_len) {
        sentry_value_set_by_key(context, "parent_span_id",
            sentry_value_new_string_n(parent_span_id, parent_span_id_len));
    }

    sentry_uuid_t span_id = sentry_uuid_new_v4();
    sentry_value_set_by_key(
        context, "span_id", sentry__value_new_span_uuid(&span_id));
    sentry__scope_set_trace_managed(scope, false);

    sentry__generate_sample_rand(context);

    sentry__scope_set_propagation_context(scope, "trace", context);

    sentry_options_t *options = ref_options(scope);
    if (options) {
        sentry__scope_update_dsc(scope, options);
        sentry__scope_flush(scope);
    }
    sentry_options_free(options);
}

void
sentry_scope_continue_trace(
    sentry_scope_t *scope, const char *sentry_trace, const char *baggage)
{
    sentry_scope_continue_trace_n(scope, sentry_trace,
        sentry__guarded_strlen(sentry_trace), baggage,
        sentry__guarded_strlen(baggage));
}

void
sentry_scope_continue_trace_n(sentry_scope_t *scope, const char *sentry_trace,
    size_t sentry_trace_len, const char *baggage, size_t baggage_len)
{
    sentry_value_t context = sentry__parse_trace_headers(
        sentry_trace, sentry_trace_len, baggage, baggage_len);
    sentry_value_t dsc = sentry__value_take_by_key(context, "incoming_dsc");

    sentry_options_t *options = ref_options(scope);
    if (options) {
        if (!sentry_value_is_null(sentry_value_get_by_key(context, "trace_id"))
            && sentry__trace_can_continue(dsc, options)) {
            sentry_value_set_by_key(
                context, "type", sentry_value_new_string("trace"));
            sentry_uuid_t span_id = sentry_uuid_new_v4();
            sentry_value_set_by_key(
                context, "span_id", sentry__value_new_span_uuid(&span_id));
            sentry__scope_set_propagation_context(
                scope, "trace", sentry_value_incref(context));
            if (sentry_value_get_length(dsc) > 0) {
                sentry__scope_freeze_dsc(scope, dsc);
            } else {
                sentry__scope_update_dsc(scope, options);
            }
        } else {
            // start a new trace if the incoming one cannot be continued
            sentry__scope_regenerate_propagation_context(scope);
            sentry__scope_update_dsc(scope, options);
        }
        sentry__scope_set_trace_managed(scope, false);
        sentry__scope_flush(scope);
    }
    sentry_options_free(options);
    sentry_value_decref(dsc);
    sentry_value_decref(context);
}

void
sentry_scope_iter_trace_propagation_headers(const sentry_scope_t *scope,
    sentry_iter_headers_function_t callback, void *userdata)
{
    sentry_value_t span = sentry__scope_load_span_or_transaction(scope);
    if (sentry_value_is_null(span)) {
        span = sentry__scope_load_trace_context(scope);
    }
    sentry__span_iter_headers(scope, span, callback, userdata);
    sentry_value_decref(span);
}

sentry_level_t
sentry__scope_get_level(const sentry_scope_t *scope)
{
    sentry_level_t level = SENTRY_LEVEL_NONE;
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        level = scope->data->level;
    }
    if (level == SENTRY_LEVEL_NONE) {
        return scope->parent ? sentry__scope_get_level(scope->parent)
                             : SENTRY_LEVEL_ERROR;
    }
    return level;
}

sentry_value_t
sentry__scope_ref_client_sdk(const sentry_scope_t *scope)
{
    sentry_value_t client_sdk = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        client_sdk = sentry_value_incref(scope->data->client_sdk);
    }
    if (sentry_value_is_null(client_sdk) && scope->parent) {
        return sentry__scope_ref_client_sdk(scope->parent);
    }
    return client_sdk;
}

void
sentry_scope_set_level(sentry_scope_t *scope, sentry_level_t level)
{
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        scope->data->level = level;
    }
    SENTRY_SCOPE_NOTIFY(scope, set_level, level);
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
}

void
sentry_scope_set_transaction_object(
    sentry_scope_t *scope, sentry_transaction_t *tx)
{
    sentry__scope_set_transaction_object(scope, tx);
}

void
sentry_scope_set_span(sentry_scope_t *scope, sentry_span_t *span)
{
    sentry__scope_set_span(scope, span);
}

sentry_value_t
sentry__scope_load_attachments(const sentry_scope_t *scope)
{
    sentry_value_t attachments = sentry_value_new_null();
    if (!scope) {
        return attachments;
    }
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        attachments = sentry__attachments_clone(scope->data->attachments);
    }
    if (scope->parent) {
        sentry_value_t parent = sentry__scope_load_attachments(scope->parent);
        sentry__attachments_extend(&attachments, parent);
        sentry_value_decref(parent);
    }
    return attachments;
}

sentry_value_t
sentry__scope_add_attachment(sentry_scope_t *scope, sentry_value_t attachment)
{
    if (!sentry__attachment_validate(attachment)) {
        sentry_value_decref(attachment);
        return sentry_value_new_null();
    }
    bool did_add = false;
    lock_scope_notify(scope);
    sentry_value_t attachments = sentry__scope_load_attachments(scope);
    sentry_value_t added = sentry__attachments_find(attachments, attachment);
    sentry_value_decref(attachments);
    if (sentry_value_is_null(added)) {
        SENTRY_SCOPE_WRITE_LOCK (scope->data) {
            size_t len = sentry_value_get_length(scope->data->attachments);
            added = sentry__attachments_add(
                &scope->data->attachments, attachment);
            did_add = !sentry_value_is_null(added)
                && sentry_value_get_length(scope->data->attachments) > len;
        }
    } else {
        sentry_value_freeze(attachment);
        sentry_value_decref(attachment);
    }
    if (did_add) {
        SENTRY_SCOPE_NOTIFY(scope, add_attachment, added);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    return added;
}

void
sentry__scope_clear_attachments(sentry_scope_t *scope)
{
    sentry_value_t attachments = sentry_value_new_null();
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        attachments = scope->data->attachments;
        scope->data->attachments = sentry_value_new_list();
    }
    size_t len = sentry_value_get_length(attachments);
    for (size_t i = 0; i < len; i++) {
        sentry_value_t attachment = sentry_value_get_by_index(attachments, i);
        SENTRY_SCOPE_NOTIFY(scope, remove_attachment, attachment);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_value_decref(attachments);
}

void
sentry_scope_remove_attachment(
    sentry_scope_t *scope, sentry_uuid_t attachment_id)
{
    if (sentry_uuid_is_nil(&attachment_id)) {
        return;
    }

    sentry_value_t removed = sentry_value_new_null();
    lock_scope_notify(scope);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        removed = sentry__attachments_remove(
            scope->data->attachments, &attachment_id);
    }
    if (!sentry_value_is_null(removed)) {
        SENTRY_SCOPE_NOTIFY(scope, remove_attachment, removed);
    }
    unlock_scope_notify(scope);
    sentry__scope_flush(scope);
    sentry_value_decref(removed);
}

sentry_uuid_t
sentry_scope_add_attachment(sentry_scope_t *scope, sentry_value_t attachment)
{
    if (!scope) {
        sentry_value_decref(attachment);
        return sentry_uuid_nil();
    }

    sentry_value_t added = sentry__scope_add_attachment(scope, attachment);
    sentry_uuid_t attachment_id = sentry__attachment_get_id(added);
    sentry_value_decref(added);
    return attachment_id;
}

sentry_transaction_t *
sentry__scope_ref_transaction_object(const sentry_scope_t *scope)
{
    sentry_transaction_t *transaction = NULL;
    bool has_binding = false;
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        transaction = scope->data->transaction_object;
        sentry__transaction_incref(transaction);
        has_binding = scope->data->span || scope->data->transaction_object;
    }
    if (!has_binding && scope->parent) {
        return sentry__scope_ref_transaction_object(scope->parent);
    }
    return transaction;
}

void
sentry__scope_set_transaction_object(
    sentry_scope_t *scope, sentry_transaction_t *transaction)
{
    sentry__transaction_incref(transaction);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__span_decref(scope->data->span);
        scope->data->span = NULL;
        sentry__transaction_decref(scope->data->transaction_object);
        scope->data->transaction_object = transaction;
    }
    notify_trace(scope);
    sentry__scope_flush(scope);
}

bool
sentry__scope_remove_transaction_object(
    sentry_scope_t *scope, sentry_transaction_t *transaction)
{
    bool removed = false;
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        if (transaction && scope->data->transaction_object == transaction) {
            scope->data->transaction_object = NULL;
            removed = true;
        }
    }
    if (removed) {
        sentry__transaction_decref(transaction);
        notify_trace(scope);
    }
    if (removed) {
        sentry__scope_flush(scope);
    }
    return removed;
}

bool
sentry__scope_remove_transaction_value(
    sentry_scope_t *scope, sentry_value_t transaction)
{
    const char *span_id = sentry_value_as_string(
        sentry_value_get_by_key(transaction, "span_id"));
    sentry_transaction_t *transaction_object = NULL;
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        if (scope->data->transaction_object
            && value_has_span_id(
                scope->data->transaction_object->inner, span_id)) {
            transaction_object = scope->data->transaction_object;
            scope->data->transaction_object = NULL;
        }
    }
    sentry__transaction_decref(transaction_object);
    if (transaction_object) {
        notify_trace(scope);
    }
    return transaction_object != NULL;
}

bool
sentry__scope_restore_transaction_object(
    sentry_scope_t *scope, sentry_transaction_t *transaction)
{
    bool restored = false;
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        if (!scope->data->transaction_object && !scope->data->span
            && transaction) {
            scope->data->transaction_object = transaction;
            restored = true;
        }
    }
    if (restored) {
        notify_trace(scope);
        sentry__scope_flush(scope);
    }
    return restored;
}

sentry_span_t *
sentry__scope_ref_span(const sentry_scope_t *scope)
{
    sentry_span_t *span = NULL;
    bool has_binding = false;
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        span = scope->data->span;
        sentry__span_incref(span);
        has_binding = scope->data->span || scope->data->transaction_object;
    }
    if (!has_binding && scope->parent) {
        return sentry__scope_ref_span(scope->parent);
    }
    return span;
}

sentry_value_t
sentry__scope_load_span_or_transaction(const sentry_scope_t *scope)
{
    sentry_value_t value = sentry_value_new_null();
    bool has_binding = false;
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        has_binding = scope->data->span || scope->data->transaction_object;
        if (scope->data->span) {
            value = sentry__value_clone(scope->data->span->inner);
        } else if (scope->data->transaction_object) {
            value = sentry__value_clone(scope->data->transaction_object->inner);
        }
    }
    if (!has_binding && scope->parent) {
        return sentry__scope_load_span_or_transaction(scope->parent);
    }
    return value;
}

void
sentry__scope_set_span(sentry_scope_t *scope, sentry_span_t *span)
{
    sentry__span_incref(span);
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        sentry__transaction_decref(scope->data->transaction_object);
        scope->data->transaction_object = NULL;
        sentry__span_decref(scope->data->span);
        scope->data->span = span;
    }
    notify_trace(scope);
    sentry__scope_flush(scope);
}

bool
sentry__scope_remove_span(sentry_scope_t *scope, sentry_span_t *span)
{
    bool removed = false;
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        if (span && scope->data->span == span) {
            scope->data->span = NULL;
            removed = true;
        }
    }
    if (removed) {
        sentry__span_decref(span);
        notify_trace(scope);
    }
    if (removed) {
        sentry__scope_flush(scope);
    }
    return removed;
}

bool
sentry__scope_remove_span_value(sentry_scope_t *scope, sentry_value_t span)
{
    const char *span_id
        = sentry_value_as_string(sentry_value_get_by_key(span, "span_id"));
    sentry_span_t *scope_span = NULL;
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        if (scope->data->span
            && value_has_span_id(scope->data->span->inner, span_id)) {
            scope_span = scope->data->span;
            scope->data->span = NULL;
        }
    }
    sentry__span_decref(scope_span);
    if (scope_span != NULL) {
        notify_trace(scope);
        sentry__scope_flush(scope);
    }
    return scope_span != NULL;
}

bool
sentry__scope_restore_span(sentry_scope_t *scope, sentry_span_t *span)
{
    bool restored = false;
    SENTRY_SCOPE_WRITE_LOCK (scope->data) {
        if (!scope->data->span && !scope->data->transaction_object && span) {
            scope->data->span = span;
            restored = true;
        }
    }
    if (restored) {
        notify_trace(scope);
        sentry__scope_flush(scope);
    }
    return restored;
}

sentry_saved_trace_t
sentry__scope_save_active_trace(void)
{
    sentry_saved_trace_t trace = { 0 };
    SENTRY_WITH_SCOPE (scope) {
        SENTRY_SCOPE_READ_LOCK (scope->data) {
            trace.saved_span = scope->data->span;
            sentry__span_incref(trace.saved_span);
            trace.saved_tx_obj = scope->data->transaction_object;
            sentry__transaction_incref(trace.saved_tx_obj);
        }
    }
    trace.active_tx = trace.saved_span && trace.saved_span->transaction
        ? trace.saved_span->transaction
        : trace.saved_tx_obj;
    if (trace.active_tx) {
        sentry__transaction_incref(trace.active_tx);
    }
    return trace;
}

void
sentry__scope_restore_active_trace(sentry_saved_trace_t *trace)
{
    SENTRY_WITH_SCOPE_MUT (scope) {
        SENTRY_SCOPE_WRITE_LOCK (scope->data) {
            if (!scope->data->span && !scope->data->transaction_object
                && trace->saved_span) {
                scope->data->span = trace->saved_span;
                trace->saved_span = NULL;
            }
            if (!scope->data->transaction_object && !scope->data->span
                && trace->saved_tx_obj) {
                scope->data->transaction_object = trace->saved_tx_obj;
                trace->saved_tx_obj = NULL;
            }
        }
        sentry__scope_flush(scope);
    }
    sentry__span_decref(trace->saved_span);
    sentry__transaction_decref(trace->saved_tx_obj);
}

sentry_value_t
sentry__scope_ref_release(const sentry_scope_t *scope)
{
    sentry_value_t release = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        release = sentry_value_incref(scope->data->release);
    }
    if (sentry_value_is_null(release) && scope->parent) {
        return sentry__scope_ref_release(scope->parent);
    }
    return release;
}

sentry_value_t
sentry__scope_ref_environment(const sentry_scope_t *scope)
{
    sentry_value_t environment = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        environment = sentry_value_incref(scope->data->environment);
    }
    if (sentry_value_is_null(environment) && scope->parent) {
        return sentry__scope_ref_environment(scope->parent);
    }
    return environment;
}

sentry_value_t
sentry__scope_ref_transaction(const sentry_scope_t *scope)
{
    sentry_value_t transaction = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        transaction = sentry_value_incref(scope->data->transaction);
    }
    if (sentry_value_is_null(transaction) && scope->parent) {
        return sentry__scope_ref_transaction(scope->parent);
    }
    return transaction;
}

sentry_uuid_t
sentry_scope_attach_file(sentry_scope_t *scope, const char *path)
{
    return sentry_scope_attach_file_n(
        scope, path, sentry__guarded_strlen(path));
}

sentry_uuid_t
sentry_scope_attach_file_n(
    sentry_scope_t *scope, const char *path, size_t path_len)
{
    return sentry_scope_add_attachment(
        scope, sentry_attachment_from_file_n(path, path_len));
}

sentry_uuid_t
sentry_scope_attach_bytes(sentry_scope_t *scope, const char *buf,
    size_t buf_len, const char *filename)
{
    return sentry_scope_attach_bytes_n(
        scope, buf, buf_len, filename, sentry__guarded_strlen(filename));
}

sentry_uuid_t
sentry_scope_attach_bytes_n(sentry_scope_t *scope, const char *buf,
    size_t buf_len, const char *filename, size_t filename_len)
{
    return sentry_scope_add_attachment(scope,
        sentry_attachment_from_bytes_n(buf, buf_len, filename, filename_len));
}

#ifdef SENTRY_PLATFORM_WINDOWS
sentry_uuid_t
sentry_scope_attach_filew(sentry_scope_t *scope, const wchar_t *path)
{
    size_t path_len = path ? wcslen(path) : 0;
    return sentry_scope_attach_filew_n(scope, path, path_len);
}

sentry_uuid_t
sentry_scope_attach_filew_n(
    sentry_scope_t *scope, const wchar_t *path, size_t path_len)
{
    return sentry_scope_add_attachment(
        scope, sentry_attachment_from_filew_n(path, path_len));
}

sentry_uuid_t
sentry_scope_attach_bytesw(sentry_scope_t *scope, const char *buf,
    size_t buf_len, const wchar_t *filename)
{
    size_t filename_len = filename ? wcslen(filename) : 0;
    return sentry_scope_attach_bytesw_n(
        scope, buf, buf_len, filename, filename_len);
}

sentry_uuid_t
sentry_scope_attach_bytesw_n(sentry_scope_t *scope, const char *buf,
    size_t buf_len, const wchar_t *filename, size_t filename_len)
{
    return sentry_scope_add_attachment(scope,
        sentry_attachment_from_bytesw_n(buf, buf_len, filename, filename_len));
}
#endif

static sentry_value_t
load_context(const sentry_scope_t *scope, const char *key)
{
    sentry_value_t context = sentry_value_new_null();
    SENTRY_SCOPE_READ_LOCK (scope->data) {
        context = sentry__value_clone(
            sentry_value_get_by_key(scope->data->contexts, key));
    }
    if (scope->parent) {
        sentry_value_t parent = load_context(scope->parent, key);
        if (sentry_value_is_null(context)) {
            return parent;
        }
        sentry__value_merge_objects(context, parent);
        sentry_value_decref(parent);
    }
    return context;
}

void
sentry__scope_apply_to_telemetry(const sentry_scope_t *scope,
    sentry_value_t telemetry, sentry_value_t attributes)
{
    if (sentry_scope_begin_read(scope)) {
        return;
    }

    for (const sentry_scope_t *cur = scope; cur; cur = cur->parent) {
        sentry__value_merge_objects_shallow(attributes, cur->data->attributes);
    }
    sentry_span_t *span = sentry__scope_ref_span(scope);
    sentry_transaction_t *transaction
        = sentry__scope_ref_transaction_object(scope);
    sentry_value_t trace;
    if (span) {
        trace = span->inner;
    } else if (transaction) {
        trace = transaction->inner;
    } else {
        trace = sentry__scope_load_trace_context(scope);
    }
    sentry_value_t parent_span_id = sentry_value_new_null();
    sentry_value_t trace_id = sentry_value_get_by_key_owned(trace, "trace_id");
    if (span || transaction) {
        parent_span_id = sentry_value_get_by_key_owned(trace, "span_id");
    } else {
        sentry_value_decref(trace);
    }
    sentry__span_decref(span);
    sentry__transaction_decref(transaction);
    sentry_value_t os_context = load_context(scope, "os");
    sentry_value_t os_name = sentry_value_get_by_key_owned(os_context, "name");
    sentry_value_t os_version
        = sentry_value_get_by_key_owned(os_context, "version");
    sentry_value_t user = sentry__scope_ref_user(scope);
    sentry_value_t environment = sentry__scope_ref_environment(scope);
    sentry_value_t release = sentry__scope_ref_release(scope);
    sentry_scope_end_read(scope);
    sentry_value_decref(os_context);

    if (!sentry_value_is_null(parent_span_id)) {
        sentry__value_add_attribute(attributes, parent_span_id, "string",
            "sentry.trace.parent_span_id");
    }
    if (!sentry_value_is_null(trace_id)
        && sentry_value_is_null(
            sentry_value_get_by_key(telemetry, "trace_id"))) {
        sentry_value_set_by_key(
            telemetry, "trace_id", sentry_value_incref(trace_id));
    }
    sentry_value_decref(trace_id);

    if (!sentry_value_is_null(os_name)) {
        sentry__value_add_attribute(attributes, os_name, "string", "os.name");
    } else {
        sentry_value_decref(os_name);
    }
    if (!sentry_value_is_null(os_version)) {
        sentry__value_add_attribute(
            attributes, os_version, "string", "os.version");
    } else {
        sentry_value_decref(os_version);
    }

    if (!sentry_value_is_null(user)) {
        sentry_value_t user_id = sentry_value_get_by_key(user, "id");
        if (!sentry_value_is_null(user_id)) {
            sentry_value_incref(user_id);
            sentry__value_add_attribute(
                attributes, user_id, "string", "user.id");
        }

        sentry_value_t user_username
            = sentry_value_get_by_key(user, "username");
        if (!sentry_value_is_null(user_username)) {
            sentry_value_incref(user_username);
            sentry__value_add_attribute(
                attributes, user_username, "string", "user.name");
        }

        sentry_value_t user_email = sentry_value_get_by_key(user, "email");
        if (!sentry_value_is_null(user_email)) {
            sentry_value_incref(user_email);
            sentry__value_add_attribute(
                attributes, user_email, "string", "user.email");
        }
    }
    sentry_value_decref(user);

    if (!sentry_value_is_null(environment)) {
        sentry__value_add_attribute(attributes,
            sentry_value_incref(environment), "string", "sentry.environment");
    }
    sentry_value_decref(environment);

    if (!sentry_value_is_null(release)) {
        sentry__value_add_attribute(attributes, sentry_value_incref(release),
            "string", "sentry.release");
    }
    sentry_value_decref(release);
}

sentry_uuid_t
sentry_scope_get_last_event_id(const sentry_scope_t *scope)
{
    sentry_uuid_t event_id = sentry_uuid_nil();
    if (scope) {
        SENTRY_SCOPE_READ_LOCK (scope->data) {
            event_id = scope->data->last_event_id;
        }
    }
    return event_id;
}

void
sentry__scope_set_last_event_id(sentry_scope_t *scope, sentry_uuid_t event_id)
{
    if (scope) {
        SENTRY_SCOPE_WRITE_LOCK (scope->data) {
            scope->data->last_event_id = event_id;
        }
    }
}

void
sentry__scope_capture_envelope(sentry_scope_t *scope,
    sentry_transport_t *transport, sentry_envelope_t *envelope,
    const sentry_options_t *options)
{
    sentry_uuid_t event_id = sentry__envelope_get_event_id(envelope);
    if (!sentry_uuid_is_nil(&event_id)) {
        sentry__scope_set_last_event_id(scope, event_id);
    }

    sentry__submit_envelope(transport, envelope, options);
}
