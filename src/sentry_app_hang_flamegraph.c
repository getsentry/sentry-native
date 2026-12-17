#include "sentry_app_hang_flamegraph.h"

#include "sentry_alloc.h"
#include "sentry_json.h"
#include "sentry_logger.h"
#include "sentry_string.h"
#include "sentry_value.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(SENTRY_PLATFORM_WINDOWS)
#    include <windows.h>
#    define SENTRY_FLAMEGRAPH_MAP_PAGES
#elif defined(SENTRY_PLATFORM_UNIX) && !defined(SENTRY_PLATFORM_PS)
#    include <sys/mman.h>
#    if !defined(MAP_ANONYMOUS) && defined(SENTRY_PLATFORM_DARWIN)
#        define MAP_ANONYMOUS MAP_ANON
#    endif
#    define SENTRY_FLAMEGRAPH_MAP_PAGES
#endif

#define NONE UINT32_MAX

#define FIBONACCI_HASH_64 UINT64_C(0x9e3779b97f4a7c15)

typedef struct {
    uint32_t frame;
    uint32_t count;
    uint32_t first_child;
    uint32_t next_sibling;
} flamegraph_node_t;

struct sentry_app_hang_flamegraph_s {
    // `frames` is the start of the mapping that holds all three arrays.
    size_t mapping_size;
    // Distinct frame addresses, in the order they were first seen.
    uint64_t *frames;
    flamegraph_node_t *nodes;
    // Open-addressing hash table from address to frame index + 1, or 0 when
    // empty, so the zeroed pages of a new mapping need no reset.
    uint32_t *slots;
    uint32_t slot_mask;
    uint32_t max_frames;
    uint32_t max_nodes;
    uint32_t frame_count;
    uint32_t node_count;
    uint32_t first_root;
    size_t sample_count;
    bool truncated;
};

static void *
map_memory(size_t size)
{
#if defined(SENTRY_PLATFORM_WINDOWS)
    return VirtualAlloc(NULL, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#elif defined(SENTRY_FLAMEGRAPH_MAP_PAGES)
    void *ptr = mmap(
        NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return ptr == MAP_FAILED ? NULL : ptr;
#else
    // Zeroed, as the slots need: mapped pages already are.
    return sentry__calloc(1, size);
#endif
}

static void
unmap_memory(void *ptr, size_t size)
{
#if defined(SENTRY_PLATFORM_WINDOWS)
    (void)size;
    VirtualFree(ptr, 0, MEM_RELEASE);
#elif defined(SENTRY_FLAMEGRAPH_MAP_PAGES)
    munmap(ptr, size);
#else
    (void)size;
    sentry_free(ptr);
#endif
}

sentry_app_hang_flamegraph_t *
sentry__app_hang_flamegraph_new(size_t max_nodes, size_t max_frames)
{
    if (max_frames > SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES) {
        max_frames = SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES;
    }
    // Also keeps the indices, written as int32 JSON numbers, in range.
    if (max_nodes > SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES) {
        max_nodes = SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES;
    }
    if (max_nodes == 0 || max_frames == 0) {
        return NULL;
    }
    // At most half full, so a free slot always ends a probe.
    uint32_t slot_count = 16;
    while (slot_count < 2 * max_frames) {
        slot_count *= 2;
    }
    const size_t frames_size = max_frames * sizeof(uint64_t);
    const size_t nodes_size = max_nodes * sizeof(flamegraph_node_t);
    const size_t slots_size = slot_count * sizeof(uint32_t);
    const size_t size = frames_size + nodes_size + slots_size;

    sentry_app_hang_flamegraph_t *fg
        = SENTRY_MAKE(sentry_app_hang_flamegraph_t);
    if (!fg) {
        return NULL;
    }
    char *mapping = map_memory(size);
    if (!mapping) {
        SENTRY_WARNF("app-hang: failed to reserve %zu bytes for the "
                     "flamegraph",
            size);
        sentry_free(fg);
        return NULL;
    }
    fg->mapping_size = size;
    // The mapping is page- or malloc-aligned for the frames (8 bytes), and the
    // sizes before the nodes and slots are multiples of their 4-byte alignment,
    // so every section is aligned. Casting through `void *` tells the compiler.
    fg->frames = (uint64_t *)(void *)mapping;
    fg->nodes = (flamegraph_node_t *)(void *)(mapping + frames_size);
    fg->slots = (uint32_t *)(void *)(mapping + frames_size + nodes_size);
    fg->slot_mask = slot_count - 1;
    fg->max_frames = (uint32_t)max_frames;
    fg->max_nodes = (uint32_t)max_nodes;
    sentry__app_hang_flamegraph_clear(fg);
    return fg;
}

void
sentry__app_hang_flamegraph_free(sentry_app_hang_flamegraph_t *fg)
{
    if (!fg) {
        return;
    }
    unmap_memory(fg->frames, fg->mapping_size);
    sentry_free(fg);
}

void
sentry__app_hang_flamegraph_clear(sentry_app_hang_flamegraph_t *fg)
{
    if (!fg) {
        return;
    }
    // Only the slots must be reset: frames and nodes are written before they
    // are read. Slots are only written when a frame is added, so with no
    // frames they are still zero, and an unused flamegraph's pages are never
    // touched.
    if (fg->frame_count > 0) {
        memset(fg->slots, 0, ((size_t)fg->slot_mask + 1) * sizeof(uint32_t));
    }
    fg->frame_count = 0;
    fg->node_count = 0;
    fg->first_root = NONE;
    fg->sample_count = 0;
    fg->truncated = false;
}

static uint32_t
slot_of(const sentry_app_hang_flamegraph_t *fg, uint64_t addr)
{
    uint32_t slot
        = (uint32_t)((addr * FIBONACCI_HASH_64) >> 32) & fg->slot_mask;
    while (fg->slots[slot] != 0 && fg->frames[fg->slots[slot] - 1] != addr) {
        slot = (slot + 1) & fg->slot_mask;
    }
    return slot;
}

// Returns the child of `parent` (NONE: a root) for `addr`, adding the node and
// its frame if needed, or NONE when the tree is full.
static uint32_t
child_for(sentry_app_hang_flamegraph_t *fg, uint32_t parent, uint64_t addr)
{
    const uint32_t slot = slot_of(fg, addr);
    // An empty slot (0) wraps to NONE.
    uint32_t frame = fg->slots[slot] - 1;
    uint32_t *link
        = parent == NONE ? &fg->first_root : &fg->nodes[parent].first_child;
    if (frame != NONE) {
        for (uint32_t i = *link; i != NONE; i = fg->nodes[i].next_sibling) {
            if (fg->nodes[i].frame == frame) {
                return i;
            }
        }
    }
    // A new node, and maybe a new frame: check both limits before taking
    // either, so a full tree never holds frames that no node uses.
    if (fg->node_count == fg->max_nodes
        || (frame == NONE && fg->frame_count == fg->max_frames)) {
        return NONE;
    }
    if (frame == NONE) {
        frame = fg->frame_count++;
        fg->frames[frame] = addr;
        fg->slots[slot] = frame + 1;
    }
    const uint32_t node = fg->node_count++;
    fg->nodes[node].frame = frame;
    fg->nodes[node].count = 0;
    fg->nodes[node].first_child = NONE;
    fg->nodes[node].next_sibling = *link;
    *link = node;
    return node;
}

void
sentry__app_hang_flamegraph_add_sample(
    sentry_app_hang_flamegraph_t *fg, void *const *ips, size_t count)
{
    if (!fg || !ips) {
        return;
    }
    uint32_t parent = NONE;
    // Outermost frame first: the tree grows from the thread's entry point.
    for (size_t i = count; i-- > 0;) {
        const uint64_t addr = (uint64_t)(uintptr_t)ips[i];
        if (addr == 0) {
            continue;
        }
        const uint32_t node = child_for(fg, parent, addr);
        if (node == NONE) {
            fg->truncated = true;
            break;
        }
        fg->nodes[node].count++;
        parent = node;
    }
    if (parent != NONE) {
        fg->sample_count++;
    }
}

size_t
sentry__app_hang_flamegraph_sample_count(const sentry_app_hang_flamegraph_t *fg)
{
    return fg ? fg->sample_count : 0;
}

size_t
sentry__app_hang_flamegraph_node_count(const sentry_app_hang_flamegraph_t *fg)
{
    return fg ? fg->node_count : 0;
}

size_t
sentry__app_hang_flamegraph_frame_count(const sentry_app_hang_flamegraph_t *fg)
{
    return fg ? fg->frame_count : 0;
}

bool
sentry__app_hang_flamegraph_is_truncated(const sentry_app_hang_flamegraph_t *fg)
{
    return fg && fg->truncated;
}

typedef struct {
    uint64_t start;
    uint64_t end;
    sentry_value_t value;
    const char *path;
    bool in_app;
    bool used;
} module_range_t;

static uint64_t
value_as_size(sentry_value_t value)
{
    switch (sentry_value_get_type(value)) {
    case SENTRY_VALUE_TYPE_INT32:
        // Module finders store sizes up to 4 GiB as int32.
        return (uint32_t)sentry_value_as_int32(value);
    case SENTRY_VALUE_TYPE_INT64: {
        const int64_t size = sentry_value_as_int64(value);
        return size > 0 ? (uint64_t)size : 0;
    }
    case SENTRY_VALUE_TYPE_UINT64:
        return sentry_value_as_uint64(value);
    case SENTRY_VALUE_TYPE_DOUBLE: {
        const double size = sentry_value_as_double(value);
        return size > 0 ? (uint64_t)size : 0;
    }
    case SENTRY_VALUE_TYPE_NULL:
    case SENTRY_VALUE_TYPE_BOOL:
    case SENTRY_VALUE_TYPE_STRING:
    case SENTRY_VALUE_TYPE_LIST:
    case SENTRY_VALUE_TYPE_OBJECT:
    default:
        return 0;
    }
}

static const char *
file_name(const char *path)
{
    const char *name = path;
    for (const char *c = path; *c; c++) {
        if (*c == '/' || *c == '\\') {
            name = c + 1;
        }
    }
    return name;
}

// ASCII only, unlike `tolower`, which depends on the locale.
static char
ascii_lower(char c)
{
    return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
}

static bool
starts_with_ignore_case(const char *s, const char *prefix)
{
    for (; *prefix; s++, prefix++) {
        if (!*s || ascii_lower(*s) != ascii_lower(*prefix)) {
            return false;
        }
    }
    return true;
}

static bool
is_in_app(const char *path, const char *const *includes, size_t count)
{
    const char *name = file_name(path);
    for (size_t i = 0; i < count; i++) {
        if (includes[i] && includes[i][0]
            && starts_with_ignore_case(name, includes[i])) {
            return true;
        }
    }
    return false;
}

static int
compare_modules(const void *a, const void *b)
{
    const module_range_t *x = a;
    const module_range_t *y = b;
    return x->start < y->start ? -1 : x->start > y->start;
}

// Collects the modules with a known address range, sorted by start address.
static module_range_t *
collect_modules(sentry_value_t modules, const char *const *in_app_includes,
    size_t in_app_include_count, size_t *count_out)
{
    *count_out = 0;
    const size_t len = sentry_value_get_type(modules) == SENTRY_VALUE_TYPE_LIST
        ? sentry_value_get_length(modules)
        : 0;
    if (len == 0) {
        return NULL;
    }
    module_range_t *ranges = sentry_malloc(len * sizeof(module_range_t));
    if (!ranges) {
        return NULL;
    }
    size_t count = 0;
    for (size_t i = 0; i < len; i++) {
        sentry_value_t module = sentry_value_get_by_index(modules, i);
        const char *addr = sentry_value_as_string(
            sentry_value_get_by_key(module, "image_addr"));
        const uint64_t size
            = value_as_size(sentry_value_get_by_key(module, "image_size"));
        if (!addr[0] || size == 0) {
            continue;
        }
        const uint64_t start = (uint64_t)strtoull(addr, NULL, 0);
        const char *path = sentry_value_as_string(
            sentry_value_get_by_key(module, "code_file"));
        module_range_t *range = &ranges[count++];
        range->start = start;
        range->end = size > UINT64_MAX - start ? UINT64_MAX : start + size;
        range->value = module;
        range->path = path[0] ? path : NULL;
        range->in_app = range->path
            && is_in_app(range->path, in_app_includes, in_app_include_count);
        range->used = false;
    }
    qsort(ranges, count, sizeof(module_range_t), compare_modules);
    *count_out = count;
    return ranges;
}

static module_range_t *
find_module(module_range_t *ranges, size_t count, uint64_t addr)
{
    // The last module that starts at or before `addr`.
    size_t lo = 0;
    size_t hi = count;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (ranges[mid].start <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0 || addr >= ranges[lo - 1].end) {
        return NULL;
    }
    return &ranges[lo - 1];
}

static void
write_siblings(sentry_jsonwriter_t *jw, const sentry_app_hang_flamegraph_t *fg,
    uint32_t first)
{
    sentry__jsonwriter_write_list_start(jw);
    for (uint32_t i = first; i != NONE; i = fg->nodes[i].next_sibling) {
        sentry__jsonwriter_write_int32(jw, (int32_t)i);
    }
    sentry__jsonwriter_write_list_end(jw);
}

char *
sentry__app_hang_flamegraph_to_json(const sentry_app_hang_flamegraph_t *fg,
    uint64_t thread_id, sentry_value_t modules,
    const char *const *in_app_includes, size_t in_app_include_count,
    size_t *len_out)
{
    if (len_out) {
        *len_out = 0;
    }
    if (!fg || fg->sample_count == 0) {
        return NULL;
    }
    size_t module_count = 0;
    module_range_t *ranges = collect_modules(
        modules, in_app_includes, in_app_include_count, &module_count);

    sentry_jsonwriter_t *jw = sentry__jsonwriter_new_sb(NULL);
    if (!jw) {
        sentry_free(ranges);
        return NULL;
    }
    sentry__jsonwriter_write_object_start(jw);
    sentry__jsonwriter_write_key(jw, "version");
    sentry__jsonwriter_write_str(jw, "1");
    sentry__jsonwriter_write_key(jw, "platform");
    sentry__jsonwriter_write_str(jw, "native");

    sentry__jsonwriter_write_key(jw, "frames");
    sentry__jsonwriter_write_list_start(jw);
    for (uint32_t i = 0; i < fg->frame_count; i++) {
        char addr[32];
        sentry__addr_to_string(addr, sizeof(addr), fg->frames[i]);
        sentry__jsonwriter_write_object_start(jw);
        sentry__jsonwriter_write_key(jw, "instruction_addr");
        sentry__jsonwriter_write_str(jw, addr);
        module_range_t *module
            = find_module(ranges, module_count, fg->frames[i]);
        if (module) {
            module->used = true;
            if (module->path) {
                sentry__jsonwriter_write_key(jw, "package");
                sentry__jsonwriter_write_str(jw, module->path);
            }
            if (in_app_include_count > 0) {
                sentry__jsonwriter_write_key(jw, "in_app");
                sentry__jsonwriter_write_bool(jw, module->in_app);
            }
        }
        sentry__jsonwriter_write_object_end(jw);
    }
    sentry__jsonwriter_write_list_end(jw);

    sentry__jsonwriter_write_key(jw, "nodes");
    sentry__jsonwriter_write_list_start(jw);
    for (uint32_t i = 0; i < fg->node_count; i++) {
        const flamegraph_node_t *node = &fg->nodes[i];
        sentry__jsonwriter_write_object_start(jw);
        sentry__jsonwriter_write_key(jw, "frame_id");
        sentry__jsonwriter_write_int32(jw, (int32_t)node->frame);
        sentry__jsonwriter_write_key(jw, "sample_count");
        sentry__jsonwriter_write_int64(jw, (int64_t)node->count);
        if (node->first_child != NONE) {
            sentry__jsonwriter_write_key(jw, "children");
            write_siblings(jw, fg, node->first_child);
        }
        sentry__jsonwriter_write_object_end(jw);
    }
    sentry__jsonwriter_write_list_end(jw);

    // Sentry expects the thread id as a string.
    char tid[32];
    snprintf(tid, sizeof(tid), "%llu", (unsigned long long)thread_id);
    sentry__jsonwriter_write_key(jw, "trees");
    sentry__jsonwriter_write_list_start(jw);
    sentry__jsonwriter_write_object_start(jw);
    sentry__jsonwriter_write_key(jw, "thread_id");
    sentry__jsonwriter_write_str(jw, tid);
    sentry__jsonwriter_write_key(jw, "thread_attributed");
    sentry__jsonwriter_write_bool(jw, true);
    sentry__jsonwriter_write_key(jw, "roots");
    write_siblings(jw, fg, fg->first_root);
    sentry__jsonwriter_write_object_end(jw);
    sentry__jsonwriter_write_list_end(jw);

    sentry__jsonwriter_write_key(jw, "debug_meta");
    sentry__jsonwriter_write_object_start(jw);
    sentry__jsonwriter_write_key(jw, "images");
    sentry__jsonwriter_write_list_start(jw);
    for (size_t i = 0; i < module_count; i++) {
        if (ranges[i].used
            && !sentry_value_is_null(
                sentry_value_get_by_key(ranges[i].value, "debug_id"))) {
            sentry__jsonwriter_write_value(jw, ranges[i].value);
        }
    }
    sentry__jsonwriter_write_list_end(jw);
    sentry__jsonwriter_write_object_end(jw);

    sentry__jsonwriter_write_object_end(jw);
    sentry_free(ranges);
    return sentry__jsonwriter_into_string(jw, len_out);
}
