#include "sentry_app_hang_flamegraph.h"
#include "sentry_testsupport.h"

#include <stdio.h>
#include <string.h>

#define IP(addr) ((void *)(uintptr_t)(addr))

static sentry_value_t
flamegraph_value(const sentry_app_hang_flamegraph_t *fg, uint64_t thread_id,
    sentry_value_t modules, const char *const *includes, size_t include_count)
{
    size_t len = 0;
    char *json = sentry__app_hang_flamegraph_to_json(
        fg, thread_id, modules, includes, include_count, &len);
    if (!json) {
        return sentry_value_new_null();
    }
    sentry_value_t value = sentry_value_from_json(json, len);
    sentry_free(json);
    return value;
}

static sentry_value_t
node_at(sentry_value_t graph, sentry_value_t index)
{
    return sentry_value_get_by_index(sentry_value_get_by_key(graph, "nodes"),
        (size_t)sentry_value_as_int32(index));
}

static const char *
node_addr(sentry_value_t graph, sentry_value_t node)
{
    sentry_value_t frame
        = sentry_value_get_by_index(sentry_value_get_by_key(graph, "frames"),
            (size_t)sentry_value_as_int32(
                sentry_value_get_by_key(node, "frame_id")));
    return sentry_value_as_string(
        sentry_value_get_by_key(frame, "instruction_addr"));
}

static int32_t
node_count(sentry_value_t node)
{
    return sentry_value_as_int32(sentry_value_get_by_key(node, "sample_count"));
}

// The node in `indices` (a list of node indices) whose frame has `addr`.
static sentry_value_t
find_node(sentry_value_t graph, sentry_value_t indices, const char *addr)
{
    for (size_t i = 0; i < sentry_value_get_length(indices); i++) {
        sentry_value_t node
            = node_at(graph, sentry_value_get_by_index(indices, i));
        if (strcmp(node_addr(graph, node), addr) == 0) {
            return node;
        }
    }
    return sentry_value_new_null();
}

static sentry_value_t
roots(sentry_value_t graph)
{
    return sentry_value_get_by_key(
        sentry_value_get_by_index(sentry_value_get_by_key(graph, "trees"), 0),
        "roots");
}

// The checks Sentry applies to a flamegraph attachment.
static void
check_valid(sentry_value_t graph)
{
    sentry_value_t frames = sentry_value_get_by_key(graph, "frames");
    sentry_value_t nodes = sentry_value_get_by_key(graph, "nodes");
    TEST_CHECK(sentry_value_get_length(frames) > 0);
    TEST_CHECK(sentry_value_get_length(nodes) > 0);
    TEST_CHECK(sentry_value_get_length(roots(graph)) > 0);
    for (size_t i = 0; i < sentry_value_get_length(roots(graph)); i++) {
        const int32_t root
            = sentry_value_as_int32(sentry_value_get_by_index(roots(graph), i));
        TEST_CHECK(root >= 0 && root < (int32_t)sentry_value_get_length(nodes));
    }
    for (size_t i = 0; i < sentry_value_get_length(nodes); i++) {
        sentry_value_t node = sentry_value_get_by_index(nodes, i);
        const int32_t frame_id
            = sentry_value_as_int32(sentry_value_get_by_key(node, "frame_id"));
        TEST_CHECK(frame_id >= 0
            && frame_id < (int32_t)sentry_value_get_length(frames));
        TEST_CHECK(node_count(node) >= 1);
        sentry_value_t children = sentry_value_get_by_key(node, "children");
        int64_t sum = 0;
        for (size_t c = 0; c < sentry_value_get_length(children); c++) {
            sentry_value_t index = sentry_value_get_by_index(children, c);
            TEST_CHECK(sentry_value_as_int32(index) >= 0
                && sentry_value_as_int32(index)
                    < (int32_t)sentry_value_get_length(nodes));
            sum += node_count(node_at(graph, index));
        }
        TEST_CHECK(sum <= node_count(node));
    }
}

SENTRY_TEST(app_hang_flamegraph_invalid_limits)
{
    TEST_CHECK(!sentry__app_hang_flamegraph_new(0, 10));
    TEST_CHECK(!sentry__app_hang_flamegraph_new(10, 0));
    sentry__app_hang_flamegraph_free(NULL);
    sentry__app_hang_flamegraph_clear(NULL);
    sentry__app_hang_flamegraph_add_sample(NULL, NULL, 0);
    TEST_CHECK(!sentry__app_hang_flamegraph_to_json(
        NULL, 1, sentry_value_new_null(), NULL, 0, NULL));
}

SENTRY_TEST(app_hang_flamegraph_merges_samples)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(64, 64);
    TEST_ASSERT(!!fg);

    // Innermost first. Both samples share main (0x3001) -> run (0x2001).
    void *a[] = { IP(0x1000), IP(0x2001), IP(0x3001) };
    void *b[] = { IP(0x1100), IP(0x2001), IP(0x3001) };
    sentry__app_hang_flamegraph_add_sample(fg, a, 3);
    sentry__app_hang_flamegraph_add_sample(fg, a, 3);
    sentry__app_hang_flamegraph_add_sample(fg, b, 3);

    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg), 3);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_node_count(fg), 4);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg), 4);
    TEST_CHECK(!sentry__app_hang_flamegraph_is_truncated(fg));

    sentry_value_t graph
        = flamegraph_value(fg, 1, sentry_value_new_null(), NULL, 0);
    check_valid(graph);
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(roots(graph)), 1);
    sentry_value_t main_node = find_node(graph, roots(graph), "0x3001");
    TEST_CHECK_INT_EQUAL(node_count(main_node), 3);
    sentry_value_t run = find_node(
        graph, sentry_value_get_by_key(main_node, "children"), "0x2001");
    TEST_CHECK_INT_EQUAL(node_count(run), 3);
    sentry_value_t leaves = sentry_value_get_by_key(run, "children");
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(leaves), 2);
    TEST_CHECK_INT_EQUAL(node_count(find_node(graph, leaves, "0x1000")), 2);
    TEST_CHECK_INT_EQUAL(node_count(find_node(graph, leaves, "0x1100")), 1);

    sentry_value_decref(graph);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_recursion)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(64, 64);
    TEST_ASSERT(!!fg);

    // A function that calls itself: one frame, a chain of three nodes.
    void *ips[] = { IP(0x1001), IP(0x1001), IP(0x1001) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 3);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_node_count(fg), 3);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg), 1);

    sentry_value_t graph
        = flamegraph_value(fg, 1, sentry_value_new_null(), NULL, 0);
    check_valid(graph);
    sentry_value_decref(graph);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_ignores_empty_samples)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(8, 8);
    TEST_ASSERT(!!fg);
    // A stackwalk that found nothing usable: only null addresses, or none.
    void *nulls[] = { IP(0), IP(0) };
    sentry__app_hang_flamegraph_add_sample(fg, nulls, 2);
    sentry__app_hang_flamegraph_add_sample(fg, nulls, 0);

    // Not samples: the sampling loop keeps trying, and nothing is sent.
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg), 0);
    size_t len = 1;
    TEST_CHECK(!sentry__app_hang_flamegraph_to_json(
        fg, 1, sentry_value_new_null(), NULL, 0, &len));
    TEST_CHECK_INT_EQUAL(len, 0);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_keeps_raw_addresses)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(8, 8);
    TEST_ASSERT(!!fg);

    void *ips[] = { IP(0x1000), IP(0x2000), IP(0) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 3);

    sentry_value_t graph
        = flamegraph_value(fg, 1, sentry_value_new_null(), NULL, 0);
    sentry_value_t frames = sentry_value_get_by_key(graph, "frames");
    // The null address is skipped.
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(frames), 2);
    sentry_value_t root
        = node_at(graph, sentry_value_get_by_index(roots(graph), 0));
    // Return addresses are not adjusted: Relay does that.
    TEST_CHECK_STRING_EQUAL(node_addr(graph, root), "0x2000");
    sentry_value_t leaf = node_at(graph,
        sentry_value_get_by_index(
            sentry_value_get_by_key(root, "children"), 0));
    TEST_CHECK_STRING_EQUAL(node_addr(graph, leaf), "0x1000");

    sentry_value_decref(graph);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_truncates_at_node_limit)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(2, 8);
    TEST_ASSERT(!!fg);

    void *ips[] = { IP(0x1000), IP(0x2001), IP(0x3001) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 3);
    TEST_CHECK(sentry__app_hang_flamegraph_is_truncated(fg));
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_node_count(fg), 2);
    // No frame without a node.
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg), 2);
    // The outer frames are kept and still count the sample.
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg), 1);

    // Known paths keep counting once the tree is full.
    void *outer[] = { IP(0x2001), IP(0x3001) };
    sentry__app_hang_flamegraph_add_sample(fg, outer, 2);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg), 2);

    sentry_value_t graph
        = flamegraph_value(fg, 1, sentry_value_new_null(), NULL, 0);
    check_valid(graph);
    TEST_CHECK_INT_EQUAL(
        node_count(find_node(graph, roots(graph), "0x3001")), 2);
    sentry_value_decref(graph);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_caps_nodes)
{
    // More nodes than Sentry can expand are never reserved.
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(
        4 * SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES, 1000);
    TEST_ASSERT(!!fg);
    // Each sample adds 128 nodes: a new root, then frames shared by all
    // samples but under that root.
    void *ips[128];
    for (size_t depth = 0; depth < 127; depth++) {
        ips[depth] = IP(0x100000 + depth);
    }
    const size_t samples = SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES / 128 + 10;
    for (size_t i = 0; i < samples; i++) {
        ips[127] = IP(0x900000 + i);
        sentry__app_hang_flamegraph_add_sample(fg, ips, 128);
    }
    TEST_CHECK(sentry__app_hang_flamegraph_is_truncated(fg));
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_node_count(fg),
        SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_truncates_deep_in_a_stack)
{
    // The frame limit is reached in the middle of a stack: the outer frames
    // are kept, the rest of the sample is dropped.
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(64, 3);
    TEST_ASSERT(!!fg);
    void *ips[] = { IP(0x1000), IP(0x1100), IP(0x2001), IP(0x3001) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 4);
    TEST_CHECK(sentry__app_hang_flamegraph_is_truncated(fg));
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg), 3);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_node_count(fg), 3);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg), 1);

    sentry_value_t graph
        = flamegraph_value(fg, 1, sentry_value_new_null(), NULL, 0);
    check_valid(graph);
    sentry_value_t outer = find_node(graph, roots(graph), "0x3001");
    sentry_value_t middle = find_node(
        graph, sentry_value_get_by_key(outer, "children"), "0x2001");
    sentry_value_t inner = find_node(
        graph, sentry_value_get_by_key(middle, "children"), "0x1100");
    TEST_CHECK_INT_EQUAL(node_count(inner), 1);
    TEST_CHECK(
        sentry_value_is_null(sentry_value_get_by_key(inner, "children")));
    sentry_value_decref(graph);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_truncates_at_frame_limit)
{
    // More frames than Sentry symbolicates are refused.
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(
        4 * SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES,
        2 * SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES);
    TEST_ASSERT(!!fg);

    for (uintptr_t i = 0; i < SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES + 100;
        i++) {
        void *ips[] = { IP(0x10000 + i * 16) };
        sentry__app_hang_flamegraph_add_sample(fg, ips, 1);
    }
    TEST_CHECK(sentry__app_hang_flamegraph_is_truncated(fg));
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg),
        SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg),
        SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES);

    // A frame that is already known is still found once the table is full.
    void *known[] = { IP(0x10000) };
    sentry__app_hang_flamegraph_add_sample(fg, known, 1);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg),
        SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES + 1);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_clear)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(1, 1);
    TEST_ASSERT(!!fg);

    void *ips[] = { IP(0x1000), IP(0x2001) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 2);
    TEST_CHECK(sentry__app_hang_flamegraph_is_truncated(fg));

    sentry__app_hang_flamegraph_clear(fg);
    TEST_CHECK(!sentry__app_hang_flamegraph_is_truncated(fg));
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_sample_count(fg), 0);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_node_count(fg), 0);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg), 0);
    // An empty tree is not serialized.
    size_t len = 1;
    TEST_CHECK(!sentry__app_hang_flamegraph_to_json(
        fg, 1, sentry_value_new_null(), NULL, 0, &len));
    TEST_CHECK_INT_EQUAL(len, 0);

    // The old frame is gone from the lookup table too: the same address is
    // added as a new frame, not found in a stale slot.
    void *again[] = { IP(0x2001) };
    sentry__app_hang_flamegraph_add_sample(fg, again, 1);
    TEST_CHECK_INT_EQUAL(sentry__app_hang_flamegraph_frame_count(fg), 1);
    sentry_value_t graph
        = flamegraph_value(fg, 1, sentry_value_new_null(), NULL, 0);
    TEST_CHECK_STRING_EQUAL(
        node_addr(graph, find_node(graph, roots(graph), "0x2001")), "0x2001");
    sentry_value_decref(graph);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_json_shape)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(8, 8);
    TEST_ASSERT(!!fg);
    void *ips[] = { IP(0x1000), IP(0x2001) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 2);

    size_t len = 0;
    char *json = sentry__app_hang_flamegraph_to_json(
        fg, 12345678901ull, sentry_value_new_null(), NULL, 0, &len);
    TEST_ASSERT(!!json);
    TEST_CHECK_INT_EQUAL(len, strlen(json));
    TEST_CHECK_STRING_EQUAL(json,
        "{\"version\":\"1\",\"platform\":\"native\","
        "\"frames\":[{\"instruction_addr\":\"0x2001\"},"
        "{\"instruction_addr\":\"0x1000\"}],"
        "\"nodes\":[{\"frame_id\":0,\"sample_count\":1,\"children\":[1]},"
        "{\"frame_id\":1,\"sample_count\":1}],"
        "\"trees\":[{\"thread_id\":\"12345678901\","
        "\"thread_attributed\":true,\"roots\":[0]}],"
        "\"debug_meta\":{\"images\":[]}}");
    sentry_free(json);
    sentry__app_hang_flamegraph_free(fg);
}

static sentry_value_t
make_module(const char *code_file, uint64_t addr, int32_t size)
{
    sentry_value_t module = sentry_value_new_object();
    sentry_value_set_by_key(module, "type", sentry_value_new_string("elf"));
    sentry_value_set_by_key(
        module, "code_file", sentry_value_new_string(code_file));
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)addr);
    sentry_value_set_by_key(module, "image_addr", sentry_value_new_string(buf));
    sentry_value_set_by_key(module, "image_size", sentry_value_new_int32(size));
    sentry_value_set_by_key(module, "debug_id",
        sentry_value_new_string("00000000-0000-0000-0000-000000000001-1"));
    return module;
}

SENTRY_TEST(app_hang_flamegraph_omits_images_without_debug_id)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(8, 8);
    TEST_ASSERT(!!fg);
    void *ips[] = { IP(0x1000), IP(0x2000) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 2);

    sentry_value_t modules = sentry_value_new_list();
    sentry_value_append(
        modules, make_module("/opt/game/MyGame", 0x1000, 0x1000));
    sentry_value_t libc
        = make_module("/lib/x86_64-linux-gnu/libc.so.6", 0x2000, 0x1000);
    sentry_value_remove_by_key(libc, "debug_id");
    sentry_value_append(modules, libc);

    sentry_value_t graph = flamegraph_value(fg, 1, modules, NULL, 0);
    check_valid(graph);
    // Frames in a module without a debug ID keep their package, but the module
    // itself is omitted from the symbolication images.
    sentry_value_t frames = sentry_value_get_by_key(graph, "frames");
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(frames), 2);
    for (size_t i = 0; i < sentry_value_get_length(frames); i++) {
        sentry_value_t frame = sentry_value_get_by_index(frames, i);
        TEST_CHECK(
            !sentry_value_is_null(sentry_value_get_by_key(frame, "package")));
    }
    sentry_value_t images = sentry_value_get_by_key(
        sentry_value_get_by_key(graph, "debug_meta"), "images");
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(images), 1);
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(images, 0), "code_file")),
        "/opt/game/MyGame");
    sentry_value_decref(graph);
    sentry_value_decref(modules);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_module_edges)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(8, 8);
    TEST_ASSERT(!!fg);
    // MyGame's first and last byte, the byte after it, and libc's first byte.
    void *ips[] = { IP(0x10000), IP(0x10FFF), IP(0x11000), IP(0x12000) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 4);

    sentry_value_t modules = sentry_value_new_list();
    sentry_value_append(
        modules, make_module("/opt/game/MyGame", 0x10000, 0x1000));
    sentry_value_append(modules,
        make_module("/lib/x86_64-linux-gnu/libc.so.6", 0x12000, 0x1000));

    sentry_value_t graph = flamegraph_value(fg, 1, modules, NULL, 0);
    check_valid(graph);
    sentry_value_t frames = sentry_value_get_by_key(graph, "frames");
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(frames), 4);
    for (size_t i = 0; i < sentry_value_get_length(frames); i++) {
        sentry_value_t frame = sentry_value_get_by_index(frames, i);
        const char *addr = sentry_value_as_string(
            sentry_value_get_by_key(frame, "instruction_addr"));
        sentry_value_t package = sentry_value_get_by_key(frame, "package");
        TEST_MSG("frame %s", addr);
        if (strcmp(addr, "0x10000") == 0 || strcmp(addr, "0x10fff") == 0) {
            TEST_CHECK_STRING_EQUAL(
                sentry_value_as_string(package), "/opt/game/MyGame");
        } else if (strcmp(addr, "0x12000") == 0) {
            TEST_CHECK_STRING_EQUAL(sentry_value_as_string(package),
                "/lib/x86_64-linux-gnu/libc.so.6");
        } else {
            // One past MyGame's last byte, before libc: no module.
            TEST_CHECK_STRING_EQUAL(addr, "0x11000");
            TEST_CHECK(sentry_value_is_null(package));
        }
    }
    sentry_value_decref(graph);
    sentry_value_decref(modules);
    sentry__app_hang_flamegraph_free(fg);
}

SENTRY_TEST(app_hang_flamegraph_in_app_and_package)
{
    sentry_app_hang_flamegraph_t *fg = sentry__app_hang_flamegraph_new(8, 8);
    TEST_ASSERT(!!fg);
    // libc <- game kit <- game <- launcher (Windows path), plus one unknown
    // caller.
    void *ips[]
        = { IP(0x20010), IP(0x50011), IP(0x10011), IP(0x30011), IP(0x90011) };
    sentry__app_hang_flamegraph_add_sample(fg, ips, 5);

    sentry_value_t modules = sentry_value_new_list();
    sentry_value_append(
        modules, make_module("/usr/lib/libunused.so", 0x40000, 0x1000));
    sentry_value_append(
        modules, make_module("/opt/game/MyGame", 0x10000, 0x1000));
    sentry_value_append(modules,
        make_module("/lib/x86_64-linux-gnu/libc.so.6", 0x20000, 0x1000));
    sentry_value_append(modules,
        make_module("C:\\Games\\mygame-launcher.exe", 0x30000, 0x1000));
    sentry_value_append(
        modules, make_module("/opt/game/MyGameKit.so", 0x50000, 0x1000));

    // Whole file names, ignoring case: MyGameKit.so only shares a prefix.
    const char *includes[] = { "MYGAME", "MyGame-Launcher.EXE" };
    sentry_value_t graph = flamegraph_value(fg, 1, modules, includes, 2);
    check_valid(graph);
    sentry_value_t frames = sentry_value_get_by_key(graph, "frames");
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(frames), 5);
    for (size_t i = 0; i < sentry_value_get_length(frames); i++) {
        sentry_value_t frame = sentry_value_get_by_index(frames, i);
        const char *addr = sentry_value_as_string(
            sentry_value_get_by_key(frame, "instruction_addr"));
        const char *package
            = sentry_value_as_string(sentry_value_get_by_key(frame, "package"));
        sentry_value_t in_app = sentry_value_get_by_key(frame, "in_app");
        if (strcmp(addr, "0x20010") == 0) {
            TEST_CHECK_STRING_EQUAL(package, "/lib/x86_64-linux-gnu/libc.so.6");
            TEST_CHECK(!sentry_value_is_true(in_app));
            TEST_CHECK(!sentry_value_is_null(in_app));
        } else if (strcmp(addr, "0x10011") == 0) {
            TEST_CHECK_STRING_EQUAL(package, "/opt/game/MyGame");
            TEST_CHECK(sentry_value_is_true(in_app));
        } else if (strcmp(addr, "0x30011") == 0) {
            TEST_CHECK_STRING_EQUAL(package, "C:\\Games\\mygame-launcher.exe");
            TEST_CHECK(sentry_value_is_true(in_app));
        } else if (strcmp(addr, "0x50011") == 0) {
            TEST_CHECK_STRING_EQUAL(package, "/opt/game/MyGameKit.so");
            TEST_CHECK(!sentry_value_is_true(in_app));
            TEST_CHECK(!sentry_value_is_null(in_app));
        } else {
            // Outside every module: no package, no in_app.
            TEST_CHECK_STRING_EQUAL(addr, "0x90011");
            TEST_CHECK(sentry_value_is_null(
                sentry_value_get_by_key(frame, "package")));
            TEST_CHECK(sentry_value_is_null(in_app));
        }
    }
    // Only the modules that frames use.
    sentry_value_t images = sentry_value_get_by_key(
        sentry_value_get_by_key(graph, "debug_meta"), "images");
    TEST_CHECK_INT_EQUAL(sentry_value_get_length(images), 4);
    for (size_t i = 0; i < sentry_value_get_length(images); i++) {
        TEST_CHECK(
            strcmp(sentry_value_as_string(sentry_value_get_by_key(
                       sentry_value_get_by_index(images, i), "code_file")),
                "/usr/lib/libunused.so")
            != 0);
    }
    sentry_value_decref(graph);

    // Without includes, frames get their package but no in_app.
    graph = flamegraph_value(fg, 1, modules, NULL, 0);
    frames = sentry_value_get_by_key(graph, "frames");
    for (size_t i = 0; i < sentry_value_get_length(frames); i++) {
        TEST_CHECK(sentry_value_is_null(sentry_value_get_by_key(
            sentry_value_get_by_index(frames, i), "in_app")));
    }
    sentry_value_decref(graph);

    sentry_value_decref(modules);
    sentry__app_hang_flamegraph_free(fg);
}
