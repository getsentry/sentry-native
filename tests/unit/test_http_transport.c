#include "sentry_alloc.h"
#include "sentry_client_report.h"
#include "sentry_database.h"
#include "sentry_envelope.h"
#include "sentry_options.h"
#include "sentry_path.h"
#include "sentry_string.h"
#include "sentry_testsupport.h"
#include "sentry_uuid.h"
#include "sentry_value.h"
#include "transports/sentry_http_transport.h"

#include <string.h>
#ifdef SENTRY_PLATFORM_WINDOWS
#    include <wchar.h>
#endif

SENTRY_TEST(http_response_set_header_sets_known_headers)
{
    sentry_http_response_t resp;
    memset(&resp, 0, sizeof(resp));

    sentry_http_response_set_header(&resp, "retry-after", "60");
    sentry_http_response_set_header(
        &resp, "x-sentry-rate-limits", "60:error:key");
    sentry_http_response_set_header(&resp, "location", "/uploads/1");
    sentry_http_response_set_header(&resp, "upload-offset", "42");
    sentry_http_response_set_header(&resp, "upload-chunk-granularity", "256");
    sentry_http_response_set_header(&resp, "upload-min-chunk-size", "1048576");
    sentry_http_response_set_header(
        &resp, "upload-max-chunk-size", "1073741824");

    TEST_CHECK_STRING_EQUAL(resp.retry_after, "60");
    TEST_CHECK_STRING_EQUAL(resp.x_sentry_rate_limits, "60:error:key");
    TEST_CHECK_STRING_EQUAL(resp.location, "/uploads/1");
    TEST_CHECK_STRING_EQUAL(resp.upload_offset, "42");
    TEST_CHECK_STRING_EQUAL(resp.upload_chunk_granularity, "256");
    TEST_CHECK_STRING_EQUAL(resp.upload_min_chunk_size, "1048576");
    TEST_CHECK_STRING_EQUAL(resp.upload_max_chunk_size, "1073741824");

    sentry_free(resp.retry_after);
    sentry_free(resp.x_sentry_rate_limits);
    sentry_free(resp.location);
    sentry_free(resp.upload_offset);
    sentry_free(resp.upload_chunk_granularity);
    sentry_free(resp.upload_min_chunk_size);
    sentry_free(resp.upload_max_chunk_size);
}

SENTRY_TEST(http_response_set_header_is_case_insensitive)
{
    sentry_http_response_t resp;
    memset(&resp, 0, sizeof(resp));

    sentry_http_response_set_header(&resp, "Retry-After", "30");
    sentry_http_response_set_header(
        &resp, "X-SENTRY-RATE-LIMITS", "30:error:key");
    sentry_http_response_set_header(&resp, "Location", "/uploads/2");
    sentry_http_response_set_header(&resp, "Upload-Offset", "84");
    sentry_http_response_set_header(&resp, "Upload-Chunk-Granularity", "256");
    sentry_http_response_set_header(&resp, "Upload-Min-Chunk-Size", "1048576");
    sentry_http_response_set_header(
        &resp, "Upload-Max-Chunk-Size", "1073741824");

    TEST_CHECK_STRING_EQUAL(resp.retry_after, "30");
    TEST_CHECK_STRING_EQUAL(resp.x_sentry_rate_limits, "30:error:key");
    TEST_CHECK_STRING_EQUAL(resp.location, "/uploads/2");
    TEST_CHECK_STRING_EQUAL(resp.upload_offset, "84");
    TEST_CHECK_STRING_EQUAL(resp.upload_chunk_granularity, "256");
    TEST_CHECK_STRING_EQUAL(resp.upload_min_chunk_size, "1048576");
    TEST_CHECK_STRING_EQUAL(resp.upload_max_chunk_size, "1073741824");

    sentry_free(resp.retry_after);
    sentry_free(resp.x_sentry_rate_limits);
    sentry_free(resp.location);
    sentry_free(resp.upload_offset);
    sentry_free(resp.upload_chunk_granularity);
    sentry_free(resp.upload_min_chunk_size);
    sentry_free(resp.upload_max_chunk_size);
}

SENTRY_TEST(http_response_set_header_ignores_unknown_headers)
{
    sentry_http_response_t resp;
    memset(&resp, 0, sizeof(resp));

    sentry_http_response_set_header(&resp, "content-type", "text/plain");
    sentry_http_response_set_header(&resp, "x-request-id", "abc123");

    TEST_CHECK(resp.retry_after == NULL);
    TEST_CHECK(resp.x_sentry_rate_limits == NULL);
    TEST_CHECK(resp.location == NULL);
    TEST_CHECK(resp.upload_offset == NULL);
    TEST_CHECK(resp.upload_chunk_granularity == NULL);
    TEST_CHECK(resp.upload_min_chunk_size == NULL);
    TEST_CHECK(resp.upload_max_chunk_size == NULL);
}

SENTRY_TEST(http_response_set_header_overwrites_previous_value)
{
    sentry_http_response_t resp;
    memset(&resp, 0, sizeof(resp));

    sentry_http_response_set_header(&resp, "retry-after", "10");
    sentry_http_response_set_header(&resp, "retry-after", "20");

    TEST_CHECK_STRING_EQUAL(resp.retry_after, "20");

    sentry_free(resp.retry_after);
}

SENTRY_TEST(http_response_set_header_null_safety)
{
    sentry_http_response_t resp;
    memset(&resp, 0, sizeof(resp));

    // Must not crash on a NULL response or a NULL key.
    sentry_http_response_set_header(NULL, "retry-after", "10");
    sentry_http_response_set_header(&resp, NULL, "10");

    TEST_CHECK(resp.retry_after == NULL);
}

SENTRY_TEST(http_response_set_status_code)
{
    sentry_http_response_t resp;
    memset(&resp, 0, sizeof(resp));

    sentry_http_response_set_status_code(&resp, 429);
    TEST_CHECK_INT_EQUAL(resp.status_code, 429);

    // Must not crash on a NULL response.
    sentry_http_response_set_status_code(NULL, 500);
}

static sentry_prepared_http_request_t *
make_test_request(void)
{
    sentry_prepared_http_request_t *req
        = SENTRY_MAKE(sentry_prepared_http_request_t);
    memset(req, 0, sizeof(*req));
    req->method = "POST";
    req->url = sentry__string_clone("https://sentry.invalid/api/42/envelope/");
    req->headers_len = 2;
    req->headers = sentry_malloc(
        sizeof(sentry_prepared_http_header_t) * req->headers_len);
    req->headers[0].key = "content-type";
    req->headers[0].value
        = sentry__string_clone("application/x-sentry-envelope");
    req->headers[1].key = "content-length";
    req->headers[1].value = sentry__string_clone("11");
    req->body = sentry__string_clone("hello world");
    req->body_len = 11;
    req->body_owned = true;
    return req;
}

SENTRY_TEST(http_request_accessors_in_memory_body)
{
    sentry_prepared_http_request_t *req = make_test_request();

    TEST_CHECK_STRING_EQUAL(sentry_http_request_get_method(req), "POST");
    TEST_CHECK_STRING_EQUAL(sentry_http_request_get_url(req),
        "https://sentry.invalid/api/42/envelope/");
    TEST_CHECK_INT_EQUAL((int)sentry_http_request_get_header_count(req), 2);

    const char *key = NULL;
    const char *value = NULL;
    TEST_CHECK(sentry_http_request_get_header(req, 0, &key, &value) == 1);
    TEST_CHECK_STRING_EQUAL(key, "content-type");
    TEST_CHECK_STRING_EQUAL(value, "application/x-sentry-envelope");

    TEST_CHECK(sentry_http_request_get_header(req, 1, &key, &value) == 1);
    TEST_CHECK_STRING_EQUAL(key, "content-length");
    TEST_CHECK_STRING_EQUAL(value, "11");

    // Out of range must fail rather than reading past the array.
    TEST_CHECK(sentry_http_request_get_header(req, 2, &key, &value) == 0);

    size_t len = 0;
    const char *body = sentry_http_request_get_body(req, &len);
    TEST_CHECK(body != NULL);
    TEST_CHECK_INT_EQUAL((int)len, 11);
    TEST_CHECK(memcmp(body, "hello world", 11) == 0);

    // A request with an in-memory body has no file-backed body.
    size_t file_len = 123;
    TEST_CHECK(sentry_http_request_get_body_file_path(req, &file_len) == NULL);
    TEST_CHECK_INT_EQUAL((int)file_len, 0);

    sentry__prepared_http_request_free(req);
}

SENTRY_TEST(http_request_accessors_file_backed_body)
{
    sentry_prepared_http_request_t *req
        = SENTRY_MAKE(sentry_prepared_http_request_t);
    memset(req, 0, sizeof(*req));
    req->method = "PATCH";
    req->url = sentry__string_clone("https://sentry.invalid/upload/abc");
    req->headers_len = 0;
    req->body_path = sentry__path_from_str("/tmp/does-not-need-to-exist");
    req->body_len = 100 * 1024 * 1024;
    req->body_offset = 42;

    size_t len = 0;
    TEST_CHECK(sentry_http_request_get_body(req, &len) == NULL);
    TEST_CHECK_INT_EQUAL((int)len, 0);

    len = 0;
    const char *path = sentry_http_request_get_body_file_path(req, &len);
    TEST_CHECK_STRING_EQUAL(path, "/tmp/does-not-need-to-exist");
    TEST_CHECK_INT_EQUAL((int)len, 100 * 1024 * 1024);
    TEST_CHECK_INT_EQUAL(
        (int)sentry_http_request_get_body_file_offset(req), 42);

#ifdef SENTRY_PLATFORM_WINDOWS
    // The wide variant must stay in sync with the narrow one, since that is
    // what a Windows client needs to hand to the `W` Win32 file APIs.
    len = 0;
    const wchar_t *path_w = sentry_http_request_get_body_file_pathw(req, &len);
    TEST_CHECK(path_w != NULL);
    TEST_CHECK(wcscmp(path_w, L"/tmp/does-not-need-to-exist") == 0);
    TEST_CHECK_INT_EQUAL((int)len, 100 * 1024 * 1024);

    len = 123;
    TEST_CHECK(sentry_http_request_get_body_file_pathw(NULL, &len) == NULL);
    TEST_CHECK_INT_EQUAL((int)len, 0);
#endif

    sentry__prepared_http_request_free(req);
}

SENTRY_TEST(http_request_accessors_bodyless_request)
{
    // Mirrors the TUS creation `POST`, which has neither an in-memory nor a
    // file-backed body.
    sentry_prepared_http_request_t *req
        = SENTRY_MAKE(sentry_prepared_http_request_t);
    memset(req, 0, sizeof(*req));
    req->method = "POST";
    req->url = sentry__string_clone("https://sentry.invalid/upload/");
    req->headers_len = 0;

    size_t len = 123;
    TEST_CHECK(sentry_http_request_get_body(req, &len) == NULL);
    TEST_CHECK_INT_EQUAL((int)len, 0);

    len = 123;
    TEST_CHECK(sentry_http_request_get_body_file_path(req, &len) == NULL);
    TEST_CHECK_INT_EQUAL((int)len, 0);
    TEST_CHECK_INT_EQUAL((int)sentry_http_request_get_body_file_offset(req), 0);

    sentry__prepared_http_request_free(req);
}

SENTRY_TEST(http_request_accessors_null_safety)
{
    TEST_CHECK(sentry_http_request_get_method(NULL) == NULL);
    TEST_CHECK(sentry_http_request_get_url(NULL) == NULL);
    TEST_CHECK_INT_EQUAL((int)sentry_http_request_get_header_count(NULL), 0);
    TEST_CHECK(sentry_http_request_get_header(NULL, 0, NULL, NULL) == 0);
    size_t len = 0;
    TEST_CHECK(sentry_http_request_get_body(NULL, &len) == NULL);
    TEST_CHECK(sentry_http_request_get_body_file_path(NULL, &len) == NULL);
    TEST_CHECK_INT_EQUAL(
        (int)sentry_http_request_get_body_file_offset(NULL), 0);
}

static void *
counting_factory(void *factory_data)
{
    int *call_count = factory_data;
    (*call_count)++;
    return sentry_malloc(sizeof(int));
}

static void *
failing_factory(void *factory_data)
{
    (void)factory_data;
    return NULL;
}

// Returns a non-`NULL` client without heap-allocating, for tests that
// exercise a code path with no client-free hook and must not leak.
static void *
non_owning_factory(void *factory_data)
{
    (void)factory_data;
    return (void *)1;
}

static int
noop_send_func(
    void *client, sentry_http_request_t *req, sentry_http_response_t *resp)
{
    (void)client;
    (void)req;
    (void)resp;
    return 1;
}

static bool g_client_freed = false;

static void
counting_client_free(void *client)
{
    g_client_freed = true;
    sentry_free(client);
}

SENTRY_TEST(http_transport_new_creates_transport_via_factory)
{
    int call_count = 0;
    g_client_freed = false;

    sentry_transport_t *transport = sentry_http_transport_new(
        counting_factory, &call_count, noop_send_func, counting_client_free);

    TEST_CHECK(!!transport);
    TEST_CHECK_INT_EQUAL(call_count, 1);
    TEST_CHECK(!g_client_freed);

    sentry_transport_free(transport);
    TEST_CHECK(g_client_freed);
}

SENTRY_TEST(http_transport_new_null_factory_fails)
{
    int call_count = 0;
    sentry_transport_t *transport = sentry_http_transport_new(
        NULL, &call_count, noop_send_func, counting_client_free);
    TEST_CHECK(!transport);
}

SENTRY_TEST(http_transport_new_null_send_func_fails)
{
    int call_count = 0;
    sentry_transport_t *transport = sentry_http_transport_new(
        counting_factory, &call_count, NULL, counting_client_free);
    TEST_CHECK(!transport);
    // The factory must not have been called if `send_func` was already
    // known to be invalid.
    TEST_CHECK_INT_EQUAL(call_count, 0);
}

SENTRY_TEST(http_transport_new_factory_failure_returns_null)
{
    sentry_transport_t *transport = sentry_http_transport_new(
        failing_factory, NULL, noop_send_func, counting_client_free);
    TEST_CHECK(!transport);
}

SENTRY_TEST(http_transport_new_null_client_free_func_is_safe)
{
    sentry_transport_t *transport = sentry_http_transport_new(
        non_owning_factory, NULL, noop_send_func, NULL);
    TEST_CHECK(!!transport);
    // Must not crash freeing a transport with no client-free hook.
    sentry_transport_free(transport);
}

typedef struct {
    volatile long entered;
    volatile long release;
    volatile long fail;
    volatile long sent;
} blocking_client_t;

static int
blocking_send(void *_client, sentry_prepared_http_request_t *req,
    sentry_http_response_t *resp)
{
    (void)req;
    blocking_client_t *client = _client;
    sentry__atomic_store(&client->entered, 1);
    while (!sentry__atomic_fetch(&client->release)) {
        sleep_ms(1);
    }
    if (sentry__atomic_fetch(&client->fail)) {
        return false;
    }
    sentry__atomic_fetch_and_add(&client->sent, 1);
    resp->status_code = 200;
    return true;
}

static void
blocking_shutdown(void *_client)
{
    blocking_client_t *client = _client;
    sentry__atomic_store(&client->fail, 1);
    sentry__atomic_store(&client->release, 1);
}

static void
send_test_event(sentry_options_t *options)
{
    sentry_envelope_t *envelope = sentry__envelope_new(options);
    sentry_uuid_t event_id = sentry_uuid_new_v4();
    sentry__envelope_add_event(
        envelope, sentry__value_new_event_with_id(&event_id), NULL);
    sentry__transport_send_envelope(options->transport, envelope);
}

static void
write_test_event(const sentry_options_t *options, const sentry_path_t *run_path)
{
    sentry_envelope_t *envelope = sentry__envelope_new(options);
    TEST_ASSERT(!!envelope);
    sentry_uuid_t event_id = sentry_uuid_new_v4();
    sentry__envelope_add_event(
        envelope, sentry__value_new_event_with_id(&event_id), NULL);
    char *filename = sentry__uuid_as_filename(&event_id, ".envelope");
    sentry_path_t *path
        = filename ? sentry__path_join_str(run_path, filename) : NULL;
    sentry_free(filename);
    TEST_ASSERT(!!path);
    TEST_ASSERT(sentry_envelope_write_to_path(envelope, path) == 0);
    sentry_envelope_free(envelope);
    sentry__path_free(path);
}

// Holds the worker inside its first send, so every later envelope waits.
static void
start_blocked(sentry_options_t *options, blocking_client_t *client)
{
    sentry__path_remove_all(options->database_path);
    sentry_transport_t *transport
        = sentry__http_transport_new(client, blocking_send);
    TEST_ASSERT(!!transport);
    sentry__http_transport_set_shutdown_client(transport, blocking_shutdown);
    sentry_options_set_transport(options, transport);
    sentry_init(options);

    send_test_event(options);
    while (!sentry__atomic_fetch(&client->entered)) {
        sleep_ms(1);
    }
}

SENTRY_TEST(http_transport_queue_overflow)
{
    blocking_client_t client = { 0 };
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    // keep the discards in the counters rather than in a sent envelope
    sentry_options_set_send_client_reports(options, false);
    start_blocked(options, &client);
    sentry_client_report_t report;
    sentry__client_report_save(&report);

    for (int i = 0; i < 150; i++) {
        send_test_event(options);
    }

    // the cap is 100: the queue stops there and the other 50 are dropped
    TEST_CHECK_INT_EQUAL(
        sentry__http_transport_get_queued(options->transport), 100);
    TEST_CHECK(sentry__client_report_save(&report));
    TEST_CHECK_INT_EQUAL(report.counts[SENTRY_DISCARD_REASON_QUEUE_OVERFLOW]
                                      [SENTRY_DATA_CATEGORY_ERROR],
        50);

    sentry_envelope_t *envelope = sentry__envelope_new(NULL);
    sentry_envelope_item_t *item
        = sentry__envelope_add_client_report(envelope, &report);
    TEST_ASSERT(!!item);
    size_t payload_len = 0;
    const char *payload = sentry__envelope_item_get_payload(item, &payload_len);
    sentry_value_t value = sentry_value_from_json(payload, payload_len);
    sentry_value_t entry = sentry_value_get_by_index(
        sentry_value_get_by_key(value, "discarded_events"), 0);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(entry, "reason")),
        "queue_overflow");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(entry, "category")),
        "error");
    TEST_CHECK_INT_EQUAL(
        sentry_value_as_int32(sentry_value_get_by_key(entry, "quantity")), 50);
    sentry_value_decref(value);
    sentry_envelope_free(envelope);

    // the worker drains what it kept, and the queue takes envelopes again
    sentry__atomic_store(&client.release, 1);
    TEST_CHECK_INT_EQUAL(sentry_flush(5000), 0);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&client.sent), 101);
    TEST_CHECK_INT_EQUAL(
        sentry__http_transport_get_queued(options->transport), 0);
    send_test_event(options);
    TEST_CHECK_INT_EQUAL(sentry_flush(5000), 0);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&client.sent), 102);
    TEST_CHECK(!sentry__client_report_has_pending());

    sentry_close();
}

static int
count_envelopes(const sentry_path_t *dir)
{
    int count = 0;
    sentry_pathiter_t *iter = sentry__path_iter_directory(dir);
    const sentry_path_t *entry;
    while (iter && (entry = sentry__pathiter_next(iter)) != NULL) {
        if (sentry__path_ends_with(entry, ".envelope")) {
            count++;
        }
    }
    sentry__pathiter_free(iter);
    return count;
}

SENTRY_TEST(http_transport_startup_replay_bypasses_queue_cap)
{
    blocking_client_t client = { 0 };
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_send_client_reports(options, false);
    start_blocked(options, &client);

    sentry_path_t *old_run
        = sentry__path_join_str(options->database_path, "old.run");
    TEST_ASSERT(!!old_run);
    TEST_ASSERT(sentry__path_create_dir_all(old_run) == 0);
    for (int i = 0; i < 150; i++) {
        write_test_event(options, old_run);
    }
    TEST_CHECK_INT_EQUAL(count_envelopes(old_run), 150);

    sentry__process_run_envelopes(options, old_run);
    TEST_CHECK_INT_EQUAL(count_envelopes(old_run), 0);
    TEST_CHECK_INT_EQUAL(
        sentry__http_transport_get_queued(options->transport), 150);

    sentry__atomic_store(&client.release, 1);
    TEST_CHECK_INT_EQUAL(sentry_flush(5000), 0);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&client.sent), 151);
    TEST_CHECK_INT_EQUAL(
        sentry__http_transport_get_queued(options->transport), 0);

    sentry_close();
    sentry__path_remove_all(old_run);
    sentry__path_free(old_run);
}

SENTRY_TEST(http_transport_queue_dumped_at_shutdown)
{
    blocking_client_t client = { 0 };
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_options_set_http_retry(options, true);
    sentry_options_set_shutdown_timeout(options, 100);
    start_blocked(options, &client);

    for (int i = 0; i < 120; i++) {
        send_test_event(options);
    }
    TEST_CHECK_INT_EQUAL(
        sentry__http_transport_get_queued(options->transport), 100);

    // the send is still blocked at shutdown: the queue is written to the run
    // folder, and the interrupted send to the cache for retry
    sentry_path_t *run_path = sentry__path_clone(options->run->run_path);
    sentry_path_t *cache_path
        = sentry__path_join_str(options->database_path, "cache");
    TEST_CHECK_INT_EQUAL(sentry_close(), 100);
    TEST_CHECK_INT_EQUAL(count_envelopes(run_path), 100);
    TEST_CHECK_INT_EQUAL(count_envelopes(cache_path), 1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&client.sent), 0);

    // the next start sends them all, the dumped queue (which fits under the
    // cap) and the cached one by retry
    blocking_client_t next = { 0 };
    next.release = 1;
    SENTRY_TEST_OPTIONS_NEW(next_options);
    sentry_options_set_dsn(next_options, "https://foo@sentry.invalid/42");
    sentry_options_set_http_retry(next_options, true);
    sentry_transport_t *transport
        = sentry__http_transport_new(&next, blocking_send);
    TEST_ASSERT(!!transport);
    sentry_options_set_transport(next_options, transport);
    sentry_init(next_options);
    TEST_CHECK_INT_EQUAL(sentry_flush(5000), 0);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&next.sent), 101);
    TEST_CHECK_INT_EQUAL(count_envelopes(run_path), 0);
    TEST_CHECK_INT_EQUAL(count_envelopes(cache_path), 0);
    sentry_close();

    sentry__path_free(cache_path);
    sentry__path_free(run_path);
}
