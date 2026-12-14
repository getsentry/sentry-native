#include "sentry.h"
#include "sentry_alloc.h"
#include "sentry_backend.h"
#include "sentry_core.h"
#include "sentry_database.h"
#include "sentry_envelope.h"
#include "sentry_options.h"
#include "sentry_scope.h"
#include "sentry_testsupport.h"
#include "sentry_tracing.h"
#include "sentry_utils.h"

#define TEST_CHECK_UUID_EQUAL(Actual, Expected)                                \
    TEST_CHECK(memcmp(&(Actual), &(Expected), sizeof(sentry_uuid_t)) == 0)

typedef sentry_value_t (*scope_value_getter_t)(const sentry_scope_t *scope);
typedef void (*scope_value_setter_t)(
    sentry_scope_t *scope, const char *key, const char *value);

static sentry_value_t
scope_value_get_by_key(
    scope_value_getter_t get, const sentry_scope_t *scope, const char *key)
{
    sentry_value_t values = get(scope);
    sentry_value_t value
        = sentry_value_incref(sentry_value_get_by_key(values, key));
    sentry_value_decref(values);
    return value;
}

static size_t
scope_value_get_length(scope_value_getter_t get, const sentry_scope_t *scope)
{
    sentry_value_t value = get(scope);
    size_t length = sentry_value_get_length(value);
    sentry_value_decref(value);
    return length;
}

SENTRY_TEST(scope_write_nested)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);

    TEST_ASSERT(sentry_scope_begin_write(scope) == 0);
    sentry_scope_set_tag(scope, "first", "value");

    TEST_ASSERT(sentry_scope_begin_write(scope) == 0);
    sentry_scope_set_tag(scope, "second", "value");
    TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 2);
    sentry_scope_end_read(scope);
    sentry_scope_end_write(scope);

    sentry_scope_set_environment(scope, "production");
    sentry_value_t environment = sentry__scope_ref_environment(scope);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(environment), "production");
    sentry_value_decref(environment);
    sentry_scope_end_write(scope);

    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 2);
    sentry_scope_free(scope);
}

typedef struct {
    sentry_scope_t *scope;
    sentry_waitable_flag_t started;
    sentry_waitable_flag_t finished;
    sentry_value_t environment;
    sentry_value_t tag;
    int result;
    sentry_options_t *options;
} scope_access_thread_t;

SENTRY_THREAD_FN
read_scope_batch(void *data)
{
    scope_access_thread_t *state = data;
    sentry__waitable_flag_set(&state->started);
    if (state->options) {
        sentry_value_t event = sentry_value_new_event();
        sentry__scope_apply_to_event(
            state->scope, state->options, event, SENTRY_SCOPE_NONE);
        state->environment
            = sentry_value_get_by_key_owned(event, "environment");
        state->tag = sentry_value_get_by_key_owned(
            sentry_value_get_by_key(event, "tags"), "version");
        sentry_value_decref(event);
    } else {
        state->result = sentry_scope_begin_read(state->scope);
        if (state->result == 0) {
            state->environment = sentry__scope_ref_environment(state->scope);
            state->tag = scope_value_get_by_key(
                sentry__scope_load_tags, state->scope, "version");
            sentry_scope_end_read(state->scope);
        }
    }
    sentry__waitable_flag_set(&state->finished);
    return 0;
}

SENTRY_TEST(scope_write_exclusive)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);

    scope_access_thread_t state = { .scope = scope };
    sentry__waitable_flag_init(&state.started);
    sentry__waitable_flag_init(&state.finished);

    TEST_ASSERT(sentry_scope_begin_write(scope) == 0);
    sentry_scope_set_environment(scope, "new");
    sentry_threadid_t thread;
    sentry__thread_init(&thread);
    TEST_ASSERT(!sentry__thread_spawn(&thread, read_scope_batch, &state));
    TEST_ASSERT(sentry__waitable_flag_wait(&state.started, 1000));
    TEST_CHECK(!sentry__waitable_flag_wait(&state.finished, 10));

    sentry_scope_set_tag(scope, "version", "new");
    sentry_scope_end_write(scope);
    TEST_CHECK(sentry__waitable_flag_wait(&state.finished, 1000));
    sentry__thread_join(thread);
    sentry__thread_free(&thread);
    TEST_CHECK_INT_EQUAL(state.result, 0);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(state.environment), "new");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(state.tag), "new");
    sentry_value_decref(state.environment);
    sentry_value_decref(state.tag);

    sentry_scope_clear(scope);
    sentry_scope_set_tag(scope, "version", "old");
    sentry_scope_t *parent = sentry_scope_acquire();
    TEST_ASSERT(sentry_scope_begin_write(parent) == 0);
    sentry_scope_set_environment(parent, "old");
    scope_access_thread_t apply
        = { .scope = scope, .options = sentry_options_new() };
    sentry__waitable_flag_init(&apply.started);
    sentry__waitable_flag_init(&apply.finished);
    TEST_ASSERT(!sentry__thread_spawn(&thread, read_scope_batch, &apply));
    TEST_ASSERT(sentry__waitable_flag_wait(&apply.started, 1000));
    TEST_CHECK(!sentry__waitable_flag_wait(&apply.finished, 10));
    sentry_scope_set_tag(scope, "version", "new");
    sentry_scope_set_environment(parent, "new");
    sentry_scope_end_write(parent);
    TEST_CHECK(sentry__waitable_flag_wait(&apply.finished, 1000));
    sentry__thread_join(thread);
    sentry__thread_free(&thread);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(apply.environment), "new");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(apply.tag), "new");
    sentry_value_decref(apply.environment);
    sentry_value_decref(apply.tag);
    sentry_options_free(apply.options);
    sentry_scope_release(parent);
    sentry_scope_free(scope);
}

SENTRY_TEST(scope_contexts)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

#define TEST_CHECK_CONTEXT_EQUAL(event, key, value)                            \
    do {                                                                       \
        sentry_value_t contexts = sentry_value_get_by_key(event, "contexts");  \
        TEST_CHECK_STRING_EQUAL(                                               \
            sentry_value_as_string(sentry_value_get_by_key(contexts, key)),    \
            value);                                                            \
    } while (0)

    // global:
    // {"all":"global","scope":"global","global":"global"}
    sentry_set_context("all", sentry_value_new_string("global"));
    sentry_set_context("global", sentry_value_new_string("global"));
    sentry_set_context("scope", sentry_value_new_string("global"));

    SENTRY_WITH_SCOPE (global_scope) {
        // event:
        // {"all":"event","event":"event"}
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t contexts = sentry_value_new_object();
            sentry_value_set_by_key(
                contexts, "all", sentry_value_new_string("event"));
            sentry_value_set_by_key(
                contexts, "event", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "contexts", contexts);
        }

        // event <- global:
        // {"all":"event","event":"event","global":"global","scope":"global"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_CONTEXT_EQUAL(event, "all", "event");
        TEST_CHECK_CONTEXT_EQUAL(event, "event", "event");
        TEST_CHECK_CONTEXT_EQUAL(event, "global", "global");
        TEST_CHECK_CONTEXT_EQUAL(event, "scope", "global");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local:
        // {"all":"scope","scope":"scope","local":"local"}
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_scope_set_context(
            local_scope, "all", sentry_value_new_string("local"));
        sentry_scope_set_context(
            local_scope, "local", sentry_value_new_string("local"));
        sentry_scope_set_context(
            local_scope, "scope", sentry_value_new_string("local"));
        sentry_scope_set_context(
            local_scope, "removed", sentry_value_new_string("removed"));
        sentry_scope_set_context(
            local_scope, "n-removed", sentry_value_new_string("removed"));
        sentry_scope_remove_context(local_scope, "removed");
        sentry_scope_remove_context_n(local_scope, "n-removed-trailing", 9);
        sentry_value_t removed = scope_value_get_by_key(
            sentry__scope_load_contexts, local_scope, "removed");
        TEST_CHECK(sentry_value_is_null(removed));
        sentry_value_decref(removed);
        removed = scope_value_get_by_key(
            sentry__scope_load_contexts, local_scope, "n-removed");
        TEST_CHECK(sentry_value_is_null(removed));
        sentry_value_decref(removed);

        sentry_value_t contexts = sentry__scope_load_contexts(local_scope);
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(contexts, "global"), "\"global\"");
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(contexts, "scope"), "\"local\"");
        sentry_value_decref(contexts);

        // event:
        // {"all":"event","event":"event"}
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t contexts = sentry_value_new_object();
            sentry_value_set_by_key(
                contexts, "all", sentry_value_new_string("event"));
            sentry_value_set_by_key(
                contexts, "event", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "contexts", contexts);
        }

        // event <- local:
        // {"all":"event","event":"event","local":"local","scope":"local"}
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_CONTEXT_EQUAL(event, "all", "event");
        TEST_CHECK_CONTEXT_EQUAL(event, "event", "event");
        TEST_CHECK_CONTEXT_EQUAL(event, "local", "local");
        TEST_CHECK_CONTEXT_EQUAL(event, "scope", "local");

        // event <- global:
        // {"all":"event","event":"event","global":"global","local":"local","scope":"local"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_CONTEXT_EQUAL(event, "all", "event");
        TEST_CHECK_CONTEXT_EQUAL(event, "event", "event");
        TEST_CHECK_CONTEXT_EQUAL(event, "global", "global");
        TEST_CHECK_CONTEXT_EQUAL(event, "local", "local");
        TEST_CHECK_CONTEXT_EQUAL(event, "scope", "local");

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

#undef TEST_CHECK_CONTEXT_EQUAL

    sentry_close();
}

SENTRY_TEST(scope_update_context)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    // update into empty: context does not exist yet
    {
        sentry_value_t device = sentry_value_new_object();
        sentry_value_set_by_key(
            device, "model", sentry_value_new_string("Xbox Series X"));
        sentry_value_set_by_key(
            device, "family", sentry_value_new_string("Xbox"));
        sentry_update_context("device", device);

        SENTRY_WITH_SCOPE (scope) {
            sentry_value_t ctx = scope_value_get_by_key(
                sentry__scope_load_contexts, scope, "device");
            TEST_CHECK_STRING_EQUAL(
                sentry_value_as_string(sentry_value_get_by_key(ctx, "model")),
                "Xbox Series X");
            TEST_CHECK_STRING_EQUAL(
                sentry_value_as_string(sentry_value_get_by_key(ctx, "family")),
                "Xbox");
            sentry_value_decref(ctx);
        }
    }

    // update should overwrite existing keys
    {
        sentry_value_t extra = sentry_value_new_object();
        sentry_value_set_by_key(extra, "model", sentry_value_new_string("PC"));
        sentry_value_set_by_key(
            extra, "cpu_description", sentry_value_new_string("some cpu"));
        sentry_update_context("device", extra);

        SENTRY_WITH_SCOPE (scope) {
            sentry_value_t ctx = scope_value_get_by_key(
                sentry__scope_load_contexts, scope, "device");
            TEST_CHECK_STRING_EQUAL(
                sentry_value_as_string(sentry_value_get_by_key(ctx, "model")),
                "PC");
            TEST_CHECK_STRING_EQUAL(
                sentry_value_as_string(sentry_value_get_by_key(ctx, "family")),
                "Xbox");
            TEST_CHECK_STRING_EQUAL(
                sentry_value_as_string(
                    sentry_value_get_by_key(ctx, "cpu_description")),
                "some cpu");
            sentry_value_decref(ctx);
        }
    }

    // scoped update into empty
    {
        sentry_scope_t *local_scope = sentry_local_scope_new();

        sentry_value_t os = sentry_value_new_object();
        sentry_value_set_by_key(os, "name", sentry_value_new_string("SteamOS"));
        sentry_scope_update_context(local_scope, "os", os);

        sentry_value_t ctx = scope_value_get_by_key(
            sentry__scope_load_contexts, local_scope, "os");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(ctx, "name")),
            "SteamOS");
        sentry_value_decref(ctx);

        // scoped update overwrites existing keys
        sentry_value_t os2 = sentry_value_new_object();
        sentry_value_set_by_key(os2, "name", sentry_value_new_string("Linux"));
        sentry_value_set_by_key(os2, "version", sentry_value_new_string("6.1"));
        sentry_scope_update_context(local_scope, "os", os2);

        ctx = scope_value_get_by_key(
            sentry__scope_load_contexts, local_scope, "os");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(ctx, "name")),
            "Linux");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(ctx, "version")),
            "6.1");
        sentry_value_decref(ctx);

        sentry_scope_free(local_scope);
    }

    sentry_close();
}

SENTRY_TEST(scope_propagation_context)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    sentry_set_trace("aaaabbbbccccddddeeeeffff00001111", "9c2a92b49b7c4d1e");

#define TEST_CHECK_EVENT_TRACE_ID_EQUAL(event, value)                          \
    do {                                                                       \
        sentry_value_t trace = sentry_value_get_by_key(                        \
            sentry_value_get_by_key(event, "contexts"), "trace");              \
        TEST_CHECK_STRING_EQUAL(                                               \
            sentry_value_as_string(                                            \
                sentry_value_get_by_key(trace, "trace_id")),                   \
            value);                                                            \
    } while (0)

    SENTRY_WITH_SCOPE (global_scope) {
        // event without contexts receives the trace from propagation
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EVENT_TRACE_ID_EQUAL(
            event, "aaaabbbbccccddddeeeeffff00001111");
        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // event with pre-existing contexts still receives the trace
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t contexts = sentry_value_new_object();
            sentry_value_set_by_key(
                contexts, "custom", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "contexts", contexts);
        }
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EVENT_TRACE_ID_EQUAL(
            event, "aaaabbbbccccddddeeeeffff00001111");
        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local scope applied first must not prevent the global scope
        // from adding the trace context afterwards
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_value_t trace = sentry__scope_load_trace_context(local_scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
            "aaaabbbbccccddddeeeeffff00001111");
        TEST_CHECK(!sentry__scope_is_trace_managed(local_scope));
        sentry__scope_update_dsc(local_scope, options);
        sentry_value_t dsc = sentry__scope_load_dsc(local_scope);
        TEST_CHECK(
            sentry_value_as_double(sentry_value_get_by_key(dsc, "sample_rand"))
            == sentry_value_as_double(
                sentry_value_get_by_key(trace, "sample_rand")));
        sentry_value_decref(dsc);
        sentry_value_decref(trace);
        sentry_value_t propagation
            = sentry__scope_load_propagation_context(local_scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(propagation, "trace"), "trace_id")),
            "aaaabbbbccccddddeeeeffff00001111");
        sentry_value_decref(propagation);
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EVENT_TRACE_ID_EQUAL(
            event, "aaaabbbbccccddddeeeeffff00001111");

        sentry__scope_regenerate_propagation_context(local_scope);
        TEST_CHECK(sentry__scope_is_trace_managed(local_scope));
        propagation = sentry__scope_load_propagation_context(local_scope);
        TEST_CHECK(sentry_value_is_null(sentry_value_get_by_key(
            sentry_value_get_by_key(propagation, "trace"), "parent_span_id")));
        sentry_value_decref(propagation);
        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // event that carries its own trace context keeps it
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t trace = sentry_value_new_object();
            sentry_value_set_by_key(trace, "trace_id",
                sentry_value_new_string("11112222333344445555666677778888"));
            sentry_value_t contexts = sentry_value_new_object();
            sentry_value_set_by_key(contexts, "trace", trace);
            sentry_value_set_by_key(event, "contexts", contexts);
        }
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EVENT_TRACE_ID_EQUAL(
            event, "11112222333344445555666677778888");
        sentry_value_decref(event);
    }

#undef TEST_CHECK_EVENT_TRACE_ID_EQUAL

    sentry_close();
}

SENTRY_TEST(scope_set_trace)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    sentry_value_t global_trace = sentry_value_new_null();
    SENTRY_WITH_SCOPE (global_scope) {
        global_trace = sentry__scope_load_trace_context(global_scope);
    }

    sentry_scope_t *local_scope = sentry_local_scope_new();
    TEST_CHECK(sentry__scope_is_trace_managed(local_scope));

    sentry_scope_set_trace(
        local_scope, "aaaabbbbccccddddeeeeffff00001111", "9c2a92b49b7c4d1e");
    TEST_CHECK(!sentry__scope_is_trace_managed(local_scope));

    sentry_value_t trace = sentry__scope_load_trace_context(local_scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
        "aaaabbbbccccddddeeeeffff00001111");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                trace, "parent_span_id")),
        "9c2a92b49b7c4d1e");
    sentry_value_t dsc = sentry__scope_load_dsc(local_scope);
    TEST_CHECK(
        sentry_value_as_double(sentry_value_get_by_key(dsc, "sample_rand"))
        == sentry_value_as_double(
            sentry_value_get_by_key(trace, "sample_rand")));
    sentry_value_decref(dsc);
    sentry_value_decref(trace);

    // the global scope keeps its trace
    SENTRY_WITH_SCOPE (global_scope) {
        trace = sentry__scope_load_trace_context(global_scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
            sentry_value_as_string(
                sentry_value_get_by_key(global_trace, "trace_id")));
        sentry_value_decref(trace);
    }
    sentry_value_decref(global_trace);

    sentry_scope_set_trace_n(
        local_scope, "11112222333344445555666677778888xxxx", 32, NULL, 0);
    trace = sentry__scope_load_trace_context(local_scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
        "11112222333344445555666677778888");
    TEST_CHECK(
        sentry_value_is_null(sentry_value_get_by_key(trace, "parent_span_id")));
    sentry_value_decref(trace);

    sentry_scope_free(local_scope);
    sentry_close();
}

static void
store_trace_header(sentry_envelope_t *envelope, void *data)
{
    sentry_value_t *trace = data;
    sentry_value_decref(*trace);
    *trace = sentry_value_incref(sentry_envelope_get_header(envelope, "trace"));
    TEST_CHECK(sentry_value_is_null(
        sentry_value_get_by_key(sentry_envelope_get_event(envelope), "dsc")));
    sentry_envelope_free(envelope);
}

SENTRY_TEST(scope_capture_dsc)
{
    sentry_value_t trace = sentry_value_new_null();
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_traces_sample_rate(options, 0.5);
    sentry_transport_t *transport = sentry_transport_new(store_trace_header);
    sentry_transport_set_state(transport, &trace);
    sentry_options_set_transport(options, transport);
    sentry_init(options);

    SENTRY_WITH_SCOPE_MUT (global_scope) {
        sentry__scope_set_trace_context(
            global_scope, "sample_rand", sentry_value_new_double(0.25));
    }

    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_trace(
        scope, "aaaabbbbccccddddeeeeffff00001111", "9c2a92b49b7c4d1e");
    sentry__scope_set_trace_context(
        scope, "sample_rand", sentry_value_new_double(0.75));

    sentry_scope_capture_event(scope, sentry_value_new_event(), NULL);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
        "aaaabbbbccccddddeeeeffff00001111");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "sampled")),
        "false");

    sentry_value_decref(trace);
    trace = sentry_value_new_null();
    sentry_scope_capture_feedback(
        scope, sentry_value_new_feedback("feedback", NULL, NULL, NULL), NULL);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
        "aaaabbbbccccddddeeeeffff00001111");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "sampled")),
        "false");

    sentry_scope_free(scope);
    sentry_close();
    sentry_value_decref(trace);
}

SENTRY_TEST(scope_continue_trace)
{
    sentry_value_t trace = sentry_value_new_null();
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_transport_t *transport = sentry_transport_new(store_trace_header);
    sentry_transport_set_state(transport, &trace);
    sentry_options_set_transport(options, transport);
    sentry_init(options);

    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_continue_trace(scope,
        "aaaabbbbccccddddeeeeffff00001111-9c2a92b49b7c4d1e-1",
        "sentry-environment=upstream");

    // the global scope keeps its trace
    SENTRY_WITH_SCOPE (global_scope) {
        sentry_value_t global_trace
            = sentry__scope_load_trace_context(global_scope);
        TEST_CHECK(strcmp(sentry_value_as_string(sentry_value_get_by_key(
                              global_trace, "trace_id")),
                       "aaaabbbbccccddddeeeeffff00001111")
            != 0);
        sentry_value_decref(global_trace);
    }

    sentry_scope_capture_event(scope, sentry_value_new_event(), NULL);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
        "aaaabbbbccccddddeeeeffff00001111");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "environment")),
        "upstream");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "sampled")),
        "true");

    sentry_scope_free(scope);
    sentry_close();
    sentry_value_decref(trace);
}

static void
collect_sentry_trace(const char *key, const char *value, void *userdata)
{
    if (strcmp(key, "sentry-trace") == 0) {
        snprintf((char *)userdata, 64, "%s", value);
    }
}

SENTRY_TEST(scope_iter_trace_propagation_headers)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    // a local scope without a trace falls back to the global one
    sentry_scope_t *scope = sentry_scope_new();
    char global_trace[64] = { 0 };
    char local_trace[64] = { 0 };
    sentry_iter_trace_propagation_headers(collect_sentry_trace, global_trace);
    sentry_scope_iter_trace_propagation_headers(
        scope, collect_sentry_trace, local_trace);
    TEST_CHECK_STRING_EQUAL(local_trace, global_trace);

    sentry_scope_set_trace(
        scope, "aaaabbbbccccddddeeeeffff00001111", "9c2a92b49b7c4d1e");
    sentry_scope_iter_trace_propagation_headers(
        scope, collect_sentry_trace, local_trace);
    TEST_CHECK(
        strncmp(local_trace, "aaaabbbbccccddddeeeeffff00001111-", 33) == 0);

    sentry_scope_free(scope);
    sentry_close();
}

SENTRY_TEST(scope_extra)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

#define TEST_CHECK_EXTRA_EQUAL(event, key, value)                              \
    do {                                                                       \
        sentry_value_t extra = sentry_value_get_by_key(event, "extra");        \
        TEST_CHECK_STRING_EQUAL(                                               \
            sentry_value_as_string(sentry_value_get_by_key(extra, key)),       \
            value);                                                            \
    } while (0)

    // global:
    // {"all":"global","scope":"global","global":"global"}
    sentry_set_extra("all", sentry_value_new_string("global"));
    sentry_set_extra("global", sentry_value_new_string("global"));
    sentry_set_extra("scope", sentry_value_new_string("global"));

    SENTRY_WITH_SCOPE (global_scope) {
        // event:
        // {"all":"event","event":"event"}
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t extra = sentry_value_new_object();
            sentry_value_set_by_key(
                extra, "all", sentry_value_new_string("event"));
            sentry_value_set_by_key(
                extra, "event", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "extra", extra);
        }

        // event <- global:
        // {"all":"event","event":"event","global":"global","scope":"global"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EXTRA_EQUAL(event, "all", "event");
        TEST_CHECK_EXTRA_EQUAL(event, "event", "event");
        TEST_CHECK_EXTRA_EQUAL(event, "global", "global");
        TEST_CHECK_EXTRA_EQUAL(event, "scope", "global");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local:
        // {"all":"scope","scope":"scope","local":"local"}
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_scope_set_extra(
            local_scope, "all", sentry_value_new_string("local"));
        sentry_scope_set_extra(
            local_scope, "local", sentry_value_new_string("local"));
        sentry_scope_set_extra(
            local_scope, "scope", sentry_value_new_string("local"));
        sentry_scope_set_extra(
            local_scope, "removed", sentry_value_new_string("removed"));
        sentry_scope_set_extra(
            local_scope, "n-removed", sentry_value_new_string("removed"));
        sentry_scope_remove_extra(local_scope, "removed");
        sentry_scope_remove_extra_n(local_scope, "n-removed-trailing", 9);
        sentry_value_t removed = scope_value_get_by_key(
            sentry__scope_load_extra, local_scope, "removed");
        TEST_CHECK(sentry_value_is_null(removed));
        sentry_value_decref(removed);
        removed = scope_value_get_by_key(
            sentry__scope_load_extra, local_scope, "n-removed");
        TEST_CHECK(sentry_value_is_null(removed));
        sentry_value_decref(removed);

        sentry_value_t extra = sentry__scope_load_extra(local_scope);
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(extra, "global"), "\"global\"");
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(extra, "scope"), "\"local\"");
        sentry_value_decref(extra);

        // event:
        // {"all":"event","event":"event"}
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t extra = sentry_value_new_object();
            sentry_value_set_by_key(
                extra, "all", sentry_value_new_string("event"));
            sentry_value_set_by_key(
                extra, "event", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "extra", extra);
        }

        // event <- local:
        // {"all":"event","event":"event","local":"local","scope":"local"}
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EXTRA_EQUAL(event, "all", "event");
        TEST_CHECK_EXTRA_EQUAL(event, "event", "event");
        TEST_CHECK_EXTRA_EQUAL(event, "local", "local");
        TEST_CHECK_EXTRA_EQUAL(event, "scope", "local");

        // event <- global:
        // {"all":"event","event":"event","global":"global","local":"local","scope":"local"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_EXTRA_EQUAL(event, "all", "event");
        TEST_CHECK_EXTRA_EQUAL(event, "event", "event");
        TEST_CHECK_EXTRA_EQUAL(event, "global", "global");
        TEST_CHECK_EXTRA_EQUAL(event, "local", "local");
        TEST_CHECK_EXTRA_EQUAL(event, "scope", "local");

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

#undef TEST_CHECK_EXTRA_EQUAL

    sentry_close();
}

SENTRY_TEST(scope_fingerprint)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    // global:
    // ["global1", "global2"]
    sentry_set_fingerprint("global1", "global2", NULL);

    SENTRY_WITH_SCOPE (global_scope) {
        // event:
        // null
        sentry_value_t event = sentry_value_new_object();

        // event <- global:
        // ["global1", "global2"]
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "fingerprint"),
            "[\"global1\",\"global2\"]");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // event:
        // ["event1", "event2"]
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t fingerprint = sentry_value_new_list();
            sentry_value_append(fingerprint, sentry_value_new_string("event1"));
            sentry_value_append(fingerprint, sentry_value_new_string("event2"));
            sentry_value_set_by_key(event, "fingerprint", fingerprint);
        }

        // event <- global:
        // ["event1", "event2"]
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "fingerprint"),
            "[\"event1\",\"event2\"]");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local:
        // ["local1", "local2"]
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_value_t local_fingerprint
            = sentry__scope_ref_fingerprint(local_scope);
        TEST_CHECK_JSON_VALUE(local_fingerprint, "[\"global1\",\"global2\"]");
        sentry_value_decref(local_fingerprint);
        sentry_scope_set_fingerprint(local_scope, "local1", "local2", NULL);

        // event:
        // ["event1", "event2"]
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t fingerprint = sentry_value_new_list();
            sentry_value_append(fingerprint, sentry_value_new_string("event1"));
            sentry_value_append(fingerprint, sentry_value_new_string("event2"));
            sentry_value_set_by_key(event, "fingerprint", fingerprint);
        }

        // event <- local:
        // ["event1", "event2"]
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "fingerprint"),
            "[\"event1\",\"event2\"]");

        // event <- global:
        // ["event1", "event2"]
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "fingerprint"),
            "[\"event1\",\"event2\"]");

        local_fingerprint = sentry__scope_ref_fingerprint(local_scope);
        sentry_scope_remove_fingerprint(local_scope);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(local_fingerprint), 2);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(
                sentry_value_get_by_index(local_fingerprint, 0)),
            "local1");
        sentry_value_decref(local_fingerprint);

        local_fingerprint = sentry__scope_ref_fingerprint(local_scope);
        TEST_CHECK_JSON_VALUE(local_fingerprint, "[\"global1\",\"global2\"]");
        sentry_value_decref(local_fingerprint);

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

    sentry_close();
}

SENTRY_TEST(scope_fingerprint_n)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    sentry_set_fingerprint_n(
        "alphabet", (size_t)5, "0123456789", (size_t)8, "xyz", (size_t)1, NULL);

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();

        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "fingerprint"),
            "[\"alpha\",\"01234567\",\"x\"]");

        sentry_value_decref(event);
    }

    sentry_close();
}

static sentry_value_t
before_send_capture_fingerprint(
    sentry_value_t event, sentry_hint_t *hint, void *data)
{
    (void)hint;
    char **fingerprint_json = data;
    *fingerprint_json
        = sentry_value_to_json(sentry_value_get_by_key(event, "fingerprint"));
    return event;
}

SENTRY_TEST(scope_remove_fingerprint_capture)
{
    char *fingerprint_json = NULL;

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(
        options, before_send_capture_fingerprint, &fingerprint_json);
    sentry_init(options);

    sentry_set_fingerprint("global1", "global2", NULL);

    sentry_scope_t *local_scope = sentry_local_scope_new();
    sentry_scope_set_fingerprint(local_scope, "local1", NULL);
    sentry_scope_remove_fingerprint(local_scope);
    sentry_scope_capture_event(local_scope,
        sentry_value_new_message_event(SENTRY_LEVEL_INFO, NULL, "test"), NULL);

    TEST_ASSERT(!!fingerprint_json);
    TEST_CHECK_STRING_EQUAL(fingerprint_json, "[\"global1\",\"global2\"]");
    sentry_free(fingerprint_json);

    sentry_close();
}

SENTRY_TEST(scope_tags)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

#define TEST_CHECK_TAG_EQUAL(event, key, value)                                \
    do {                                                                       \
        sentry_value_t tags = sentry_value_get_by_key(event, "tags");          \
        TEST_CHECK_STRING_EQUAL(                                               \
            sentry_value_as_string(sentry_value_get_by_key(tags, key)),        \
            value);                                                            \
    } while (0)

    // global:
    // {"all":"global","scope":"global","global":"global"}
    sentry_set_tag("all", "global");
    sentry_set_tag("scope", "overwritten");
    sentry_value_t global_tags = sentry_value_new_object();
    sentry_value_set_by_key(
        global_tags, "global", sentry_value_new_string("global"));
    sentry_value_set_by_key(
        global_tags, "scope", sentry_value_new_string("global"));
    sentry_value_set_by_key(global_tags, "invalid", sentry_value_new_int32(42));
    sentry_value_incref(global_tags);
    sentry_set_tags(global_tags);
    TEST_CHECK_INT_EQUAL(sentry_value_refcount(global_tags), 1);
    sentry_value_decref(global_tags);

    SENTRY_WITH_SCOPE (global_scope) {
        // event:
        // {"all":"event","event":"event"}
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t event_tags = sentry_value_new_object();
            sentry_value_set_by_key(
                event_tags, "all", sentry_value_new_string("event"));
            sentry_value_set_by_key(
                event_tags, "event", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "tags", event_tags);
        }

        // event <- global:
        // {"all":"event","event":"event","global":"global","scope":"global"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_TAG_EQUAL(event, "all", "event");
        TEST_CHECK_TAG_EQUAL(event, "event", "event");
        TEST_CHECK_TAG_EQUAL(event, "global", "global");
        TEST_CHECK_TAG_EQUAL(event, "scope", "global");
        TEST_CHECK(sentry_value_is_null(sentry_value_get_by_key(
            sentry_value_get_by_key(event, "tags"), "invalid")));

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local:
        // {"all":"scope","scope":"scope","local":"local"}
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_value_t local_tags = sentry__scope_load_tags(local_scope);
        sentry_value_set_by_key(
            local_tags, "scope", sentry_value_new_string("detached"));
        sentry_value_decref(local_tags);
        local_tags = sentry__scope_load_tags(local_scope);
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(local_tags, "scope"), "\"global\"");
        sentry_value_decref(local_tags);
        sentry_scope_set_tag(local_scope, "all", "local");
        sentry_scope_set_tag(local_scope, "scope", "overwritten");
        local_tags = sentry_value_new_object();
        sentry_value_set_by_key(
            local_tags, "local", sentry_value_new_string("local"));
        sentry_value_set_by_key(
            local_tags, "scope", sentry_value_new_string("local"));
        sentry_scope_set_tags(local_scope, local_tags);
        sentry_scope_set_tag(local_scope, "removed", "removed");
        sentry_scope_set_tag(local_scope, "n-removed", "removed");
        sentry_scope_remove_tag(local_scope, "removed");
        sentry_scope_remove_tag_n(local_scope, "n-removed-trailing", 9);
        sentry_value_t removed = scope_value_get_by_key(
            sentry__scope_load_tags, local_scope, "removed");
        TEST_CHECK(sentry_value_is_null(removed));
        sentry_value_decref(removed);
        removed = scope_value_get_by_key(
            sentry__scope_load_tags, local_scope, "n-removed");
        TEST_CHECK(sentry_value_is_null(removed));
        sentry_value_decref(removed);

        local_tags = sentry__scope_load_tags(local_scope);
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(local_tags, "global"), "\"global\"");
        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(local_tags, "scope"), "\"local\"");
        sentry_value_decref(local_tags);

        // event:
        // {"all":"event","event":"event"}
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t event_tags = sentry_value_new_object();
            sentry_value_set_by_key(
                event_tags, "all", sentry_value_new_string("event"));
            sentry_value_set_by_key(
                event_tags, "event", sentry_value_new_string("event"));
            sentry_value_set_by_key(event, "tags", event_tags);
        }

        // event <- local:
        // {"all":"event","event":"event","local":"local","scope":"local"}
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_TAG_EQUAL(event, "all", "event");
        TEST_CHECK_TAG_EQUAL(event, "event", "event");
        TEST_CHECK_TAG_EQUAL(event, "local", "local");
        TEST_CHECK_TAG_EQUAL(event, "scope", "local");

        // event <- global:
        // {"all":"event","event":"event","global":"global","local":"local","scope":"local"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_TAG_EQUAL(event, "all", "event");
        TEST_CHECK_TAG_EQUAL(event, "event", "event");
        TEST_CHECK_TAG_EQUAL(event, "global", "global");
        TEST_CHECK_TAG_EQUAL(event, "local", "local");
        TEST_CHECK_TAG_EQUAL(event, "scope", "local");

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

#undef TEST_CHECK_TAG_EQUAL

    sentry_close();
}

SENTRY_TEST(scope_user)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    // global: {"id":"1","username":"global","email":"@global"}
    sentry_set_user(sentry_value_new_user("1", "global", "@global", NULL));

    SENTRY_WITH_SCOPE (global_scope) {
        // event: {"id":"2","username":"event"}
        sentry_value_t event = sentry_value_new_object();
        sentry_value_set_by_key(
            event, "user", sentry_value_new_user("2", "event", NULL, NULL));

        // event <- global: {"id":"2","username":"event"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "user"),
            "{\"id\":\"2\",\"username\":\"event\"}");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local: {"id":"2","username":"local","email":"@local"}
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_value_t local_user = sentry__scope_ref_user(local_scope);
        TEST_CHECK_JSON_VALUE(local_user,
            "{\"id\":\"1\",\"username\":\"global\",\"email\":\"@global\"}");
        sentry_value_decref(local_user);
        sentry_scope_set_user(
            local_scope, sentry_value_new_user("2", "local", "@local", NULL));

        // event: {"id":"3","username":"event"}
        sentry_value_t event = sentry_value_new_object();
        sentry_value_set_by_key(
            event, "user", sentry_value_new_user("3", "event", NULL, NULL));

        // event <- local: {"id":"3","username":"event"}
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "user"),
            "{\"id\":\"3\",\"username\":\"event\"}");

        // event <- local: {"id":"3","username":"event"}
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "user"),
            "{\"id\":\"3\",\"username\":\"event\"}");

        local_user = sentry__scope_ref_user(local_scope);
        sentry_scope_set_user(local_scope, sentry_value_new_null());
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(local_user, "id")),
            "2");
        sentry_value_decref(local_user);

        local_user = sentry__scope_ref_user(local_scope);
        TEST_CHECK_JSON_VALUE(local_user,
            "{\"id\":\"1\",\"username\":\"global\",\"email\":\"@global\"}");
        sentry_value_decref(local_user);

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

    sentry_close();
}

SENTRY_TEST(scope_user_id)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "http://keya@127.0.0.1/42");
    sentry_init(options);

    // null user ID -> installation ID
    TEST_ASSERT(!!options->run->installation_id);
    sentry_set_user(sentry_value_new_user(NULL, "alice", NULL, NULL));
    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
        sentry_value_t user = sentry_value_get_by_key(event, "user");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "id")),
            options->run->installation_id);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "username")),
            "alice");
        sentry_value_decref(event);
    }

    // empty user ID
    sentry_set_user(sentry_value_new_user("", "bob", NULL, NULL));
    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
        sentry_value_t user = sentry_value_get_by_key(event, "user");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "id")), "");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "username")),
            "bob");
        sentry_value_decref(event);
    }

    // non-empty user ID
    sentry_set_user(sentry_value_new_user("42", "carol", NULL, NULL));
    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
        sentry_value_t user = sentry_value_get_by_key(event, "user");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "id")), "42");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "username")),
            "carol");
        sentry_value_decref(event);
    }

    // empty local scope does not shadow global user ID
    sentry_set_user(sentry_value_new_user("12345", "dave", NULL, NULL));
    sentry_value_t event = sentry_value_new_object();
    sentry_scope_t *local_scope = sentry_local_scope_new();
    sentry__scope_apply_to_event(
        local_scope, options, event, SENTRY_SCOPE_BREADCRUMBS);
    sentry_scope_free(local_scope);
    SENTRY_WITH_SCOPE (scope) {
        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_ALL);
    }
    sentry_value_t user = sentry_value_get_by_key(event, "user");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(user, "id")), "12345");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(user, "username")),
        "dave");
    sentry_value_decref(event);

    // remove_user -> installation ID
    sentry_remove_user();
    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
        sentry_value_t user = sentry_value_get_by_key(event, "user");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "id")),
            options->run->installation_id);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(user), 1);
        sentry_value_decref(event);
    }

    sentry_close();

    // empty installation ID -> no user ID
    SENTRY_TEST_OPTIONS_NEW(options2);
    sentry_options_set_installation_id(options2, "");
    sentry_init(options2);
    sentry_set_user(sentry_value_new_user(NULL, "erin", NULL, NULL));
    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(scope, options2, event, SENTRY_SCOPE_NONE);
        sentry_value_t user = sentry_value_get_by_key(event, "user");
        TEST_CHECK(sentry_value_is_null(sentry_value_get_by_key(user, "id")));
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(user, "username")),
            "erin");
        sentry_value_decref(event);
    }

    sentry_close();
}

SENTRY_TEST(scope_level)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

#define TEST_CHECK_LEVEL_EQUAL(event, value)                                   \
    do {                                                                       \
        sentry_value_t level = sentry_value_get_by_key(event, "level");        \
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(level), value);         \
    } while (0)

    // global: warning
    sentry_set_level(SENTRY_LEVEL_WARNING);

    SENTRY_WITH_SCOPE (global_scope) {
        // event: null
        sentry_value_t event = sentry_value_new_object();

        // event <- global: warning
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_LEVEL_EQUAL(event, "warning");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // event: info
        sentry_value_t event = sentry_value_new_object();
        sentry_value_set_by_key(
            event, "level", sentry_value_new_string("info"));

        // event <- global: info
        sentry__scope_apply_to_event(
            global_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_LEVEL_EQUAL(event, "info");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local: fatal
        sentry_scope_t *local_scope = sentry_local_scope_new();
        TEST_CHECK_INT_EQUAL(
            sentry__scope_get_level(local_scope), SENTRY_LEVEL_WARNING);
        sentry_scope_set_level(local_scope, SENTRY_LEVEL_FATAL);
        TEST_CHECK_INT_EQUAL(
            sentry__scope_get_level(local_scope), SENTRY_LEVEL_FATAL);

        // event: debug
        sentry_value_t event = sentry_value_new_object();
        sentry_value_set_by_key(
            event, "level", sentry_value_new_string("debug"));

        // event <- local: debug
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_LEVEL_EQUAL(event, "debug");

        // event <- global: debug
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_LEVEL_EQUAL(event, "debug");

        sentry_scope_set_level(local_scope, SENTRY_LEVEL_ERROR);
        TEST_CHECK_INT_EQUAL(
            sentry__scope_get_level(local_scope), SENTRY_LEVEL_ERROR);
        sentry_value_remove_by_key(event, "level");
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_LEVEL_EQUAL(event, "error");

        sentry_scope_clear(local_scope);
        TEST_CHECK_INT_EQUAL(
            sentry__scope_get_level(local_scope), SENTRY_LEVEL_WARNING);
        sentry_value_remove_by_key(event, "level");
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_LEVEL_EQUAL(event, "warning");
        sentry_set_level(SENTRY_LEVEL_DEBUG);
        TEST_CHECK_INT_EQUAL(
            sentry__scope_get_level(local_scope), SENTRY_LEVEL_DEBUG);

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

#undef TEST_CHECK_LEVEL_EQUAL

    sentry_close();
}

static sentry_value_t
breadcrumb_ts(const char *message, uint64_t ts)
{
    sentry_value_t breadcrumb = sentry_value_new_breadcrumb(NULL, message);
    sentry_value_set_by_key(breadcrumb, "timestamp",
        sentry__value_new_string_owned(sentry__usec_time_to_iso8601(ts)));
    return breadcrumb;
}

SENTRY_TEST(scope_breadcrumbs)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_max_breadcrumbs(options, 5);
    sentry_init(options);

    // isolation: ["global1", "global4"]
    sentry_add_breadcrumb(breadcrumb_ts("global1", 1));
    sentry_add_breadcrumb(breadcrumb_ts("global4", 4));

#define TEST_CHECK_MESSAGE_EQUAL(breadcrumbs, index, message)                  \
    TEST_CHECK_STRING_EQUAL(                                                   \
        sentry_value_as_string(sentry_value_get_by_key(                        \
            sentry_value_get_by_index(breadcrumbs, index), "message")),        \
        message)

    SENTRY_WITH_SCOPE (isolation_scope) {
        // event: null
        sentry_value_t event = sentry_value_new_object();

        // event <- isolation: ["global1", "global4"]
        sentry__scope_apply_to_event(
            isolation_scope, options, event, SENTRY_SCOPE_BREADCRUMBS);

        sentry_value_t result = sentry_value_get_by_key(event, "breadcrumbs");
        TEST_CHECK(sentry_value_get_type(result) == SENTRY_VALUE_TYPE_LIST);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(result), 2);
        TEST_CHECK_MESSAGE_EQUAL(result, 0, "global1");
        TEST_CHECK_MESSAGE_EQUAL(result, 1, "global4");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (isolation_scope) {
        // event: ["event3", "event5"]
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t breadcrumbs = sentry_value_new_list();
            sentry_value_append(breadcrumbs, breadcrumb_ts("event3", 3));
            sentry_value_append(breadcrumbs, breadcrumb_ts("event5", 5));
            sentry_value_set_by_key(event, "breadcrumbs", breadcrumbs);
        }

        // event <- isolation: ["global1", "event3", "global4", "event5"]
        sentry__scope_apply_to_event(
            isolation_scope, options, event, SENTRY_SCOPE_BREADCRUMBS);

        sentry_value_t result = sentry_value_get_by_key(event, "breadcrumbs");
        TEST_CHECK(sentry_value_get_type(result) == SENTRY_VALUE_TYPE_LIST);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(result), 4);
        TEST_CHECK_MESSAGE_EQUAL(result, 0, "global1");
        TEST_CHECK_MESSAGE_EQUAL(result, 1, "event3");
        TEST_CHECK_MESSAGE_EQUAL(result, 2, "global4");
        TEST_CHECK_MESSAGE_EQUAL(result, 3, "event5");

        sentry_value_decref(event);
    }

    SENTRY_WITH_SCOPE (isolation_scope) {
        // local: ["local2", "local6"]
        sentry_scope_t *local_scope = sentry_local_scope_new();
        TEST_CHECK_PTR_EQUAL(local_scope->parent, isolation_scope);
        sentry_scope_add_breadcrumb(local_scope, breadcrumb_ts("local2", 2));
        sentry_scope_add_breadcrumb(local_scope, breadcrumb_ts("local6", 6));

        sentry_value_t breadcrumbs
            = sentry__scope_breadcrumbs_to_list(local_scope);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(breadcrumbs), 4);
        TEST_CHECK_MESSAGE_EQUAL(breadcrumbs, 0, "global1");
        TEST_CHECK_MESSAGE_EQUAL(breadcrumbs, 1, "local2");
        TEST_CHECK_MESSAGE_EQUAL(breadcrumbs, 2, "global4");
        TEST_CHECK_MESSAGE_EQUAL(breadcrumbs, 3, "local6");
        sentry_value_decref(breadcrumbs);

        // event: ["event3", "event5"]
        sentry_value_t event = sentry_value_new_object();
        {
            sentry_value_t breadcrumbs = sentry_value_new_list();
            sentry_value_append(breadcrumbs, breadcrumb_ts("event3", 3));
            sentry_value_append(breadcrumbs, breadcrumb_ts("event5", 5));
            sentry_value_set_by_key(event, "breadcrumbs", breadcrumbs);
        }

        // event <- isolation: ["global1", "event3", "global4", "event5"]
        sentry_value_t isolation_event = sentry__value_clone(event);
        sentry__scope_apply_to_event(isolation_scope, options, isolation_event,
            SENTRY_SCOPE_BREADCRUMBS);

        sentry_value_t result
            = sentry_value_get_by_key(isolation_event, "breadcrumbs");
        TEST_CHECK(sentry_value_get_type(result) == SENTRY_VALUE_TYPE_LIST);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(result), 4);
        TEST_CHECK_MESSAGE_EQUAL(result, 0, "global1");
        TEST_CHECK_MESSAGE_EQUAL(result, 1, "event3");
        TEST_CHECK_MESSAGE_EQUAL(result, 2, "global4");
        TEST_CHECK_MESSAGE_EQUAL(result, 3, "event5");
        sentry_value_decref(isolation_event);

        // event <- local and isolation:
        // ["local2", "event3", "global4", "event5", "local6"]
        sentry__scope_apply_to_event(
            local_scope, options, event, SENTRY_SCOPE_BREADCRUMBS);

        result = sentry_value_get_by_key(event, "breadcrumbs");
        TEST_CHECK(sentry_value_get_type(result) == SENTRY_VALUE_TYPE_LIST);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(result), 5);
        TEST_CHECK_MESSAGE_EQUAL(result, 0, "local2");
        TEST_CHECK_MESSAGE_EQUAL(result, 1, "event3");
        TEST_CHECK_MESSAGE_EQUAL(result, 2, "global4");
        TEST_CHECK_MESSAGE_EQUAL(result, 3, "event5");
        TEST_CHECK_MESSAGE_EQUAL(result, 4, "local6");

        sentry_scope_free(local_scope);
        sentry_value_decref(event);
    }

    sentry_close();
}

static sentry_value_t
before_breadcrumb_discard_cb(sentry_value_t breadcrumb, void *data)
{
    (void)data;
    sentry_value_decref(breadcrumb);
    return sentry_value_new_null();
}

SENTRY_TEST(before_breadcrumb_discard)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_breadcrumb(
        options, before_breadcrumb_discard_cb, NULL);
    sentry_init(options);

    sentry_add_breadcrumb(sentry_value_new_breadcrumb(NULL, "discarded"));

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(
            scope, options, event, SENTRY_SCOPE_BREADCRUMBS);

        sentry_value_t breadcrumbs
            = sentry_value_get_by_key(event, "breadcrumbs");
        TEST_CHECK(sentry_value_is_null(breadcrumbs)
            || sentry_value_get_length(breadcrumbs) == 0);

        sentry_value_decref(event);
    }

    sentry_scope_t *local_scope = sentry_local_scope_new();
    sentry_scope_add_breadcrumb(
        local_scope, sentry_value_new_breadcrumb(NULL, "discarded"));
    sentry_value_t breadcrumbs = sentry__scope_breadcrumbs_to_list(local_scope);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(breadcrumbs), 0);
    sentry_value_decref(breadcrumbs);
    sentry_scope_free(local_scope);

    sentry_close();
}

static sentry_value_t
before_breadcrumb_modify_cb(sentry_value_t breadcrumb, void *data)
{
    (void)data;
    sentry_value_set_by_key(
        breadcrumb, "message", sentry_value_new_string("modified"));
    return breadcrumb;
}

SENTRY_TEST(before_breadcrumb_modify)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_breadcrumb(
        options, before_breadcrumb_modify_cb, NULL);
    sentry_init(options);

    sentry_add_breadcrumb(sentry_value_new_breadcrumb(NULL, "original"));

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(
            scope, options, event, SENTRY_SCOPE_BREADCRUMBS);

        sentry_value_t breadcrumbs
            = sentry_value_get_by_key(event, "breadcrumbs");
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(breadcrumbs), 1);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_index(breadcrumbs, 0), "message")),
            "modified");

        sentry_value_decref(event);
    }

    sentry_close();
}

static sentry_value_t
before_breadcrumb_passthrough_cb(sentry_value_t breadcrumb, void *data)
{
    (void)data;
    return breadcrumb;
}

SENTRY_TEST(before_breadcrumb_passthrough)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_breadcrumb(
        options, before_breadcrumb_passthrough_cb, NULL);
    sentry_init(options);

    sentry_add_breadcrumb(sentry_value_new_breadcrumb(NULL, "kept"));

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t event = sentry_value_new_object();
        sentry__scope_apply_to_event(
            scope, options, event, SENTRY_SCOPE_BREADCRUMBS);

        sentry_value_t breadcrumbs
            = sentry_value_get_by_key(event, "breadcrumbs");
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(breadcrumbs), 1);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_index(breadcrumbs, 0), "message")),
            "kept");

        sentry_value_decref(event);
    }

    sentry_close();
}

static sentry_value_t
before_send_modify_scope_values(
    sentry_value_t event, sentry_hint_t *UNUSED(hint), void *UNUSED(data))
{
    sentry_value_t contexts = sentry_value_get_by_key(event, "contexts");
    sentry_value_t gpu = sentry_value_get_by_key(contexts, "gpu");
    sentry_value_set_by_key(gpu, "name", sentry_value_new_string("modified"));
    sentry_value_set_by_key(
        gpu, "injected", sentry_value_new_string("injected"));

    sentry_value_t extra = sentry_value_get_by_key(event, "extra");
    sentry_value_t data_obj = sentry_value_get_by_key(extra, "data");
    sentry_value_set_by_key(
        data_obj, "key", sentry_value_new_string("modified"));
    sentry_value_set_by_key(
        data_obj, "injected", sentry_value_new_string("injected"));

    sentry_value_t user = sentry_value_get_by_key(event, "user");
    sentry_value_set_by_key(
        user, "username", sentry_value_new_string("modified"));
    sentry_value_set_by_key(
        user, "injected", sentry_value_new_string("injected"));

    sentry_value_t fingerprint = sentry_value_get_by_key(event, "fingerprint");
    sentry_value_append(fingerprint, sentry_value_new_string("injected"));

    return event;
}

SENTRY_TEST(scope_clone)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_before_send(
        options, before_send_modify_scope_values, NULL);
    sentry_init(options);

    sentry_value_t gpu = sentry_value_new_object();
    sentry_value_set_by_key(gpu, "name", sentry_value_new_string("original"));
    sentry_set_context("gpu", gpu);

    sentry_value_t data = sentry_value_new_object();
    sentry_value_set_by_key(data, "key", sentry_value_new_string("original"));
    sentry_set_extra("data", data);

    sentry_set_user(sentry_value_new_user("1", "original", NULL, NULL));
    sentry_set_fingerprint("fp1", "fp2", NULL);

    // before_send modifies contexts, extra, user, and fingerprint on the event
    sentry_capture_event(
        sentry_value_new_message_event(SENTRY_LEVEL_INFO, NULL, "test"));

    // scope values must not be corrupted by before_send modifications
    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t scope_gpu
            = scope_value_get_by_key(sentry__scope_load_contexts, scope, "gpu");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(scope_gpu, "name")),
            "original");
        TEST_CHECK(sentry_value_is_null(
            sentry_value_get_by_key(scope_gpu, "injected")));
        sentry_value_decref(scope_gpu);

        sentry_value_t scope_data
            = scope_value_get_by_key(sentry__scope_load_extra, scope, "data");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(scope_data, "key")),
            "original");
        TEST_CHECK(sentry_value_is_null(
            sentry_value_get_by_key(scope_data, "injected")));
        sentry_value_decref(scope_data);

        sentry_value_t scope_user = sentry__scope_ref_user(scope);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                    scope_user, "username")),
            "original");
        TEST_CHECK(sentry_value_is_null(
            sentry_value_get_by_key(scope_user, "injected")));
        sentry_value_decref(scope_user);

        sentry_value_t scope_fingerprint = sentry__scope_ref_fingerprint(scope);
        TEST_CHECK_INT_EQUAL(sentry_value_get_length(scope_fingerprint), 2);
        sentry_value_decref(scope_fingerprint);
    }

    sentry_close();
}

SENTRY_TEST(scope_global_attributes)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    // Test setting a valid attribute on the global scope
    sentry_value_t valid_attr = sentry_value_new_attribute(
        sentry_value_new_string("test_value"), NULL);
    sentry_set_attribute("valid_key", valid_attr);

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(scope);
        sentry_value_t retrieved_attr
            = sentry_value_get_by_key(attributes, "valid_key");

        // Check that the attribute was set
        TEST_CHECK(!sentry_value_is_null(retrieved_attr));
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                    retrieved_attr, "type")),
            "string");
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                    retrieved_attr, "value")),
            "test_value");
        sentry_value_decref(attributes);
    }

    // Test that invalid attributes (missing 'value' or 'type') are not set
    sentry_value_t invalid_attr_no_value = sentry_value_new_object();
    sentry_value_set_by_key(
        invalid_attr_no_value, "type", sentry_value_new_string("string"));
    // Missing 'value' field
    sentry_set_attribute("invalid_no_value", invalid_attr_no_value);

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(scope);
        sentry_value_t retrieved_attr
            = sentry_value_get_by_key(attributes, "invalid_no_value");

        // Check that the attribute was NOT set
        TEST_CHECK(sentry_value_is_null(retrieved_attr));
        sentry_value_decref(attributes);
    }

    // Test invalid attribute missing 'type'
    sentry_value_t invalid_attr_no_type = sentry_value_new_object();
    sentry_value_set_by_key(
        invalid_attr_no_type, "value", sentry_value_new_string("some_value"));
    // Missing 'type' field
    sentry_set_attribute("invalid_no_type", invalid_attr_no_type);

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(scope);
        sentry_value_t retrieved_attr
            = sentry_value_get_by_key(attributes, "invalid_no_type");

        // Check that the attribute was NOT set
        TEST_CHECK(sentry_value_is_null(retrieved_attr));
        sentry_value_decref(attributes);
    }

    // Test removing an attribute
    sentry_remove_attribute("valid_key");

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(scope);
        sentry_value_t retrieved_attr
            = sentry_value_get_by_key(attributes, "valid_key");

        // Check that the attribute was removed
        TEST_CHECK(sentry_value_is_null(retrieved_attr));
        sentry_value_decref(attributes);
    }

    // Test setting attribute with _n variant
    sentry_value_t attr_n
        = sentry_value_new_attribute(sentry_value_new_int32(42), "percent");
    sentry_set_attribute_n("key_n", 5, attr_n);

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(scope);
        sentry_value_t retrieved_attr
            = sentry_value_get_by_key(attributes, "key_n");

        // Check that the attribute was set
        TEST_CHECK(!sentry_value_is_null(retrieved_attr));
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                    retrieved_attr, "type")),
            "integer");
        TEST_CHECK(sentry_value_as_int32(
                       sentry_value_get_by_key(retrieved_attr, "value"))
            == 42);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                    retrieved_attr, "unit")),
            "percent");
        sentry_value_decref(attributes);
    }

    sentry_close();
}

SENTRY_TEST(scope_local_attributes)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    // global:
    // {"all":"global","scope":"global","global":"global"}
    sentry_set_attribute("all",
        sentry_value_new_attribute(sentry_value_new_string("global"), NULL));
    sentry_set_attribute("global",
        sentry_value_new_attribute(sentry_value_new_string("global"), NULL));
    sentry_set_attribute("scope",
        sentry_value_new_attribute(sentry_value_new_string("global"), NULL));

    SENTRY_WITH_SCOPE (global_scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(global_scope);

        // Verify global attributes are set
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(attributes, "all"), "value")),
            "global");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(attributes, "global"), "value")),
            "global");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(attributes, "scope"), "value")),
            "global");
        sentry_value_decref(attributes);
    }

    SENTRY_WITH_SCOPE (global_scope) {
        // local:
        // {"all":"local","scope":"local","local":"local"}
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_scope_set_attribute(local_scope, "all",
            sentry_value_new_attribute(sentry_value_new_string("local"), NULL));
        sentry_scope_set_attribute(local_scope, "local",
            sentry_value_new_attribute(sentry_value_new_string("local"), NULL));
        sentry_scope_set_attribute(local_scope, "scope",
            sentry_value_new_attribute(sentry_value_new_string("local"), NULL));

        sentry_value_t local_attributes
            = sentry__scope_load_attributes(local_scope);

        TEST_CHECK_JSON_VALUE(
            sentry_value_get_by_key(local_attributes, "global"),
            "{\"type\":\"string\",\"value\":\"global\"}");

        // Verify local attributes are set
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(local_attributes, "all"), "value")),
            "local");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(local_attributes, "local"), "value")),
            "local");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(local_attributes, "scope"), "value")),
            "local");

        // Verify global scope still has its own attributes
        sentry_value_t global_attributes
            = sentry__scope_load_attributes(global_scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(global_attributes, "all"), "value")),
            "global");
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(
                sentry_value_get_by_key(global_attributes, "global"), "value")),
            "global");
        sentry_value_decref(global_attributes);
        sentry_value_decref(local_attributes);

        sentry_scope_free(local_scope);
    }

    // Test removing attributes from global scope
    sentry_remove_attribute("all");

    SENTRY_WITH_SCOPE (scope) {
        sentry_value_t attributes = sentry__scope_load_attributes(scope);
        TEST_CHECK(
            sentry_value_is_null(sentry_value_get_by_key(attributes, "all")));
        // Other attributes should still exist
        TEST_CHECK(!sentry_value_is_null(
            sentry_value_get_by_key(attributes, "global")));
        TEST_CHECK(!sentry_value_is_null(
            sentry_value_get_by_key(attributes, "scope")));
        sentry_value_decref(attributes);
    }

    // Test _n variants with local scope
    SENTRY_WITH_SCOPE (global_scope) {
        sentry_scope_t *local_scope = sentry_local_scope_new();
        sentry_scope_set_attribute_n(local_scope, "test_key", 8,
            sentry_value_new_attribute(sentry_value_new_int32(100), "percent"));

        sentry_value_t local_attributes
            = sentry__scope_load_attributes(local_scope);
        sentry_value_t attr
            = sentry_value_get_by_key(local_attributes, "test_key");

        TEST_CHECK(!sentry_value_is_null(attr));
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(attr, "type")),
            "integer");
        TEST_CHECK(sentry_value_as_int32(sentry_value_get_by_key(attr, "value"))
            == 100);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(attr, "unit")),
            "percent");

        sentry_value_decref(local_attributes);

        // Remove using _n variant
        sentry_scope_remove_attribute_n(local_scope, "test_key", 8);
        local_attributes = sentry__scope_load_attributes(local_scope);
        TEST_CHECK(sentry_value_is_null(
            sentry_value_get_by_key(local_attributes, "test_key")));
        sentry_value_decref(local_attributes);

        sentry_scope_free(local_scope);
    }

    // Test that invalid attributes are not set on local scope
    SENTRY_WITH_SCOPE (global_scope) {
        sentry_scope_t *local_scope = sentry_local_scope_new();

        // Try to set invalid attribute (missing 'value')
        sentry_value_t invalid_attr = sentry_value_new_object();
        sentry_value_set_by_key(
            invalid_attr, "type", sentry_value_new_string("string"));
        sentry_scope_set_attribute(local_scope, "invalid", invalid_attr);

        sentry_value_t local_attributes
            = sentry__scope_load_attributes(local_scope);
        TEST_CHECK(sentry_value_is_null(
            sentry_value_get_by_key(local_attributes, "invalid")));
        sentry_value_decref(local_attributes);

        sentry_scope_free(local_scope);
    }

    sentry_close();
}

SENTRY_TEST(scope_release)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_scope_set_release(scope, "my-release");
        sentry_value_t release = sentry__scope_ref_release(scope);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(release), "my-release");
        sentry_value_decref(release);
        sentry_value_t dsc = sentry__scope_load_dsc(scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(dsc, "release")),
            "my-release");
        sentry_value_decref(dsc);
    }

    sentry_close();
}

SENTRY_TEST(scope_environment)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_scope_set_environment(scope, "my-environment");
        sentry_value_t environment = sentry__scope_ref_environment(scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(environment), "my-environment");
        sentry_value_decref(environment);
        sentry_value_t dsc = sentry__scope_load_dsc(scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(dsc, "environment")),
            "my-environment");
        sentry_value_decref(dsc);
    }

    sentry_close();
}

SENTRY_TEST(scope_transaction)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_scope_set_transaction(scope, "my-transaction");
        sentry_value_t transaction = sentry__scope_ref_transaction(scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(transaction), "my-transaction");
        sentry_value_decref(transaction);

        sentry_scope_t *local_scope = sentry_scope_new();
        for (size_t i = 0; i < 3; i++) {
            if (i == 1) {
                sentry_scope_set_transaction(local_scope, "local-transaction");
            } else if (i == 2) {
                sentry_scope_clear(local_scope);
            }
            transaction = sentry__scope_ref_transaction(local_scope);
            TEST_CHECK_STRING_EQUAL(sentry_value_as_string(transaction),
                i == 1 ? "local-transaction" : "my-transaction");
            sentry_value_decref(transaction);
        }
        sentry_scope_free(local_scope);
    }

    sentry_close();
}

typedef struct {
    sentry_value_t release;
    sentry_value_t environment;
    sentry_value_t transaction;
    sentry_value_t fingerprint;
    sentry_level_t level;
    sentry_value_t user;
    sentry_value_t breadcrumbs;
    sentry_value_t tags;
    sentry_value_t extras;
    sentry_value_t contexts;
    sentry_value_t attachments;
    bool was_called;
    bool was_cleared;
    size_t set_tag_count;
    sentry_scope_t *scope;
} test_observer_data_t;

typedef struct {
    test_observer_data_t *self_data;
    test_observer_data_t *nested_data;
    sentry_scope_observer_t *self;
    sentry_scope_observer_t *added;
} reentrant_observer_data_t;

typedef struct {
    sentry_scope_t *scope;
    test_observer_data_t *data;
} clear_observer_data_t;

typedef struct {
    size_t total_flush_count;
    size_t nested_flush_count;
    bool was_called;
} deferred_flush_observer_data_t;

static void
deferred_flush_scope(void *data)
{
    deferred_flush_observer_data_t *d = (deferred_flush_observer_data_t *)data;
    d->total_flush_count++;
}

static void
observe_set_release(void *data, sentry_value_t release)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    sentry_value_decref(d->release);
    d->release = sentry_value_incref(release);
    d->was_called = true;
}

static void
observe_clear(void *data)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    d->was_cleared = true;
}

static void
observe_clear_wrapped(void *data)
{
    clear_observer_data_t *d = (clear_observer_data_t *)data;
    d->data->was_cleared = true;
}

static void
observe_set_environment(void *data, sentry_value_t environment)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    sentry_value_decref(d->environment);
    d->environment = sentry_value_incref(environment);
    d->was_called = true;
}

static void
observe_set_transaction(void *data, sentry_value_t transaction)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    sentry_value_decref(d->transaction);
    d->transaction = sentry_value_incref(transaction);
    d->was_called = true;
}

static void
observe_set_fingerprint(void *data, sentry_value_t fingerprint)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (!sentry_value_is_null(d->fingerprint)) {
        sentry_value_decref(d->fingerprint);
    }
    sentry_value_incref(fingerprint);
    d->fingerprint = fingerprint;
    d->was_called = true;
}

static void
observe_set_level(void *data, sentry_level_t level)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    d->level = level;
    d->was_called = true;
}

static void
observe_add_attachment(void *data, sentry_value_t attachment)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->attachments)) {
        d->attachments = sentry_value_new_list();
    }
    sentry_value_t obj = sentry_value_new_object();
    const char *filename = sentry__attachment_get_filename(attachment);
    if (filename) {
        sentry_value_set_by_key(
            obj, "filename", sentry_value_new_string(filename));
    }
    size_t bytes_len = 0;
    const char *bytes = sentry__attachment_get_bytes(attachment, &bytes_len);
    if (bytes) {
        sentry_value_set_by_key(
            obj, "buf", sentry_value_new_string_n(bytes, bytes_len));
    }
    sentry_value_append(d->attachments, obj);
    d->was_called = true;
}

static void
observe_remove_attachment(void *data, sentry_value_t attachment)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->attachments)) {
        d->attachments = sentry_value_new_list();
    }
    sentry_value_t obj = sentry_value_new_object();
    const char *filename = sentry__attachment_get_filename(attachment);
    if (filename) {
        sentry_value_set_by_key(
            obj, "filename", sentry_value_new_string(filename));
    }
    sentry_value_set_by_key(obj, "removed", sentry_value_new_bool(true));
    sentry_value_append(d->attachments, obj);
    d->was_called = true;
}

static void
observe_set_user(void *data, sentry_value_t user)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (!sentry_value_is_null(d->user)) {
        sentry_value_decref(d->user);
    }
    sentry_value_incref(user);
    d->user = user;
    d->was_called = true;
}

static void
observe_add_breadcrumb(void *data, sentry_value_t breadcrumb)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (d->scope) {
        sentry_scope_t *scope = d->scope;
        d->scope = NULL;
        sentry_scope_add_breadcrumb(
            scope, sentry_value_new_breadcrumb(NULL, "replacement"));
    }
    if (sentry_value_is_null(d->breadcrumbs)) {
        d->breadcrumbs = sentry_value_new_list();
    }
    sentry_value_incref(breadcrumb);
    sentry_value_append(d->breadcrumbs, breadcrumb);
    d->was_called = true;
}

static void
observe_set_tag(void *data, const char *key, sentry_value_t value)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->tags)) {
        d->tags = sentry_value_new_object();
    }
    sentry_value_set_by_key(d->tags, key, sentry_value_incref(value));
    d->was_called = true;
    d->set_tag_count++;
}

static void
observe_set_tag_remove_self_and_add(
    void *data, const char *key, sentry_value_t value)
{
    reentrant_observer_data_t *d = (reentrant_observer_data_t *)data;
    observe_set_tag(d->self_data, key, value);
    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_remove_observer(scope, d->self);
        TEST_CHECK(sentry__scope_add_observer(scope, d->added));
    }
    d->nested_data->was_called = false;
    sentry_set_extra("nested", sentry_value_new_string("notify"));
    TEST_CHECK(d->nested_data->was_called);
}

static void
observe_set_tag_remove_self(void *data, const char *key, sentry_value_t value)
{
    reentrant_observer_data_t *d = (reentrant_observer_data_t *)data;
    observe_set_tag(d->self_data, key, value);
    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_remove_observer(scope, d->self);
    }
}

static void
observe_set_tag_clear_scope(void *data, const char *key, sentry_value_t value)
{
    clear_observer_data_t *d = (clear_observer_data_t *)data;
    observe_set_tag(d->data, key, value);
    sentry_scope_clear(d->scope);
}

static void
observe_set_tag_mutate_nested_scope(
    void *data, const char *UNUSED(key), sentry_value_t UNUSED(value))
{
    deferred_flush_observer_data_t *d = (deferred_flush_observer_data_t *)data;
    d->was_called = true;
    sentry_set_extra("nested", sentry_value_new_string("value"));
    d->nested_flush_count = d->total_flush_count;
}

static void
observe_remove_tag(void *data, const char *key)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->tags)) {
        d->tags = sentry_value_new_object();
    }
    sentry_value_set_by_key(d->tags, key, sentry_value_new_string("(removed)"));
    d->was_called = true;
}

static void
observe_set_extra(void *data, const char *key, sentry_value_t value)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->extras)) {
        d->extras = sentry_value_new_object();
    }
    sentry_value_incref(value);
    sentry_value_set_by_key(d->extras, key, value);
    d->was_called = true;
}

static void
observe_remove_extra(void *data, const char *key)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->extras)) {
        d->extras = sentry_value_new_object();
    }
    sentry_value_set_by_key(
        d->extras, key, sentry_value_new_string("(removed)"));
    d->was_called = true;
}

static void
observe_set_context(void *data, const char *key, sentry_value_t value)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->contexts)) {
        d->contexts = sentry_value_new_object();
    }
    sentry_value_incref(value);
    sentry_value_set_by_key(d->contexts, key, value);
    d->was_called = true;
}

static void
observe_remove_context(void *data, const char *key)
{
    test_observer_data_t *d = (test_observer_data_t *)data;
    if (sentry_value_is_null(d->contexts)) {
        d->contexts = sentry_value_new_object();
    }
    sentry_value_set_by_key(
        d->contexts, key, sentry_value_new_string("(removed)"));
    d->was_called = true;
}

SENTRY_TEST(scope_observer_clear)
{
    sentry_scope_t *scope = sentry_scope_new();

    test_observer_data_t d = { .tags = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->clear = observe_clear;
    observer->set_tag = observe_set_tag;

    TEST_CHECK(sentry__scope_add_observer(scope, observer));

    sentry_scope_set_tag(scope, "before", "clear");
    TEST_CHECK(d.was_called);

    sentry_scope_clear(scope);
    TEST_CHECK(d.was_cleared);
    TEST_CHECK(sentry__scope_has_observers(scope));
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 0);

    d.was_called = false;
    sentry_scope_set_tag(scope, "after", "clear");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.tags, "after")),
        "clear");

    sentry_value_decref(d.tags);
    sentry_scope_free(scope);

    test_observer_data_t observer_data = { .tags = sentry_value_new_null() };
    scope = sentry_scope_new();
    clear_observer_data_t clear_data
        = { .scope = scope, .data = &observer_data };
    observer = sentry__scope_observer_new();
    observer->data = &clear_data;
    observer->clear = observe_clear_wrapped;
    observer->set_tag = observe_set_tag_clear_scope;

    TEST_CHECK(sentry__scope_add_observer(scope, observer));

    sentry_scope_set_tag(scope, "during", "notify");
    TEST_CHECK(observer_data.was_called);
    TEST_CHECK(observer_data.was_cleared);
    TEST_CHECK(sentry__scope_has_observers(scope));
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 0);

    sentry_value_decref(observer_data.tags);
    sentry_scope_free(scope);
}

SENTRY_TEST(scope_observer_null)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    SENTRY_WITH_SCOPE_MUT (scope) {
        size_t initial_count = scope->num_observers;
        sentry_scope_observer_t **initial_observers = scope->observers;

        TEST_CHECK(!sentry__scope_add_observer(scope, NULL));
        TEST_CHECK_INT_EQUAL(scope->num_observers, initial_count);
        TEST_CHECK(scope->observers == initial_observers);

        sentry__scope_remove_observer(scope, NULL);
        TEST_CHECK_INT_EQUAL(scope->num_observers, initial_count);
        TEST_CHECK(scope->observers == initial_observers);
    }

    test_observer_data_t d = { .tags = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_tag = observe_set_tag;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_tag("my-tag", "my-value");
    TEST_CHECK(d.was_called);

    d.was_called = false;
    sentry_remove_tag("my-tag");
    TEST_CHECK(!d.was_called);

    sentry_value_decref(d.tags);

    sentry_close();
}

SENTRY_TEST(scope_observer_multiple)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d1 = { .tags = sentry_value_new_null() };
    test_observer_data_t d2 = { .tags = sentry_value_new_null() };
    sentry_scope_observer_t *observer1 = sentry__scope_observer_new();
    observer1->data = &d1;
    observer1->set_tag = observe_set_tag;

    sentry_scope_observer_t *observer2 = sentry__scope_observer_new();
    observer2->data = &d2;
    observer2->set_tag = observe_set_tag;

    size_t initial_count = 0;
    SENTRY_WITH_SCOPE_MUT (scope) {
        initial_count = scope->num_observers;
        TEST_CHECK(sentry__scope_add_observer(scope, observer1));
        TEST_CHECK(sentry__scope_add_observer(scope, observer2));
    }

    sentry_set_tag("multi", "test");
    TEST_CHECK(d1.was_called);
    TEST_CHECK(d2.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d1.tags, "multi")),
        "test");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d2.tags, "multi")),
        "test");

    d1.was_called = false;
    d2.was_called = false;
    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_remove_observer(scope, observer2);
        TEST_CHECK_INT_EQUAL(scope->num_observers, initial_count + 1);
        TEST_CHECK(scope->observers != NULL);
    }

    sentry_set_tag("multi", "again");
    TEST_CHECK(d1.was_called);
    TEST_CHECK(!d2.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d1.tags, "multi")),
        "again");

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_remove_observer(scope, observer1);
        TEST_CHECK_INT_EQUAL(scope->num_observers, initial_count);
        TEST_CHECK((scope->observers == NULL) == (initial_count == 0));
    }

    sentry_value_decref(d1.tags);
    sentry_value_decref(d2.tags);
    sentry_close();
}

SENTRY_TEST(scope_observer_mutate)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d1 = { .tags = sentry_value_new_null() };
    test_observer_data_t d2 = { .tags = sentry_value_new_null() };
    test_observer_data_t d3 = { .tags = sentry_value_new_null() };
    reentrant_observer_data_t reentrant
        = { .self_data = &d1, .nested_data = &d2 };

    sentry_scope_observer_t *observer1 = sentry__scope_observer_new();
    reentrant.self = observer1;
    observer1->data = &reentrant;
    observer1->set_tag = observe_set_tag_remove_self_and_add;

    sentry_scope_observer_t *observer2 = sentry__scope_observer_new();
    observer2->data = &d2;
    observer2->set_tag = observe_set_tag;
    observer2->set_extra = observe_set_extra;

    sentry_scope_observer_t *observer3 = sentry__scope_observer_new();
    reentrant.added = observer3;
    observer3->data = &d3;
    observer3->set_tag = observe_set_tag;

    size_t initial_count;
    SENTRY_WITH_SCOPE_MUT (scope) {
        initial_count = scope->num_observers;
        TEST_CHECK(sentry__scope_add_observer(scope, observer1));
        TEST_CHECK(sentry__scope_add_observer(scope, observer2));
    }

    sentry_set_tag("reentrant", "first");
    TEST_CHECK(d1.was_called);
    TEST_CHECK(d2.was_called);
    TEST_CHECK(!d3.was_called);

    d1.was_called = false;
    d2.was_called = false;
    sentry_set_tag("reentrant", "second");
    TEST_CHECK(!d1.was_called);
    TEST_CHECK(d2.was_called);
    TEST_CHECK(d3.was_called);

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_remove_observer(scope, observer2);
        sentry__scope_remove_observer(scope, observer3);
    }

    test_observer_data_t d4 = { .tags = sentry_value_new_null() };
    reentrant_observer_data_t self_remove = { .self_data = &d4 };
    sentry_scope_observer_t *observer4 = sentry__scope_observer_new();
    self_remove.self = observer4;
    observer4->data = &self_remove;
    observer4->set_tag = observe_set_tag_remove_self;

    SENTRY_WITH_SCOPE_MUT (scope) {
        TEST_CHECK(sentry__scope_add_observer(scope, observer4));
        TEST_CHECK_INT_EQUAL(scope->num_observers, initial_count + 1);
    }

    sentry_set_tag("self", "remove");
    TEST_CHECK(d4.was_called);
    SENTRY_WITH_SCOPE_MUT (scope) {
        TEST_CHECK_INT_EQUAL(scope->num_observers, initial_count);
        TEST_CHECK((scope->observers == NULL) == (initial_count == 0));
    }

    sentry_value_decref(d1.tags);
    sentry_value_decref(d2.tags);
    sentry_value_decref(d3.tags);
    sentry_value_decref(d4.tags);
    sentry_close();
}

SENTRY_TEST(scope_observer_deferred_flush)
{
    SENTRY_TEST_OPTIONS_NEW(options);

    deferred_flush_observer_data_t observer_data = { 0 };
    sentry_backend_t *backend = SENTRY_MAKE(sentry_backend_t);
    TEST_ASSERT(!!backend);
    backend->data = &observer_data;
    sentry_options_set_backend(options, backend);

    sentry_init(options);

    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &observer_data;
    observer->set_tag = observe_set_tag_mutate_nested_scope;
    observer->flush = deferred_flush_scope;

    SENTRY_WITH_SCOPE_MUT (scope) {
        TEST_CHECK(sentry__scope_add_observer(scope, observer));
    }

    observer_data.total_flush_count = 0;
    sentry_set_tag("outer", "value");

    TEST_CHECK(observer_data.was_called);
    TEST_CHECK_INT_EQUAL(observer_data.nested_flush_count, 0);
    TEST_CHECK_INT_EQUAL(observer_data.total_flush_count, 1);

    observer_data.total_flush_count = 0;
    observer_data.nested_flush_count = 0;
    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(sentry_scope_begin_write(scope) == 0);
    sentry_scope_set_tag(scope, "batched", "value");
    TEST_CHECK_INT_EQUAL(observer_data.nested_flush_count, 0);
    TEST_CHECK_INT_EQUAL(observer_data.total_flush_count, 0);
    TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
    sentry_scope_end_read(scope);
    TEST_CHECK_INT_EQUAL(observer_data.total_flush_count, 0);
    sentry_scope_end_write(scope);
    TEST_CHECK_INT_EQUAL(observer_data.total_flush_count, 1);
    TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
    sentry_scope_end_read(scope);
    TEST_CHECK_INT_EQUAL(observer_data.total_flush_count, 1);
    sentry_scope_release(scope);

    sentry_close();
}

SENTRY_TEST(scope_observer_release)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { 0 };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_release = observe_set_release;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_release("my-release");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(d.release), "my-release");

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_value_t release = sentry__scope_ref_release(scope);
        sentry_scope_set_release_n(
            scope, "next-release", sizeof("next-release") - 1);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(release), "my-release");
        sentry_value_decref(release);
    }
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(d.release), "next-release");

    sentry_value_decref(d.release);
    sentry_close();
}

SENTRY_TEST(scope_observer_environment)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { 0 };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_environment = observe_set_environment;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_environment("my-env");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(d.environment), "my-env");

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_value_t environment = sentry__scope_ref_environment(scope);
        sentry_scope_set_environment_n(
            scope, "next-env", sizeof("next-env") - 1);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(environment), "my-env");
        sentry_value_decref(environment);
    }
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(d.environment), "next-env");

    sentry_value_decref(d.environment);
    sentry_close();
}

SENTRY_TEST(scope_observer_transaction)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { 0 };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_transaction = observe_set_transaction;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_transaction("my-transaction");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(d.transaction), "my-transaction");

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_value_t transaction = sentry__scope_ref_transaction(scope);
        sentry_scope_set_transaction_n(
            scope, "next-transaction", sizeof("next-transaction") - 1);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(transaction), "my-transaction");
        sentry_value_decref(transaction);
    }
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(d.transaction), "next-transaction");

    sentry_value_decref(d.transaction);
    sentry_close();
}

SENTRY_TEST(scope_observer_fingerprint)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { 0 };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_fingerprint = observe_set_fingerprint;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_fingerprint("my-fingerprint", NULL);
    TEST_CHECK(d.was_called);
    TEST_CHECK(!sentry_value_is_null(d.fingerprint));
    TEST_CHECK_JSON_VALUE(d.fingerprint, "[\"my-fingerprint\"]");

    d.was_called = false;
    sentry_remove_fingerprint();
    TEST_CHECK(d.was_called);
    TEST_CHECK(sentry_value_is_null(d.fingerprint));

    sentry_value_t fingerprints = sentry_value_new_list();
    sentry_value_append(fingerprints, sentry_value_new_string("scope-fp-1"));
    sentry_value_append(fingerprints, sentry_value_new_string("scope-fp-2"));
    d.was_called = false;
    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_scope_set_fingerprints(scope, fingerprints);
    }
    TEST_CHECK(d.was_called);
    TEST_CHECK_JSON_VALUE(d.fingerprint, "[\"scope-fp-1\",\"scope-fp-2\"]");

    sentry_value_decref(d.fingerprint);
    sentry_close();
}

SENTRY_TEST(scope_observer_level)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { 0 };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_level = observe_set_level;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_level(SENTRY_LEVEL_WARNING);
    TEST_CHECK(d.was_called);
    TEST_CHECK(d.level == SENTRY_LEVEL_WARNING);

    sentry_close();
}

SENTRY_TEST(scope_observer_user)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { 0 };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_user = observe_set_user;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_value_t user = sentry_value_new_object();
    sentry_value_set_by_key(user, "id", sentry_value_new_string("user123"));
    sentry_set_user(user);
    TEST_CHECK(d.was_called);
    TEST_CHECK(!sentry_value_is_null(d.user));
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.user, "id")),
        "user123");

    d.was_called = false;
    sentry_remove_user();
    TEST_CHECK(d.was_called);
    TEST_CHECK_JSON_VALUE(d.user, "{}");

    sentry_value_decref(d.user);
    sentry_close();
}

SENTRY_TEST(scope_observer_breadcrumbs)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_max_breadcrumbs(options, 1);
    sentry_init(options);

    test_observer_data_t d = { .breadcrumbs = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->add_breadcrumb = observe_add_breadcrumb;

    SENTRY_WITH_SCOPE_MUT (scope) {
        d.scope = scope;
        sentry__scope_add_observer(scope, observer);
    }

    sentry_add_breadcrumb(
        sentry_value_new_breadcrumb(NULL, "first breadcrumb"));
    TEST_CHECK(d.was_called);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.breadcrumbs), 2);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(d.breadcrumbs, 0), "message")),
        "replacement");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(d.breadcrumbs, 1), "message")),
        "first breadcrumb");

    sentry_add_breadcrumb(
        sentry_value_new_breadcrumb("warning", "second breadcrumb"));
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.breadcrumbs), 3);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(d.breadcrumbs, 2), "message")),
        "second breadcrumb");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(d.breadcrumbs, 2), "type")),
        "warning");

    sentry_value_decref(d.breadcrumbs);
    sentry_close();
}

SENTRY_TEST(scope_observer_tags)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { .tags = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_tag = observe_set_tag;
    observer->remove_tag = observe_remove_tag;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_set_tag("my-tag", "my-value");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.tags, "my-tag")),
        "my-value");
    TEST_CHECK_INT_EQUAL(
        sentry_value_get_length(sentry_value_get_by_key(d.tags, "my-tag")), 8);

    char tag_key[] = { 'n', '-', 't', 'a', 'g', 'X' };
    char tag_value[] = { 'n', '-', 'v', 'a', 'l', 'u', 'e', 'X' };
    d.was_called = false;
    sentry_set_tag_n(tag_key, 5, tag_value, 7);
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.tags, "n-tag")),
        "n-value");

    d.was_called = false;
    sentry_remove_tag("my-tag");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.tags, "my-tag")),
        "(removed)");

    d.was_called = false;
    sentry_remove_tag_n(tag_key, 5);
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.tags, "n-tag")),
        "(removed)");

    sentry_value_decref(d.tags);
    sentry_close();
}

SENTRY_TEST(scope_tags_flush)
{
    SENTRY_TEST_OPTIONS_NEW(options);

    deferred_flush_observer_data_t flush_data = { 0 };
    sentry_backend_t *backend = SENTRY_MAKE(sentry_backend_t);
    TEST_ASSERT(!!backend);
    backend->data = &flush_data;
    sentry_options_set_backend(options, backend);
    sentry_init(options);

    test_observer_data_t observer_data = { .tags = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &observer_data;
    observer->set_tag = observe_set_tag;
    sentry_scope_observer_t *flush_observer = sentry__scope_observer_new();
    flush_observer->data = &flush_data;
    flush_observer->flush = deferred_flush_scope;
    SENTRY_WITH_SCOPE_MUT (scope) {
        TEST_CHECK(sentry__scope_add_observer(scope, observer));
        TEST_CHECK(sentry__scope_add_observer(scope, flush_observer));
    }

    flush_data.total_flush_count = 0;
    sentry_value_t tags = sentry_value_new_object();
    sentry_value_set_by_key(tags, "one", sentry_value_new_string("1"));
    sentry_value_set_by_key(tags, "two", sentry_value_new_string("2"));
    sentry_value_set_by_key(tags, "three", sentry_value_new_string("3"));
    sentry_set_tags(tags);

    TEST_CHECK_INT_EQUAL(observer_data.set_tag_count, 3);
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 1);

    sentry_scope_t *local_scope = sentry_scope_new();
    sentry_value_t local_tags = sentry_value_new_object();
    sentry_value_set_by_key(
        local_tags, "local", sentry_value_new_string("value"));
    sentry_scope_set_tags(local_scope, local_tags);
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 1);
    sentry_scope_free(local_scope);

    sentry_set_tags(sentry_value_new_object());
    sentry_set_tags(sentry_value_new_list());
    TEST_CHECK_INT_EQUAL(observer_data.set_tag_count, 3);
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 1);

    sentry_set_tag("singular", "value");
    TEST_CHECK_INT_EQUAL(observer_data.set_tag_count, 4);
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 2);

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry_scope_set_tag(scope, "batch", "one");
        sentry_scope_set_tag(scope, "another", "two");
        TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 2);
    }
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 3);

    SENTRY_WITH_SCOPE_MUT (scope) {
        (void)sentry__scope_get_level(scope);
    }
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 3);

    sentry_scope_t *scope = sentry_scope_acquire();
    sentry_scope_set_tag(scope, "direct", "value");
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 3);
    sentry_scope_release(scope);
    TEST_CHECK_INT_EQUAL(flush_data.total_flush_count, 4);

    sentry_value_decref(observer_data.tags);
    sentry_close();
}

SENTRY_TEST(scope_observer_extras)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { .extras = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_extra = observe_set_extra;
    observer->remove_extra = observe_remove_extra;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_value_t val = sentry_value_new_string("extra-value");
    sentry_set_extra("my-extra", val);
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.extras, "my-extra")),
        "extra-value");

    char extra_key[] = { 'n', '-', 'e', 'x', 't', 'r', 'a', 'X' };
    d.was_called = false;
    sentry_set_extra_n(extra_key, 7, sentry_value_new_string("extra-n"));
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.extras, "n-extra")),
        "extra-n");

    d.was_called = false;
    sentry_remove_extra("my-extra");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.extras, "my-extra")),
        "(removed)");

    d.was_called = false;
    sentry_remove_extra_n(extra_key, 7);
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(d.extras, "n-extra")),
        "(removed)");

    sentry_value_decref(d.extras);
    sentry_close();
}

SENTRY_TEST(scope_observer_contexts)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { .contexts = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->set_context = observe_set_context;
    observer->remove_context = observe_remove_context;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_value_t ctx = sentry_value_new_object();
    sentry_value_set_by_key(ctx, "type", sentry_value_new_string("device"));
    sentry_set_context("my-context", ctx);
    TEST_CHECK(d.was_called);
    sentry_value_t received = sentry_value_get_by_key(d.contexts, "my-context");
    TEST_CHECK(!sentry_value_is_null(received));
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(received, "type")),
        "device");

    char context_key[] = { 'n', '-', 'c', 'o', 'n', 't', 'e', 'x', 't', 'X' };
    sentry_value_t ctx_n = sentry_value_new_object();
    sentry_value_set_by_key(ctx_n, "type", sentry_value_new_string("runtime"));
    d.was_called = false;
    sentry_set_context_n(context_key, 9, ctx_n);
    TEST_CHECK(d.was_called);
    received = sentry_value_get_by_key(d.contexts, "n-context");
    TEST_CHECK(!sentry_value_is_null(received));
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(received, "type")),
        "runtime");

    sentry_value_t update = sentry_value_new_object();
    sentry_value_set_by_key(update, "version", sentry_value_new_string("1.0"));
    d.was_called = false;
    sentry_update_context("my-context", update);
    TEST_CHECK(d.was_called);
    received = sentry_value_get_by_key(d.contexts, "my-context");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(received, "type")),
        "device");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(received, "version")),
        "1.0");

    d.was_called = false;
    sentry_remove_context("my-context");
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                d.contexts, "my-context")),
        "(removed)");

    d.was_called = false;
    sentry_remove_context_n(context_key, 9);
    TEST_CHECK(d.was_called);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                d.contexts, "n-context")),
        "(removed)");

    sentry_value_decref(d.contexts);
    sentry_close();
}

SENTRY_TEST(scope_observer_attachments)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    test_observer_data_t d = { .attachments = sentry_value_new_null() };
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    observer->data = &d;
    observer->add_attachment = observe_add_attachment;
    observer->remove_attachment = observe_remove_attachment;

    SENTRY_WITH_SCOPE_MUT (scope) {
        sentry__scope_add_observer(scope, observer);
    }

    sentry_uuid_t attachment = sentry_attach_bytes("buf", 3, "test.txt");
    TEST_CHECK(d.was_called);
    TEST_CHECK(!sentry_uuid_is_nil(&attachment));
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 1);
    sentry_value_t added = sentry_value_get_by_index(d.attachments, 0);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(added, "buf")), "buf");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(added, "filename")),
        "test.txt");

    d.was_called = false;
    sentry_remove_attachment(attachment);
    TEST_CHECK(d.was_called);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 2);
    sentry_value_t removed = sentry_value_get_by_index(d.attachments, 1);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(removed, "filename")),
        "test.txt");
    TEST_CHECK(
        sentry_value_is_true(sentry_value_get_by_key(removed, "removed")));

    attachment = sentry_attach_file("test.txt");
    TEST_CHECK(d.was_called);
    TEST_CHECK(!sentry_uuid_is_nil(&attachment));
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 3);

    d.was_called = false;
    sentry_uuid_t duplicate = sentry_attach_file("test.txt");
    TEST_CHECK_UUID_EQUAL(duplicate, attachment);
    TEST_CHECK(!d.was_called);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 3);

    d.was_called = false;
    sentry_remove_attachment(attachment);
    TEST_CHECK(d.was_called);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 4);

    d.was_called = false;
    sentry_remove_attachment(duplicate);
    TEST_CHECK(!d.was_called);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 4);

    sentry_uuid_t clear_one = sentry_attach_bytes("one", 3, "clear-one.txt");
    TEST_CHECK(!sentry_uuid_is_nil(&clear_one));
    sentry_uuid_t clear_two = sentry_attach_bytes("two", 3, "clear-two.txt");
    TEST_CHECK(!sentry_uuid_is_nil(&clear_two));
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 6);

    d.was_called = false;
    sentry_clear_attachments();
    TEST_CHECK(d.was_called);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(d.attachments), 8);
    removed = sentry_value_get_by_index(d.attachments, 6);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(removed, "filename")),
        "clear-one.txt");
    TEST_CHECK(
        sentry_value_is_true(sentry_value_get_by_key(removed, "removed")));
    removed = sentry_value_get_by_index(d.attachments, 7);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(removed, "filename")),
        "clear-two.txt");
    TEST_CHECK(
        sentry_value_is_true(sentry_value_get_by_key(removed, "removed")));

    sentry_value_decref(d.attachments);
    sentry_close();
}

SENTRY_TEST(scope_set_attribute_invalid_decref_value)
{
    // an attribute missing 'value' or 'type' is rejected and decrefed
    sentry_scope_t *scope = sentry_scope_new();

    sentry_value_t no_value = sentry_value_new_object();
    sentry_value_set_by_key(
        no_value, "type", sentry_value_new_string("string"));
    sentry_value_incref(no_value);
    sentry_scope_set_attribute_n(scope, "no_value", 8, no_value);
    TEST_CHECK_INT_EQUAL(sentry_value_refcount(no_value), 1);
    sentry_value_decref(no_value);

    sentry_value_t no_type = sentry_value_new_object();
    sentry_value_set_by_key(no_type, "value", sentry_value_new_string("v"));
    sentry_value_incref(no_type);
    sentry_scope_set_attribute_n(scope, "no_type", 7, no_type);
    TEST_CHECK_INT_EQUAL(sentry_value_refcount(no_type), 1);
    sentry_value_decref(no_type);

    TEST_CHECK_INT_EQUAL(
        scope_value_get_length(sentry__scope_load_attributes, scope), 0);

    sentry_scope_free(scope);
}

SENTRY_TEST(scope_set_attribute_null_key_decref_value)
{
    // an attribute set under a NULL key is rejected and decrefed
    sentry_scope_t *scope = sentry_scope_new();

    sentry_value_t v
        = sentry_value_new_attribute(sentry_value_new_int32(1), NULL);
    sentry_value_incref(v);
    sentry_scope_set_attribute(scope, NULL, v);
    TEST_CHECK_INT_EQUAL(sentry_value_refcount(v), 1);
    sentry_value_decref(v);

    TEST_CHECK_INT_EQUAL(
        scope_value_get_length(sentry__scope_load_attributes, scope), 0);

    sentry_scope_free(scope);
}

SENTRY_TEST(scope_ownership)
{
    // `sentry_local_scope_new` makes a one-shot scope, `sentry_scope_new` does
    // not.
    sentry_scope_t *local_scope = sentry_local_scope_new();
    TEST_CHECK(sentry__scope_is_one_shot(local_scope));
    sentry_scope_free(local_scope);

    sentry_scope_t *user_scope = sentry_scope_new();
    TEST_CHECK(!sentry__scope_is_one_shot(user_scope));
    sentry_scope_t *retained_scope = sentry__scope_incref(user_scope);
    sentry_scope_free(user_scope);
    sentry_scope_set_tag(retained_scope, "retained", "true");
    sentry_value_t retained_tag = scope_value_get_by_key(
        sentry__scope_load_tags, retained_scope, "retained");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(retained_tag), "true");
    sentry_value_decref(retained_tag);
    sentry__scope_decref(retained_scope);
}

static size_t
scope_breadcrumb_count(const sentry_scope_t *scope)
{
    sentry_value_t breadcrumbs = sentry__scope_breadcrumbs_to_list(scope);
    size_t count = sentry_value_get_length(breadcrumbs);
    sentry_value_decref(breadcrumbs);
    return count;
}

SENTRY_TEST(scope_clone_independence)
{
    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_tag(scope, "shared", "original");
    sentry_scope_set_context(
        scope, "device", sentry_value_new_string("original"));
    sentry_scope_set_level(scope, SENTRY_LEVEL_WARNING);
    sentry_scope_add_breadcrumb(
        scope, sentry_value_new_breadcrumb(NULL, "first"));

    sentry_scope_t *clone = sentry_scope_clone(scope);

    // A clone is reusable, never one-shot.
    TEST_CHECK(!sentry__scope_is_one_shot(clone));

    // The clone carries over the source's data.
    sentry_value_t clone_tag
        = scope_value_get_by_key(sentry__scope_load_tags, clone, "shared");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(clone_tag), "original");
    sentry_value_decref(clone_tag);
    TEST_CHECK(sentry__scope_get_level(clone) == SENTRY_LEVEL_WARNING);
    TEST_CHECK_INT_EQUAL(scope_breadcrumb_count(clone), 1);

    // Mutating the clone does not affect the source, and vice versa.
    sentry_scope_set_tag(clone, "shared", "changed");
    sentry_scope_set_tag(clone, "clone_only", "yes");
    sentry_scope_add_breadcrumb(
        clone, sentry_value_new_breadcrumb(NULL, "second"));

    sentry_value_t scope_tag
        = scope_value_get_by_key(sentry__scope_load_tags, scope, "shared");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(scope_tag), "original");
    sentry_value_decref(scope_tag);
    sentry_value_t clone_only
        = scope_value_get_by_key(sentry__scope_load_tags, scope, "clone_only");
    TEST_CHECK(sentry_value_is_null(clone_only));
    sentry_value_decref(clone_only);
    TEST_CHECK_INT_EQUAL(scope_breadcrumb_count(scope), 1);
    TEST_CHECK_INT_EQUAL(scope_breadcrumb_count(clone), 2);

    sentry_scope_free(clone);
    sentry_scope_free(scope);
}

SENTRY_TEST(scope_clone_preserves_data)
{
    sentry_scope_t *scope = sentry_scope_new();

    sentry_scope_set_tag(scope, "tag_key", "tag_value");
    sentry_scope_set_context(scope, "device", sentry_value_new_string("Xbox"));
    sentry_scope_set_user(
        scope, sentry_value_new_user("id-1", "alice", NULL, NULL));
    sentry_scope_set_extra(
        scope, "extra_key", sentry_value_new_string("extra_value"));
    sentry_scope_set_fingerprint(scope, "fp1", "fp2", NULL);
    sentry_scope_set_level(scope, SENTRY_LEVEL_WARNING);
    sentry_scope_set_attribute(scope, "attr_key",
        sentry_value_new_attribute(
            sentry_value_new_string("attr_value"), NULL));
    sentry_scope_add_breadcrumb(
        scope, sentry_value_new_breadcrumb(NULL, "crumb"));
    sentry_value_t attachment
        = sentry_attachment_from_bytes("payload", 7, "file.bin");
    sentry_uuid_t attachment_id
        = sentry_scope_add_attachment(scope, attachment);
    TEST_CHECK(!sentry_uuid_is_nil(&attachment_id));

    sentry_scope_t *clone = sentry_scope_clone(scope);
    sentry_scope_remove_attachment(scope, attachment_id);

    sentry_value_t clone_tag
        = scope_value_get_by_key(sentry__scope_load_tags, clone, "tag_key");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(clone_tag), "tag_value");
    sentry_value_decref(clone_tag);
    sentry_value_t clone_context
        = scope_value_get_by_key(sentry__scope_load_contexts, clone, "device");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(clone_context), "Xbox");
    sentry_value_decref(clone_context);
    sentry_value_t clone_user = sentry__scope_ref_user(clone);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(clone_user, "username")),
        "alice");
    sentry_value_decref(clone_user);
    sentry_value_t clone_extra
        = scope_value_get_by_key(sentry__scope_load_extra, clone, "extra_key");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(clone_extra), "extra_value");
    sentry_value_decref(clone_extra);
    sentry_value_t clone_fingerprint = sentry__scope_ref_fingerprint(clone);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(clone_fingerprint), 2);
    sentry_value_decref(clone_fingerprint);
    TEST_CHECK(sentry__scope_get_level(clone) == SENTRY_LEVEL_WARNING);
    sentry_value_t clone_attribute = scope_value_get_by_key(
        sentry__scope_load_attributes, clone, "attr_key");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                clone_attribute, "value")),
        "attr_value");
    sentry_value_decref(clone_attribute);
    TEST_CHECK_INT_EQUAL(scope_breadcrumb_count(clone), 1);

    // Attachments are deep-copied into an independent list.
    sentry_value_t clone_attachments = sentry__scope_load_attachments(clone);
    sentry_value_t scope_attachments = sentry__scope_load_attachments(scope);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(clone_attachments), 1);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(scope_attachments), 0);
    TEST_CHECK(clone_attachments._bits != scope_attachments._bits);
    sentry_value_t clone_attachment
        = sentry_value_get_by_index(clone_attachments, 0);
    TEST_CHECK(sentry_value_is_frozen(clone_attachment));
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(clone_attachment), "file.bin");
    TEST_CHECK_INT_EQUAL(sentry__attachment_get_size(clone_attachment), 7);
    sentry_value_decref(scope_attachments);
    sentry_value_decref(clone_attachments);

    sentry_scope_free(clone);
    sentry_scope_free(scope);
}

SENTRY_TEST(scope_attachments)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_add_attachment(options, "configured.txt");
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);

    sentry_scope_t *scope = sentry_scope_new();
    sentry_uuid_t first_id = sentry_scope_add_attachment(
        scope, sentry_attachment_from_bytes("first", 5, "first.txt"));
    sentry_uuid_t second_id = sentry_scope_add_attachment(
        scope, sentry_attachment_from_bytes("second", 6, "second.txt"));
    TEST_CHECK(!sentry_uuid_is_nil(&first_id));
    TEST_CHECK(!sentry_uuid_is_nil(&second_id));

    sentry_value_t snapshot = sentry__scope_load_attachments(scope);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(snapshot), 3);
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(snapshot, 0)),
        "first.txt");
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(snapshot, 1)),
        "second.txt");
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(snapshot, 2)),
        "configured.txt");

    sentry_uuid_t third_id = sentry_scope_add_attachment(
        scope, sentry_attachment_from_bytes("third", 5, "third.txt"));
    TEST_CHECK(!sentry_uuid_is_nil(&third_id));

    sentry_value_t current = sentry__scope_load_attachments(scope);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(current), 4);
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(current, 2)),
        "third.txt");
    sentry_value_decref(current);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(snapshot), 3);

    sentry_scope_remove_attachment(scope, first_id);

    current = sentry__scope_load_attachments(scope);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(current), 3);
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(current, 0)),
        "second.txt");
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(current, 1)),
        "third.txt");
    sentry_value_decref(current);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(snapshot), 3);
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(snapshot, 0)),
        "first.txt");

    sentry_scope_clear(scope);
    current = sentry__scope_load_attachments(scope);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(current), 1);
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(current, 0)),
        "configured.txt");
    sentry_value_decref(current);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(snapshot), 3);
    TEST_CHECK_STRING_EQUAL(
        sentry__attachment_get_filename(sentry_value_get_by_index(snapshot, 1)),
        "second.txt");

    sentry_value_decref(snapshot);
    sentry_scope_free(scope);
    sentry_close();
}

SENTRY_TEST(scope_clone_shares_span)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_init(options);

    sentry_transaction_context_t *tx_ctx
        = sentry_transaction_context_new("txn", NULL);
    sentry_transaction_t *tx
        = sentry_transaction_start(tx_ctx, sentry_value_new_null());
    sentry_set_transaction_object(tx);

    // Clone the scope while a transaction is active on it.
    sentry_scope_t *clone = NULL;
    sentry_transaction_t *scope_txn = NULL;
    SENTRY_WITH_SCOPE (scope) {
        scope_txn = sentry__scope_ref_transaction_object(scope);
        clone = sentry_scope_clone(scope);
    }

    // The active transaction is shared by reference, not dropped or duplicated.
    TEST_CHECK(scope_txn != NULL);
    sentry_transaction_t *clone_txn
        = sentry__scope_ref_transaction_object(clone);
    TEST_CHECK(clone_txn == scope_txn);
    sentry__transaction_decref(clone_txn);
    sentry__transaction_decref(scope_txn);

    // The shared reference keeps the transaction alive for the original: the
    // clone can be freed and the transaction still finished safely.
    sentry_scope_free(clone);
    sentry_transaction_finish(tx);

    sentry_close();
}

SENTRY_TEST(scope_restore_trace)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_init(options);

    sentry_scope_t *scope = sentry_scope_new();
    sentry_transaction_context_t *tx_ctx
        = sentry_transaction_context_new("txn", NULL);
    sentry_transaction_t *tx
        = sentry_transaction_start(tx_ctx, sentry_value_new_null());
    sentry_span_t *span = sentry_transaction_start_child(tx, "op", NULL);

    sentry__scope_set_transaction_object(scope, tx);
    TEST_CHECK(!sentry__scope_restore_span(scope, span));

    sentry_span_t *scope_span = sentry__scope_ref_span(scope);
    TEST_CHECK(scope_span == NULL);
    sentry__span_decref(scope_span);
    sentry_transaction_t *scope_tx
        = sentry__scope_ref_transaction_object(scope);
    TEST_CHECK(scope_tx == tx);
    sentry__transaction_decref(scope_tx);

    sentry_scope_free(scope);
    sentry__span_decref(span);
    sentry__transaction_decref(tx);

    scope = sentry_scope_new();
    tx_ctx = sentry_transaction_context_new("txn", NULL);
    tx = sentry_transaction_start(tx_ctx, sentry_value_new_null());
    span = sentry_transaction_start_child(tx, "op", NULL);

    sentry__scope_set_span(scope, span);
    TEST_CHECK(!sentry__scope_restore_transaction_object(scope, tx));

    scope_tx = sentry__scope_ref_transaction_object(scope);
    TEST_CHECK(scope_tx == NULL);
    sentry__transaction_decref(scope_tx);
    scope_span = sentry__scope_ref_span(scope);
    TEST_CHECK(scope_span == span);
    sentry__span_decref(scope_span);

    sentry_scope_free(scope);
    sentry__span_decref(span);
    sentry__transaction_decref(tx);

    sentry_close();
}

SENTRY_TEST(scope_clear)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_init(options);

    sentry_scope_t *scope = sentry_scope_new();

    // Clearing a scope must keep trace propagation data intact, including the
    // dynamic sampling context.
    sentry__scope_set_propagation_context(
        scope, "marker", sentry_value_new_string("keep"));
    sentry_value_t dsc = sentry_value_new_object();
    sentry_value_set_by_key(dsc, "marker", sentry_value_new_string("keep"));
    sentry__scope_freeze_dsc(scope, dsc);
    sentry_value_decref(dsc);

    sentry_scope_set_tag(scope, "tag", "value");
    sentry_scope_set_extra(scope, "extra", sentry_value_new_string("value"));
    sentry_scope_set_context(scope, "ctx", sentry_value_new_object());
    sentry_value_t user = sentry_value_new_object();
    sentry_value_set_by_key(user, "id", sentry_value_new_string("42"));
    sentry_scope_set_user(scope, user);
    sentry_scope_set_level(scope, SENTRY_LEVEL_DEBUG);
    sentry_value_t fingerprints = sentry_value_new_list();
    sentry_value_append(fingerprints, sentry_value_new_string("fp"));
    sentry_scope_set_fingerprints(scope, fingerprints);
    sentry_scope_set_attribute(scope, "attr",
        sentry_value_new_attribute(sentry_value_new_string("value"), NULL));
    sentry_scope_add_breadcrumb(
        scope, sentry_value_new_breadcrumb(NULL, "crumb"));

    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 1);
    TEST_CHECK(
        scope_value_get_length(sentry__scope_load_attributes, scope) == 1);
    sentry_value_t scope_user = sentry__scope_ref_user(scope);
    TEST_CHECK(!sentry_value_is_null(scope_user));
    sentry_value_decref(scope_user);

    sentry_scope_clear(scope);

    // Everything is reset to the state of a fresh scope.
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 0);
    TEST_CHECK(scope_value_get_length(sentry__scope_load_extra, scope) == 0);
    sentry_value_t contexts = sentry__scope_load_contexts(scope);
    TEST_CHECK(sentry_value_is_null(sentry_value_get_by_key(contexts, "ctx")));
    TEST_CHECK(!sentry_value_is_null(sentry_value_get_by_key(contexts, "os")));
    sentry_value_decref(contexts);
    TEST_CHECK(
        scope_value_get_length(sentry__scope_load_attributes, scope) == 0);
    scope_user = sentry__scope_ref_user(scope);
    TEST_CHECK(sentry_value_is_null(scope_user));
    sentry_value_decref(scope_user);

    sentry_value_t scope_fingerprint = sentry__scope_ref_fingerprint(scope);
    TEST_CHECK(sentry_value_is_null(scope_fingerprint));
    sentry_value_decref(scope_fingerprint);
    TEST_CHECK_INT_EQUAL(sentry__scope_get_level(scope), SENTRY_LEVEL_ERROR);
    sentry_value_t crumbs = sentry__scope_breadcrumbs_to_list(scope);
    TEST_CHECK(sentry_value_get_length(crumbs) == 0);
    sentry_value_decref(crumbs);

    // ... except the trace, which is preserved.
    sentry_value_t propagation_context
        = sentry__scope_load_propagation_context(scope);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                propagation_context, "marker")),
        "keep");
    sentry_value_decref(propagation_context);
    sentry_value_t scope_dsc = sentry__scope_load_dsc(scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(scope_dsc, "marker")),
        "keep");
    sentry_value_decref(scope_dsc);

    // The cleared scope is still usable.
    sentry_scope_set_tag(scope, "after", "clear");
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, scope) == 1);

    sentry_scope_free(scope);
    sentry_close();
}

static void
send_envelope_count(sentry_envelope_t *envelope, void *data)
{
    uint64_t *called = data;
    *called += 1;
    sentry_envelope_free(envelope);
}

typedef struct {
    sentry_waitable_flag_t mutation_finished;
    sentry_threadid_t thread;
    bool mutation_finished_during_send;
    int spawn_result;
} scope_transport_state_t;

SENTRY_THREAD_FN
mutate_scope_during_send(void *data)
{
    scope_transport_state_t *state = data;
    sentry_set_tag("during_send", "true");
    sentry__waitable_flag_set(&state->mutation_finished);
    return 0;
}

static void
send_envelope_while_mutating_scope(sentry_envelope_t *envelope, void *data)
{
    scope_transport_state_t *state = data;
    state->spawn_result
        = sentry__thread_spawn(&state->thread, mutate_scope_during_send, state);
    if (!state->spawn_result) {
        state->mutation_finished_during_send
            = sentry__waitable_flag_wait(&state->mutation_finished, 1000);
    }

    sentry_envelope_free(envelope);
}

SENTRY_TEST(scope_capture_unlocked)
{
    scope_transport_state_t state = { 0 };
    sentry__waitable_flag_init(&state.mutation_finished);
    sentry__thread_init(&state.thread);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_transport_t *transport
        = sentry_transport_new(send_envelope_while_mutating_scope);
    sentry_transport_set_state(transport, &state);
    sentry_options_set_transport(options, transport);
    sentry_init(options);

    sentry_uuid_t event_id = sentry_capture_event(sentry_value_new_event());
    TEST_CHECK(!sentry_uuid_is_nil(&event_id));
    TEST_ASSERT(state.spawn_result == 0);
    sentry__thread_join(state.thread);
    sentry__thread_free(&state.thread);
    TEST_CHECK(state.mutation_finished_during_send);

    sentry_close();
}

static sentry_value_t
conditionally_discard_event(
    sentry_value_t event, sentry_hint_t *UNUSED(hint), void *data)
{
    if (*(bool *)data) {
        sentry_value_decref(event);
        return sentry_value_new_null();
    }
    return event;
}

SENTRY_TEST(scope_last_event_id)
{
    uint64_t called = 0;
    bool discard = false;
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_options_set_before_send(
        options, conditionally_discard_event, &discard);
    sentry_transport_t *transport = sentry_transport_new(send_envelope_count);
    sentry_transport_set_state(transport, &called);
    sentry_options_set_transport(options, transport);
    sentry_init(options);

    sentry_uuid_t last_event_id = sentry_get_last_event_id();
    TEST_CHECK(sentry_uuid_is_nil(&last_event_id));
    last_event_id = sentry_scope_get_last_event_id(NULL);
    TEST_CHECK(sentry_uuid_is_nil(&last_event_id));

    sentry_uuid_t global_event_id = sentry_capture_event(
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, NULL, "global"));
    TEST_CHECK(!sentry_uuid_is_nil(&global_event_id));
    last_event_id = sentry_get_last_event_id();
    TEST_CHECK_UUID_EQUAL(last_event_id, global_event_id);

    sentry_scope_t *scope = sentry_scope_new();
    last_event_id = sentry_scope_get_last_event_id(scope);
    TEST_CHECK(sentry_uuid_is_nil(&last_event_id));

    sentry_uuid_t scoped_event_id = sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, NULL, "scoped"),
        NULL);
    TEST_CHECK(!sentry_uuid_is_nil(&scoped_event_id));
    last_event_id = sentry_scope_get_last_event_id(scope);
    TEST_CHECK_UUID_EQUAL(last_event_id, scoped_event_id);
    last_event_id = sentry_get_last_event_id();
    TEST_CHECK_UUID_EQUAL(last_event_id, global_event_id);

    sentry_scope_t *clone = sentry_scope_clone(scope);
    last_event_id = sentry_scope_get_last_event_id(clone);
    TEST_CHECK_UUID_EQUAL(last_event_id, scoped_event_id);

    discard = true;
    sentry_uuid_t discarded_event_id = sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, NULL, "discarded"),
        NULL);
    TEST_CHECK(sentry_uuid_is_nil(&discarded_event_id));
    last_event_id = sentry_scope_get_last_event_id(scope);
    TEST_CHECK_UUID_EQUAL(last_event_id, scoped_event_id);

    discarded_event_id = sentry_capture_event(
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, NULL, "discarded"));
    TEST_CHECK(sentry_uuid_is_nil(&discarded_event_id));
    last_event_id = sentry_get_last_event_id();
    TEST_CHECK_UUID_EQUAL(last_event_id, global_event_id);

    sentry_transaction_t *transaction = sentry_transaction_start(
        sentry_transaction_context_new("transaction", NULL),
        sentry_value_new_null());
    sentry_uuid_t transaction_id = sentry_transaction_finish(transaction);
    TEST_CHECK(!sentry_uuid_is_nil(&transaction_id));
    last_event_id = sentry_get_last_event_id();
    TEST_CHECK_UUID_EQUAL(last_event_id, transaction_id);

    sentry_uuid_t feedback_id = sentry_scope_capture_feedback(
        NULL, sentry_value_new_feedback("feedback", NULL, NULL, NULL), NULL);
    TEST_CHECK(!sentry_uuid_is_nil(&feedback_id));
    last_event_id = sentry_get_last_event_id();
    TEST_CHECK_UUID_EQUAL(last_event_id, feedback_id);

    sentry_uuid_t submitted_id = sentry_uuid_new_v4();
    sentry_envelope_t *envelope = sentry__envelope_new(NULL);
    sentry__envelope_add_event(
        envelope, sentry__value_new_event_with_id(&submitted_id), NULL);
    SENTRY_WITH_OPTIONS (current_options) {
        sentry__submit_envelope(
            current_options->transport, envelope, current_options);
    }
    last_event_id = sentry_get_last_event_id();
    TEST_CHECK_UUID_EQUAL(last_event_id, feedback_id);

    sentry_scope_clear(scope);
    last_event_id = sentry_scope_get_last_event_id(scope);
    TEST_CHECK(sentry_uuid_is_nil(&last_event_id));
    last_event_id = sentry_scope_get_last_event_id(clone);
    TEST_CHECK_UUID_EQUAL(last_event_id, scoped_event_id);

    sentry_scope_free(clone);
    sentry_scope_free(scope);
    sentry_close();

    TEST_CHECK_INT_EQUAL(called, 5);
}

SENTRY_TEST(scope_capture_user_owned)
{
    uint64_t called = 0;
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_transport_t *transport = sentry_transport_new(send_envelope_count);
    sentry_transport_set_state(transport, &called);
    sentry_options_set_transport(options, transport);
    sentry_init(options);

    // A user-owned scope survives being captured with, so it can be reused.
    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_tag(scope, "run", "first");

    sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_INFO, "logger", "one"),
        NULL);

    // The scope was applied but not freed, so reading and reusing it is safe
    // (a use-after-free here would trip the sanitizers).
    sentry_value_t tag
        = scope_value_get_by_key(sentry__scope_load_tags, scope, "run");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(tag), "first");
    sentry_value_decref(tag);

    sentry_scope_set_tag(scope, "run", "second");
    sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_INFO, "logger", "two"),
        NULL);

    sentry_scope_free(scope);

    sentry_close();

    TEST_CHECK_INT_EQUAL(called, 2);
}

// Keeps the trace context the scopes produced and drops the event.
static sentry_value_t
keep_trace_context(
    sentry_value_t event, sentry_hint_t *UNUSED(hint), void *data)
{
    sentry_value_t *trace = data;
    sentry_value_decref(*trace);
    *trace = sentry_value_get_by_key(
        sentry_value_get_by_key(event, "contexts"), "trace");
    sentry_value_incref(*trace);
    sentry_value_decref(event);
    return sentry_value_new_null();
}

SENTRY_TEST(scope_bind_transaction_object)
{
    sentry_value_t trace = sentry_value_new_null();

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_options_set_before_send(options, keep_trace_context, &trace);
    sentry_init(options);

    sentry_transaction_t *tx = sentry_transaction_start(
        sentry_transaction_context_new("txn", NULL), sentry_value_new_null());

    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_transaction_object(scope, tx);

    sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, "logger", "boom"),
        NULL);

    TEST_ASSERT(!sentry_value_is_null(trace));
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "span_id")),
        sentry_value_as_string(sentry_value_get_by_key(tx->inner, "span_id")));

    sentry_scope_set_transaction_object(scope, NULL);

    sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, "logger", "boom"),
        NULL);

    // After unbinding, event falls back to the propagation context.
    TEST_ASSERT(!sentry_value_is_null(trace));
    SENTRY_WITH_SCOPE (global_scope) {
        sentry_value_t propagation_trace
            = sentry__scope_load_trace_context(global_scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
            sentry_value_as_string(
                sentry_value_get_by_key(propagation_trace, "trace_id")));
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(trace, "span_id")),
            sentry_value_as_string(
                sentry_value_get_by_key(propagation_trace, "span_id")));
        sentry_value_decref(propagation_trace);
    }

    sentry_value_decref(trace);
    sentry_scope_free(scope);
    sentry_transaction_finish(tx);

    sentry_close();
}

SENTRY_TEST(scope_bind_span)
{
    sentry_value_t trace = sentry_value_new_null();

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_options_set_before_send(options, keep_trace_context, &trace);
    sentry_init(options);

    sentry_transaction_t *tx = sentry_transaction_start(
        sentry_transaction_context_new("txn", NULL), sentry_value_new_null());
    sentry_span_t *span
        = sentry_transaction_start_child(tx, "db.query", "select");
    TEST_ASSERT(!!span);

    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_span(scope, span);

    // Binding a scope of our own leaves the global scope alone.
    SENTRY_WITH_SCOPE (global_scope) {
        sentry_span_t *global_span = sentry__scope_ref_span(global_scope);
        sentry_transaction_t *global_tx
            = sentry__scope_ref_transaction_object(global_scope);
        TEST_CHECK(global_span == NULL);
        TEST_CHECK(global_tx == NULL);
        sentry__span_decref(global_span);
        sentry__transaction_decref(global_tx);
    }

    sentry_scope_capture_event(scope,
        sentry_value_new_message_event(SENTRY_LEVEL_ERROR, "logger", "boom"),
        NULL);

    TEST_ASSERT(!sentry_value_is_null(trace));
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "trace_id")),
        sentry_value_as_string(
            sentry_value_get_by_key(span->inner, "trace_id")));
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(trace, "span_id")),
        sentry_value_as_string(
            sentry_value_get_by_key(span->inner, "span_id")));

    sentry_span_finish(span);

    // TODO: Finishing a span releases the caller's reference and only clears
    // the global scope. A user-owned scope still stamps that finished span onto
    // later events; this acknowledges the current behavior until it changes.
    sentry_span_t *bound_span = sentry__scope_ref_span(scope);
    TEST_CHECK_PTR_EQUAL(bound_span, span);
    sentry__span_decref(bound_span);

    sentry_value_decref(trace);
    sentry_scope_free(scope);
    sentry_transaction_finish(tx);

    sentry_close();
}

SENTRY_TEST(scope_bind_span_or_transaction_not_both)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_init(options);

    sentry_transaction_t *tx = sentry_transaction_start(
        sentry_transaction_context_new("txn", NULL), sentry_value_new_null());
    sentry_span_t *span
        = sentry_transaction_start_child(tx, "db.query", "select");
    TEST_ASSERT(!!span);

    // Only one binding can be active at a time.
    sentry_scope_t *parent = sentry_scope_acquire();
    sentry_scope_set_transaction_object(parent, tx);
    sentry_scope_t *scope = sentry_scope_new();
    sentry_transaction_t *inherited
        = sentry__scope_ref_transaction_object(scope);
    TEST_CHECK_PTR_EQUAL(inherited, tx);
    sentry__transaction_decref(inherited);
    sentry_value_t value = sentry__scope_load_span_or_transaction(scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(value, "span_id")),
        sentry_value_as_string(sentry_value_get_by_key(tx->inner, "span_id")));
    sentry_value_decref(value);
    sentry_scope_set_span(parent, span);
    sentry_span_t *bound_span = sentry__scope_ref_span(scope);
    TEST_CHECK_PTR_EQUAL(bound_span, span);
    sentry__span_decref(bound_span);
    sentry_scope_set_span(scope, span);
    sentry_scope_set_transaction_object(scope, tx);
    bound_span = sentry__scope_ref_span(scope);
    sentry_transaction_t *bound_tx
        = sentry__scope_ref_transaction_object(scope);
    TEST_CHECK(bound_span == NULL);
    TEST_CHECK_PTR_EQUAL(bound_tx, tx);
    sentry__span_decref(bound_span);
    sentry__transaction_decref(bound_tx);

    sentry_scope_set_transaction_object(parent, tx);
    sentry_scope_set_span(scope, span);
    bound_tx = sentry__scope_ref_transaction_object(scope);
    bound_span = sentry__scope_ref_span(scope);
    TEST_CHECK(bound_tx == NULL);
    TEST_CHECK_PTR_EQUAL(bound_span, span);
    value = sentry__scope_load_span_or_transaction(scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(value, "span_id")),
        sentry_value_as_string(
            sentry_value_get_by_key(span->inner, "span_id")));
    sentry_value_decref(value);
    sentry__transaction_decref(bound_tx);
    sentry__span_decref(bound_span);

    // Passing null unbinds both.
    sentry_scope_set_transaction_object(scope, NULL);
    bound_span = sentry__scope_ref_span(scope);
    bound_tx = sentry__scope_ref_transaction_object(scope);
    TEST_CHECK(bound_span == NULL);
    TEST_CHECK_PTR_EQUAL(bound_tx, tx);
    TEST_CHECK(!sentry__scope_remove_transaction_object(scope, tx));
    sentry__span_decref(bound_span);
    sentry__transaction_decref(bound_tx);

    sentry_scope_free(scope);
    sentry_scope_release(parent);
    sentry_span_finish(span);
    sentry_transaction_finish(tx);

    sentry_close();
}

SENTRY_TEST(scope_rebind_same_object)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_init(options);

    sentry_transaction_t *tx = sentry_transaction_start(
        sentry_transaction_context_new("txn", NULL), sentry_value_new_null());
    sentry_span_t *span
        = sentry_transaction_start_child(tx, "db.query", "select");
    TEST_ASSERT(!!span);

    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_span(scope, span);
    // Finishing hands the caller's reference over, so the scope holds the only
    // one and rebinding has nothing to fall back on.
    sentry_span_finish(span);

    // Rebinding what is already bound must not drop that last reference (a
    // use-after-free here would trip the sanitizers).
    sentry_scope_set_span(scope, span);
    sentry_span_t *bound_span = sentry__scope_ref_span(scope);
    TEST_CHECK_PTR_EQUAL(bound_span, span);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                bound_span->inner, "description")),
        "select");
    sentry__span_decref(bound_span);

    sentry_scope_set_transaction_object(scope, tx);
    sentry_transaction_finish(tx);

    sentry_scope_set_transaction_object(scope, tx);
    sentry_transaction_t *bound_tx
        = sentry__scope_ref_transaction_object(scope);
    TEST_CHECK_PTR_EQUAL(bound_tx, tx);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                bound_tx->inner, "transaction")),
        "txn");
    sentry__transaction_decref(bound_tx);

    sentry_scope_free(scope);

    sentry_close();
}

SENTRY_TEST(scope_clone_keeps_bound_span)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_init(options);

    sentry_transaction_t *tx = sentry_transaction_start(
        sentry_transaction_context_new("txn", NULL), sentry_value_new_null());
    sentry_span_t *span
        = sentry_transaction_start_child(tx, "db.query", "select");
    TEST_ASSERT(!!span);

    sentry_scope_t *scope = sentry_scope_new();
    sentry_scope_set_span(scope, span);
    sentry_scope_t *clone = sentry_scope_clone(scope);
    sentry_span_t *clone_span = sentry__scope_ref_span(clone);
    TEST_CHECK_PTR_EQUAL(clone_span, span);
    sentry__span_decref(clone_span);

    // The clone owns its binding, so it outlives the original scope and caller
    // reference.
    sentry_scope_free(scope);
    sentry_span_finish(span);
    clone_span = sentry__scope_ref_span(clone);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                clone_span->inner, "description")),
        "select");
    sentry__span_decref(clone_span);

    sentry_scope_free(clone);
    sentry_transaction_finish(tx);

    sentry_close();
}

SENTRY_TEST(scope_read_shared)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    sentry_scope_set_environment(scope, "old");
    sentry_scope_set_tag(scope, "version", "old");

    scope_access_thread_t state = { .scope = scope };
    sentry__waitable_flag_init(&state.started);
    sentry__waitable_flag_init(&state.finished);

    TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
    sentry_threadid_t thread;
    sentry__thread_init(&thread);
    TEST_ASSERT(!sentry__thread_spawn(&thread, read_scope_batch, &state));
    TEST_CHECK(sentry__waitable_flag_wait(&state.finished, 1000));
    sentry_scope_end_read(scope);
    sentry__thread_join(thread);

    TEST_CHECK_INT_EQUAL(state.result, 0);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(state.environment), "old");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(state.tag), "old");
    sentry_value_decref(state.environment);
    sentry_value_decref(state.tag);
    sentry_scope_free(scope);
}

SENTRY_THREAD_FN
write_scope_during_read(void *data)
{
    scope_access_thread_t *state = data;
    sentry__waitable_flag_set(&state->started);
    state->result = sentry_scope_begin_write(state->scope);
    if (state->result == 0) {
        sentry_scope_set_environment(state->scope, "new");
        sentry_scope_set_tag(state->scope, "version", "new");
        sentry_scope_end_write(state->scope);
    }
    sentry__waitable_flag_set(&state->finished);
    return 0;
}

SENTRY_TEST(scope_read_blocks_write)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    sentry_scope_t *parent = sentry_scope_acquire();
    TEST_ASSERT(!!parent);
    sentry_scope_t *targets[] = { scope, parent };
    for (size_t i = 0; i < 2; i++) {
        sentry_scope_t *target = targets[i];
        sentry_scope_clear(scope);
        sentry_scope_set_environment(target, "old");
        sentry_scope_set_tag(target, "version", "old");

        scope_access_thread_t state = { .scope = target };
        sentry__waitable_flag_init(&state.started);
        sentry__waitable_flag_init(&state.finished);

        TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
        sentry_value_t environment = sentry__scope_ref_environment(scope);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(environment), "old");
        sentry_value_decref(environment);

        sentry_threadid_t thread;
        sentry__thread_init(&thread);
        TEST_ASSERT(
            !sentry__thread_spawn(&thread, write_scope_during_read, &state));
        TEST_ASSERT(sentry__waitable_flag_wait(&state.started, 1000));
        TEST_CHECK(!sentry__waitable_flag_wait(&state.finished, 10));

        TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
        sentry_value_t tag
            = scope_value_get_by_key(sentry__scope_load_tags, scope, "version");
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(tag), "old");
        sentry_value_decref(tag);
        TEST_CHECK(sentry_scope_begin_write(target) == 1);
        sentry_scope_end_read(scope);
        TEST_CHECK(!sentry__waitable_flag_wait(&state.finished, 10));

        sentry_scope_end_read(scope);
        TEST_CHECK(sentry__waitable_flag_wait(&state.finished, 1000));
        sentry__thread_join(thread);

        TEST_CHECK_INT_EQUAL(state.result, 0);
        environment = sentry__scope_ref_environment(scope);
        tag = scope_value_get_by_key(sentry__scope_load_tags, scope, "version");
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(environment), "new");
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(tag), "new");
        sentry_value_decref(environment);
        sentry_value_decref(tag);
    }
    sentry_scope_release(parent);
    sentry_scope_free(scope);
}

SENTRY_TEST(scope_access_multiple)
{
    sentry_scope_t *first = sentry_scope_new();
    sentry_scope_t *second = sentry_scope_new();
    TEST_ASSERT(!!first && !!second);

    TEST_ASSERT(sentry_scope_begin_write(first) == 0);
    TEST_ASSERT(sentry_scope_begin_read(second) == 0);
    TEST_ASSERT(sentry_scope_begin_read(first) == 0);
    TEST_ASSERT(sentry_scope_begin_write(first) == 0);
    sentry_scope_set_tag(first, "key", "value");
    sentry_scope_end_write(first);
    sentry_scope_end_read(first);
    sentry_scope_end_write(first);

    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, second) == 0);
    TEST_CHECK(sentry_scope_begin_write(second) == 1);
    sentry_scope_end_read(second);
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, first) == 1);

    TEST_ASSERT(sentry_scope_begin_write(second) == 0);
    sentry_scope_set_tag(second, "key", "value");
    sentry_scope_end_write(second);
    TEST_CHECK(scope_value_get_length(sentry__scope_load_tags, second) == 1);

    sentry_scope_free(first);
    sentry_scope_free(second);
}

SENTRY_TEST(scope_access_pool)
{
    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(!!scope);

    TEST_ASSERT(sentry_scope_begin_read(scope) == 0);
    sentry_scope_end_read(scope);
    sentry_scope_release(scope);

    sentry_scope_t *first = sentry_scope_new();
    sentry_scope_t *second = sentry_scope_new();
    sentry_scope_t *third = sentry_scope_new();
    TEST_ASSERT(!!first && !!second && !!third);

    TEST_ASSERT(sentry_scope_begin_read(first) == 0);
    TEST_ASSERT(sentry_scope_begin_read(second) == 0);
    TEST_ASSERT(sentry_scope_begin_read(third) == 0);

    sentry_scope_end_read(second);
    sentry_scope_end_read(first);
    sentry_scope_end_read(third);

    TEST_ASSERT(sentry_scope_begin_read(third) == 0);
    sentry_scope_end_read(third);

    sentry_scope_free(first);
    sentry_scope_free(second);
    sentry_scope_free(third);
}

typedef struct {
    scope_access_thread_t access;
    sentry_threadid_t thread;
    int started;
    bool finished;
} breadcrumb_read_t;

static sentry_value_t
before_breadcrumb_read_scope(sentry_value_t breadcrumb, void *data)
{
    breadcrumb_read_t *state = data;
    state->started = sentry__thread_spawn(
        &state->thread, read_scope_batch, &state->access);
    state->finished = state->started == 0
        && sentry__waitable_flag_wait(&state->access.finished, 1000);
    return breadcrumb;
}

SENTRY_TEST(before_breadcrumb_read_scope)
{
    breadcrumb_read_t state = { 0 };
    sentry__waitable_flag_init(&state.access.started);
    sentry__waitable_flag_init(&state.access.finished);
    sentry__thread_init(&state.thread);

    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_before_breadcrumb(
        options, before_breadcrumb_read_scope, &state);
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    state.access.scope = sentry_scope_acquire();
    TEST_ASSERT(!!state.access.scope);

    sentry_add_breadcrumb(sentry_value_new_breadcrumb(NULL, "read scope"));
    TEST_CHECK_INT_EQUAL(state.started, 0);
    TEST_CHECK(state.finished);
    TEST_CHECK_INT_EQUAL(state.access.result, 0);
    if (state.started == 0) {
        sentry__thread_join(state.thread);
    }
    sentry__thread_free(&state.thread);
    sentry_value_decref(state.access.environment);
    sentry_value_decref(state.access.tag);
    sentry_scope_release(state.access.scope);
    sentry_close();
}

SENTRY_TEST(scope_isolation_reset)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_release(options, "configured-release");
    sentry_options_set_environment(options, "configured-environment");
    sentry_options_set_sdk_name(options, "sentry.native.test");
    sentry_options_set_max_breadcrumbs(options, 2);
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);

    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(!!scope);
    sentry_scope_set_release(scope, "changed-release");
    sentry_scope_set_environment(scope, "changed-environment");
    sentry_scope_set_tag(scope, "tag", "value");
    sentry_scope_set_user(scope, sentry_value_new_user("42", NULL, NULL, NULL));

    sentry_scope_clear(scope);

    sentry_value_t release = sentry__scope_ref_release(scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(release), "configured-release");
    sentry_value_decref(release);
    sentry_value_t environment = sentry__scope_ref_environment(scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(environment), "configured-environment");
    sentry_value_decref(environment);
    sentry_value_t sdk = sentry__scope_ref_client_sdk(scope);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(sdk, "name")),
        "sentry.native.test");
    sentry_value_decref(sdk);
    sentry_value_t user = sentry__scope_ref_user(scope);
    TEST_CHECK(sentry_value_is_null(user));
    sentry_value_decref(user);
    TEST_CHECK_INT_EQUAL(
        scope_value_get_length(sentry__scope_load_tags, scope), 0);

    for (size_t i = 0; i < 3; i++) {
        sentry_scope_add_breadcrumb(
            scope, sentry_value_new_breadcrumb(NULL, "breadcrumb"));
    }
    TEST_CHECK_INT_EQUAL(scope_breadcrumb_count(scope), 2);

    sentry_scope_release(scope);
    sentry_close();
}

typedef struct {
    sentry_scope_t *scope;
    sentry_value_t event;
} shared_scope_thread_t;

SENTRY_THREAD_FN
capture_shared_scope(void *data)
{
    shared_scope_thread_t *state = data;
    state->scope = sentry_scope_acquire();
    sentry_set_tag("thread", "worker");
    state->event = sentry_value_new_event();
    SENTRY_WITH_OPTIONS (options) {
        sentry__scope_apply_to_event(
            state->scope, options, state->event, SENTRY_SCOPE_NONE);
    }
    return 0;
}

SENTRY_TEST(scope_isolation_shared)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_auto_session_tracking(options, false);
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(!!scope);
    shared_scope_thread_t state = { 0 };
    sentry_threadid_t thread;
    sentry__thread_init(&thread);
    TEST_ASSERT(!sentry__thread_spawn(&thread, capture_shared_scope, &state));
    sentry__thread_join(thread);
    sentry__thread_free(&thread);
    TEST_CHECK_PTR_EQUAL(state.scope, scope);
    sentry_value_t tag
        = scope_value_get_by_key(sentry__scope_load_tags, scope, "thread");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(tag), "worker");
    sentry_value_decref(tag);
    TEST_CHECK(!sentry_value_is_null(sentry_value_get_by_key(
        sentry_value_get_by_key(state.event, "contexts"), "os")));
    TEST_CHECK(
        !sentry_value_is_null(sentry_value_get_by_key(state.event, "sdk")));
    sentry_value_decref(state.event);
    sentry_scope_release(state.scope);
    sentry_scope_release(scope);
    sentry_close();
}

SENTRY_TEST(scope_global_immutable)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_auto_session_tracking(options, false);
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    sentry_scope_t *scope = sentry_scope_acquire();
    const sentry_scope_t *global = scope->parent;
    TEST_ASSERT(!!global);
    TEST_CHECK(global->parent == NULL);
    TEST_CHECK(global->state == NULL);
    TEST_CHECK_INT_EQUAL(global->num_observers, 0);
    TEST_CHECK(scope->num_observers > 0);
    sentry_scope_t *clone = sentry_scope_clone(scope);
    TEST_ASSERT(!!clone);
    sentry_value_t sdk = sentry__scope_ref_client_sdk(global);
    sentry_value_t os
        = scope_value_get_by_key(sentry__scope_load_contexts, global, "os");
    TEST_CHECK(sentry_value_is_frozen(sdk));
    char *sdk_json = sentry_value_to_json(sdk);
    char *os_json = sentry_value_to_json(os);
    TEST_CHECK_INT_EQUAL(sentry_value_set_by_key(
                             sdk, "name", sentry_value_new_string("changed")),
        1);
    sentry_value_set_by_key(os, "name", sentry_value_new_string("changed"));
    sentry_value_decref(sdk);
    sentry_value_decref(os);

    sentry_set_context("os", sentry_value_new_object());
    sentry_scope_clear(scope);
    sentry_value_t event = sentry_value_new_event();
    sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
    TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(
                              sentry_value_get_by_key(event, "contexts"), "os"),
        os_json);
    sentry_value_decref(event);
    sentry_close();

    SENTRY_TEST_OPTIONS_NEW(next_options);
    sentry_options_set_auto_session_tracking(next_options, false);
    TEST_ASSERT_INT_EQUAL(sentry_init(next_options), 0);
    sentry_scope_t *next = sentry_scope_acquire();
    TEST_CHECK(next != scope);
    TEST_CHECK_PTR_EQUAL(next->parent, global);
    sdk = sentry__scope_ref_client_sdk(global);
    os = scope_value_get_by_key(sentry__scope_load_contexts, global, "os");
    TEST_CHECK_JSON_VALUE(sdk, sdk_json);
    TEST_CHECK_JSON_VALUE(os, os_json);
    sentry_value_decref(sdk);
    sentry_value_decref(os);
    sentry_scope_release(scope);
    event = sentry_value_new_event();
    sentry__scope_apply_to_event(clone, next_options, event, SENTRY_SCOPE_NONE);
    TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "sdk"), sdk_json);
    TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(
                              sentry_value_get_by_key(event, "contexts"), "os"),
        os_json);
    sentry_value_decref(event);
    sentry_scope_free(clone);
    sentry_free(sdk_json);
    sentry_free(os_json);
    sentry_scope_release(next);
    sentry_close();
}

SENTRY_TEST(scope_sdk_inheritance)
{
    sentry_scope_t *before_init = sentry_scope_acquire();
    TEST_ASSERT(!!before_init);
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_auto_session_tracking(options, false);
    sentry_options_set_sdk_name(options, "sentry.native.test");
    sentry_integration_t *integration = SENTRY_MAKE(sentry_integration_t);
    TEST_ASSERT(!!integration);
    integration->name = "test-integration";
    TEST_ASSERT(sentry__options_add_integration(options, integration));
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    sentry_scope_release(before_init);

    sentry_scope_t *scope = sentry_scope_acquire();
    sentry_value_t sdk = sentry__scope_ref_client_sdk(scope);
    sentry_value_t global_sdk = sentry__scope_ref_client_sdk(scope->parent);
    TEST_CHECK_JSON_VALUE(
        sentry_value_get_by_key(global_sdk, "name"), "\"sentry.native.test\"");
    TEST_CHECK(sentry_value_is_frozen(global_sdk));
    char *json = sentry_value_to_json(global_sdk);
    TEST_CHECK_JSON_VALUE(sdk, json);
    sentry_value_t integrations = sentry_value_get_by_key(sdk, "integrations");
    bool found = false;
    for (size_t i = 0; i < sentry_value_get_length(integrations); i++) {
        found |= !strcmp(
            sentry_value_as_string(sentry_value_get_by_index(integrations, i)),
            "test-integration");
    }
    TEST_CHECK(found);
    sentry_value_decref(sdk);
    sentry_value_decref(global_sdk);

    sentry_scope_clear(scope);
    sdk = sentry__scope_ref_client_sdk(scope);
    TEST_CHECK_JSON_VALUE(sdk, json);
    sentry_value_decref(sdk);
    sentry_scope_t *local = sentry_scope_new();
    sdk = sentry__scope_ref_client_sdk(local);
    TEST_CHECK_JSON_VALUE(sdk, json);
    sentry_value_decref(sdk);
    sentry_scope_free(local);

    sentry_value_t event = sentry_value_new_event();
    sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
    TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(event, "sdk"), json);
    sentry_value_decref(event);
    sentry_free(json);
    sentry_scope_release(scope);
    sentry_close();
}

SENTRY_TEST(scope_parent_lifetime)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_auto_session_tracking(options, false);
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    sentry_set_tag("parent", "original");
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    sentry_scope_t *clone = sentry_scope_clone(scope);
    TEST_ASSERT(!!clone);
    sentry_scope_free(scope);
    sentry_close();

    SENTRY_TEST_OPTIONS_NEW(next_options);
    sentry_options_set_auto_session_tracking(next_options, false);
    TEST_ASSERT_INT_EQUAL(sentry_init(next_options), 0);
    sentry_set_tag("parent", "new");
    sentry_value_t event = sentry_value_new_event();
    sentry__scope_apply_to_event(clone, next_options, event, SENTRY_SCOPE_NONE);
    TEST_CHECK_JSON_VALUE(sentry_value_get_by_key(
                              sentry_value_get_by_key(event, "tags"), "parent"),
        "\"original\"");
    sentry_value_decref(event);
    sentry_scope_free(clone);
    sentry_close();
}

SENTRY_TEST(scope_global_before_init)
{
    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(!!scope);
    const sentry_scope_t *global = scope->parent;
    TEST_ASSERT(!!global);
    sentry_value_t sdk = sentry__scope_ref_client_sdk(global);
    TEST_ASSERT(sentry_value_get_type(sdk) == SENTRY_VALUE_TYPE_OBJECT);
    TEST_CHECK(sentry_value_is_frozen(sdk));
    TEST_CHECK(
        sentry_value_get_length(sentry_value_get_by_key(sdk, "name")) > 0);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(sdk, "version")),
        SENTRY_SDK_VERSION);
    sentry_value_decref(sdk);
    sentry_value_t contexts = sentry__scope_load_contexts(global);
    TEST_CHECK(sentry_value_get_type(contexts) == SENTRY_VALUE_TYPE_OBJECT);
    sentry_value_decref(contexts);
    sentry_scope_release(scope);
    sentry_close();
}

SENTRY_TEST(scope_global_reset)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_release(options, "configured-release");
    sentry_options_set_environment(options, "configured-environment");
    sentry_options_set_sdk_name(options, "sentry.native.test");
    sentry_options_add_attachment(options, SENTRY_TEST_PATH_PREFIX ".a.txt");
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    sentry_close();

    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(!!scope);
    sentry_value_t release = sentry__scope_ref_release(scope);
    TEST_CHECK(sentry_value_is_null(release));
    sentry_value_decref(release);
    sentry_value_t environment = sentry__scope_ref_environment(scope);
    TEST_CHECK(sentry_value_is_null(environment));
    sentry_value_decref(environment);
    sentry_value_t sdk = sentry__scope_ref_client_sdk(scope);
    TEST_CHECK(
        strcmp(sentry_value_as_string(sentry_value_get_by_key(sdk, "name")),
            "sentry.native.test")
        != 0);
    sentry_value_decref(sdk);
    TEST_CHECK_INT_EQUAL(
        scope_value_get_length(sentry__scope_load_attachments, scope), 0);
    sentry_scope_release(scope);
    sentry_close();
}

SENTRY_TEST(scope_defaults)
{
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_release(options, "configured-release");
    sentry_options_set_environment(options, "configured-environment");
    sentry_options_set_traces_sample_rate(options, 0.25);
    TEST_ASSERT_INT_EQUAL(sentry_init(options), 0);
    sentry_scope_t *scope = sentry_scope_acquire();
    TEST_ASSERT(!!scope);
    sentry_scope_t *local = sentry_scope_new();
    TEST_ASSERT(!!local);

    for (int i = 0; i < 4; i++) {
        if (i == 1 || i == 3) {
            sentry_set_release("override-release");
            sentry_set_environment("override-environment");
        }
        if (i == 2) {
            sentry_set_release(NULL);
            sentry_set_environment(NULL);
        } else if (i == 3) {
            sentry_scope_clear(scope);
        }
        const char *release
            = i == 1 ? "override-release" : "configured-release";
        const char *environment
            = i == 1 ? "override-environment" : "configured-environment";
        sentry_value_t event = sentry_value_new_event();
        sentry__scope_apply_to_event(scope, options, event, SENTRY_SCOPE_NONE);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(event, "release")),
            release);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(sentry_value_get_by_key(
                                    event, "environment")),
            environment);
        sentry_value_decref(event);
        sentry_value_t dsc = sentry__scope_load_dsc(scope);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(dsc, "release")),
            release);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(dsc, "environment")),
            environment);
        sentry_value_decref(dsc);
        dsc = sentry__scope_load_dsc(local);
        TEST_CHECK(
            sentry_value_as_double(sentry_value_get_by_key(dsc, "sample_rate"))
            == 0.25);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(dsc, "release")),
            release);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(dsc, "environment")),
            environment);
        sentry_value_decref(dsc);
        sentry_value_t global_release
            = sentry__scope_ref_release(scope->parent);
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(global_release), "configured-release");
        sentry_value_decref(global_release);
        sentry_value_t global_environment
            = sentry__scope_ref_environment(scope->parent);
        TEST_CHECK_STRING_EQUAL(sentry_value_as_string(global_environment),
            "configured-environment");
        sentry_value_decref(global_environment);
    }
    sentry_scope_set_release(local, "local-release");
    sentry_value_t dsc = sentry__scope_load_dsc(local);
    TEST_CHECK_JSON_VALUE(
        sentry_value_get_by_key(dsc, "release"), "\"local-release\"");
    sentry_value_decref(dsc);
    dsc = sentry_value_new_object();
    sentry_value_set_by_key(
        dsc, "release", sentry_value_new_string("upstream"));
    sentry__scope_freeze_dsc(scope, dsc);
    sentry_value_decref(dsc);
    dsc = sentry__scope_load_dsc(local);
    TEST_CHECK_JSON_VALUE(dsc, "{\"release\":\"upstream\"}");
    sentry_value_decref(dsc);
    sentry_scope_free(local);
    sentry_scope_release(scope);
    sentry_close();
}

SENTRY_TEST(scope_parent_lock)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    sentry_scope_t *parent = sentry_scope_acquire();
    TEST_ASSERT(!!parent);
    sentry_scope_set_environment(parent, "old");
    sentry_scope_set_tag(parent, "version", "old");

    scope_access_thread_t state = { .scope = parent };
    sentry__waitable_flag_init(&state.started);
    sentry__waitable_flag_init(&state.finished);

    TEST_ASSERT(sentry_scope_begin_write(scope) == 0);
    sentry_threadid_t thread;
    sentry__thread_init(&thread);
    TEST_ASSERT(
        !sentry__thread_spawn(&thread, write_scope_during_read, &state));
    TEST_ASSERT(sentry__waitable_flag_wait(&state.started, 1000));
    TEST_CHECK(!sentry__waitable_flag_wait(&state.finished, 10));

    sentry_value_t environment = sentry__scope_ref_environment(scope);
    sentry_value_t tag
        = scope_value_get_by_key(sentry__scope_load_tags, scope, "version");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(environment), "old");
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(tag), "old");
    sentry_value_decref(environment);
    sentry_value_decref(tag);

    sentry_scope_end_write(scope);
    TEST_CHECK(sentry__waitable_flag_wait(&state.finished, 1000));
    sentry__thread_join(thread);
    sentry__thread_free(&thread);
    TEST_CHECK_INT_EQUAL(state.result, 0);
    environment = sentry__scope_ref_environment(scope);
    TEST_CHECK_STRING_EQUAL(sentry_value_as_string(environment), "new");
    sentry_value_decref(environment);
    sentry_scope_release(parent);
    sentry_scope_free(scope);
}

typedef struct {
    sentry_scope_t *scope;
    sentry_waitable_flag_t started;
    sentry_waitable_flag_t finished;
    sentry_waitable_flag_t read_finished;
    sentry_threadid_t writer;
    sentry_threadid_t reader;
    volatile long calls;
} trace_notify_state_t;

static void
observe_trace(void *data, sentry_value_t UNUSED(trace))
{
    trace_notify_state_t *state = data;
    sentry__atomic_fetch_and_add(&state->calls, 1);
}

SENTRY_THREAD_FN
notify_scope_trace(void *data)
{
    trace_notify_state_t *state = data;
    sentry__waitable_flag_set(&state->started);
    sentry_scope_set_span(state->scope, NULL);
    sentry__waitable_flag_set(&state->finished);
    return 0;
}

SENTRY_THREAD_FN
read_scope_during_notify(void *data)
{
    trace_notify_state_t *state = data;
    sentry_value_decref(sentry__scope_load_tags(state->scope));
    sentry__waitable_flag_set(&state->read_finished);
    return 0;
}

static void
observe_tag_with_trace(
    void *data, const char *UNUSED(key), sentry_value_t UNUSED(value))
{
    trace_notify_state_t *state = data;
    TEST_ASSERT(
        !sentry__thread_spawn(&state->writer, notify_scope_trace, state));
    TEST_ASSERT(sentry__waitable_flag_wait(&state->started, 1000));
    TEST_CHECK(!sentry__waitable_flag_wait(&state->finished, 100));
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state->calls), 0);

    TEST_ASSERT(
        !sentry__thread_spawn(&state->reader, read_scope_during_notify, state));
    TEST_CHECK(sentry__waitable_flag_wait(&state->read_finished, 1000));
}

SENTRY_TEST(scope_observer_trace_serialized)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    trace_notify_state_t state = { .scope = scope };
    sentry__waitable_flag_init(&state.started);
    sentry__waitable_flag_init(&state.finished);
    sentry__waitable_flag_init(&state.read_finished);
    sentry__thread_init(&state.writer);
    sentry__thread_init(&state.reader);
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    TEST_ASSERT(!!observer);
    observer->data = &state;
    observer->set_tag = observe_tag_with_trace;
    observer->set_trace = observe_trace;

    TEST_ASSERT(sentry__scope_add_observer(scope, observer));
    sentry_scope_set_tag(scope, "tag", "value");

    TEST_CHECK(sentry__waitable_flag_wait(&state.finished, 1000));
    sentry__thread_join(state.writer);
    sentry__thread_join(state.reader);
    sentry__thread_free(&state.writer);
    sentry__thread_free(&state.reader);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.calls), 1);
    sentry_scope_free(scope);
}

static bool
init_trace_observer(void *data, const sentry_scope_t *scope)
{
    trace_notify_state_t *state = data;
    TEST_CHECK(scope == state->scope);
    TEST_ASSERT(scope->num_observers == 1);
    TEST_CHECK(scope->observers[0]->data == data);
    TEST_ASSERT(
        !sentry__thread_spawn(&state->writer, notify_scope_trace, state));
    TEST_ASSERT(sentry__waitable_flag_wait(&state->started, 1000));
    TEST_CHECK(!sentry__waitable_flag_wait(&state->finished, 100));
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state->calls), 0);

    TEST_ASSERT(
        !sentry__thread_spawn(&state->reader, read_scope_during_notify, state));
    TEST_CHECK(sentry__waitable_flag_wait(&state->read_finished, 1000));
    return true;
}

SENTRY_TEST(scope_observer_init)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    trace_notify_state_t state = { .scope = scope };
    sentry__waitable_flag_init(&state.started);
    sentry__waitable_flag_init(&state.finished);
    sentry__waitable_flag_init(&state.read_finished);
    sentry__thread_init(&state.writer);
    sentry__thread_init(&state.reader);
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    TEST_ASSERT(!!observer);
    observer->data = &state;
    observer->set_trace = observe_trace;

    TEST_ASSERT(sentry__scope_add_observer_with_init(
        scope, observer, init_trace_observer));

    TEST_CHECK(sentry__waitable_flag_wait(&state.finished, 1000));
    sentry__thread_join(state.writer);
    sentry__thread_join(state.reader);
    sentry__thread_free(&state.writer);
    sentry__thread_free(&state.reader);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.calls), 1);
    sentry_scope_free(scope);
}

static bool
reject_scope_observer(void *data, const sentry_scope_t *scope)
{
    TEST_CHECK_INT_EQUAL(scope->num_observers, 2);
    *(bool *)data = true;
    return false;
}

SENTRY_TEST(scope_observer_init_failure)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    sentry_scope_observer_t *existing = sentry__scope_observer_new();
    TEST_ASSERT(!!existing);
    TEST_ASSERT(sentry__scope_add_observer(scope, existing));

    bool initialized = false;
    sentry_scope_observer_t *observer = sentry__scope_observer_new();
    TEST_ASSERT(!!observer);
    observer->data = &initialized;
    TEST_CHECK(!sentry__scope_add_observer_with_init(
        scope, observer, reject_scope_observer));
    TEST_CHECK(initialized);
    TEST_CHECK_INT_EQUAL(scope->num_observers, 1);
    TEST_CHECK(scope->observers[0] == existing);
    sentry_scope_free(scope);
}

static void
set_tag(sentry_scope_t *scope, const char *key, const char *value)
{
    sentry_scope_set_tag(scope, key, value);
}

static void
set_extra(sentry_scope_t *scope, const char *key, const char *value)
{
    sentry_scope_set_extra(scope, key, sentry_value_new_string(value));
}

static void
set_context(sentry_scope_t *scope, const char *key, const char *value)
{
    sentry_value_t context = sentry_value_new_object();
    sentry_value_set_by_key(context, "value", sentry_value_new_string(value));
    sentry_scope_set_context(scope, key, context);
}

static void
set_attribute(sentry_scope_t *scope, const char *key, const char *value)
{
    sentry_scope_set_attribute(scope, key,
        sentry_value_new_attribute(sentry_value_new_string(value), NULL));
}

static void
set_propagation_context(
    sentry_scope_t *scope, const char *key, const char *value)
{
    sentry__scope_set_propagation_context(
        scope, key, sentry_value_new_string(value));
}

static sentry_scope_t *
scope_new_child(sentry_scope_t *parent)
{
    sentry_scope_t *scope = sentry_scope_new();
    TEST_ASSERT(!!scope);
    sentry__scope_decref((sentry_scope_t *)scope->parent);
    scope->parent = parent;
    return scope;
}

static const char *
get_string(sentry_value_t values, const char *key)
{
    sentry_value_t value = sentry_value_get_by_key(values, key);
    if (sentry_value_get_type(value) == SENTRY_VALUE_TYPE_OBJECT) {
        value = sentry_value_get_by_key(value, "value");
    }
    return sentry_value_as_string(value);
}

static void
check_scope_inheritance(scope_value_getter_t load, scope_value_setter_t set)
{
    sentry_scope_t *root = scope_new_child(NULL);
    sentry_scope_t *middle = scope_new_child(root);
    sentry_scope_t *leaf = scope_new_child(middle);

    sentry_value_t values = load(leaf);
    TEST_CHECK(sentry_value_get_type(values) == SENTRY_VALUE_TYPE_OBJECT);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(values), 0);
    sentry_value_decref(values);

    // the empty middle and leaf inherit the root values
    set(root, "root", "root");
    set(root, "shared", "root");
    values = load(leaf);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(values), 2);
    TEST_CHECK_STRING_EQUAL(get_string(values, "root"), "root");
    TEST_CHECK_STRING_EQUAL(get_string(values, "shared"), "root");

    // the loaded values are detached from the root
    sentry_value_set_by_key(values, "root", sentry_value_new_string("changed"));
    sentry_value_set_by_key(sentry_value_get_by_key(values, "shared"), "value",
        sentry_value_new_string("changed"));
    sentry_value_decref(values);
    values = load(root);
    TEST_CHECK_STRING_EQUAL(get_string(values, "root"), "root");
    TEST_CHECK_STRING_EQUAL(get_string(values, "shared"), "root");
    sentry_value_decref(values);

    // the leaf overrides the root across the empty middle
    set(leaf, "leaf", "leaf");
    set(leaf, "shared", "leaf");
    values = load(leaf);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(values), 3);
    TEST_CHECK_STRING_EQUAL(get_string(values, "root"), "root");
    TEST_CHECK_STRING_EQUAL(get_string(values, "leaf"), "leaf");
    TEST_CHECK_STRING_EQUAL(get_string(values, "shared"), "leaf");
    sentry_value_decref(values);

    values = load(middle);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(values), 2);
    TEST_CHECK_STRING_EQUAL(get_string(values, "shared"), "root");
    sentry_value_decref(values);

    sentry_scope_free(leaf);
}

SENTRY_TEST(scope_inheritance_tags)
{
    check_scope_inheritance(sentry__scope_load_tags, set_tag);
}

SENTRY_TEST(scope_inheritance_extra)
{
    check_scope_inheritance(sentry__scope_load_extra, set_extra);
}

SENTRY_TEST(scope_inheritance_contexts)
{
    check_scope_inheritance(sentry__scope_load_contexts, set_context);
}

SENTRY_TEST(scope_inheritance_attributes)
{
    check_scope_inheritance(sentry__scope_load_attributes, set_attribute);
}

SENTRY_TEST(scope_inheritance_propagation_context)
{
    check_scope_inheritance(
        sentry__scope_load_propagation_context, set_propagation_context);
}
