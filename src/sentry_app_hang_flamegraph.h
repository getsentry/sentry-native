#ifndef SENTRY_APP_HANG_FLAMEGRAPH_H_INCLUDED
#define SENTRY_APP_HANG_FLAMEGRAPH_H_INCLUDED

#include "sentry_boot.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * The call tree of one hung thread, built from repeated stack samples and sent
 * as a `flamegraph.json` attachment (type `event.flamegraph`).
 *
 * All memory is reserved by `sentry__app_hang_flamegraph_new`. Adding a sample
 * neither allocates nor takes a lock, so it is safe while the sampled thread
 * may hold the allocator lock. Serializing allocates, and must only run once
 * sampling is over.
 *
 * A tree is not thread-safe: only one thread (the watchdog) may use it.
 */
typedef struct sentry_app_hang_flamegraph_s sentry_app_hang_flamegraph_t;

/**
 * Sentry symbolicates at most this many frames of a flamegraph, so a tree never
 * holds more distinct frames than this.
 */
#define SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES 2500

/**
 * Sentry skips a flamegraph that has more than 100,000 nodes once inline
 * frames are expanded into nodes of their own during symbolication. Half of
 * that leaves room for them.
 */
#define SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES 50000

/**
 * Reserves a tree for at most `max_nodes` nodes (capped at
 * `SENTRY_APP_HANG_FLAMEGRAPH_MAX_NODES`) and `max_frames` distinct frames
 * (capped at `SENTRY_APP_HANG_FLAMEGRAPH_MAX_FRAMES`). The memory is mapped
 * once; on most platforms only the pages that are used take up real memory.
 * Returns NULL on failure or when either limit is 0.
 */
sentry_app_hang_flamegraph_t *sentry__app_hang_flamegraph_new(
    size_t max_nodes, size_t max_frames);

/**
 * Releases the tree and its memory. Accepts NULL.
 */
void sentry__app_hang_flamegraph_free(sentry_app_hang_flamegraph_t *fg);

/**
 * Empties the tree for the next hang. Does not allocate.
 */
void sentry__app_hang_flamegraph_clear(sentry_app_hang_flamegraph_t *fg);

/**
 * Merges one sample into the tree. `ips` holds the instruction pointers of the
 * sampled thread, innermost first, as `sentry__thread_stackwalk` returns them.
 *
 * Addresses are kept as captured: the innermost one is the interrupted
 * instruction, the others are return addresses. This is the convention Relay
 * expects (as in the Cocoa SDK): it adjusts return addresses when it builds
 * the event's stack trace from the flamegraph.
 *
 * When the tree runs out of nodes or frames, the sample is cut at that depth
 * and the tree is marked truncated. The frames above the cut still count the
 * sample, so time spent deeper shows up as time in the last frame kept. Does
 * not allocate or lock.
 */
void sentry__app_hang_flamegraph_add_sample(
    sentry_app_hang_flamegraph_t *fg, void *const *ips, size_t count);

/**
 * Number of samples merged into the tree.
 */
size_t sentry__app_hang_flamegraph_sample_count(
    const sentry_app_hang_flamegraph_t *fg);

/**
 * Number of nodes and distinct frames in the tree.
 */
size_t sentry__app_hang_flamegraph_node_count(
    const sentry_app_hang_flamegraph_t *fg);
size_t sentry__app_hang_flamegraph_frame_count(
    const sentry_app_hang_flamegraph_t *fg);

/**
 * Whether a sample was cut because the tree was full.
 */
bool sentry__app_hang_flamegraph_is_truncated(
    const sentry_app_hang_flamegraph_t *fg);

/**
 * Serializes the tree as a flamegraph payload: format version "1", platform
 * "native", one tree attributed to `thread_id`.
 *
 * `modules` is a module list as returned by `sentry_get_modules_list()`. It
 * gives each frame its `package`, and only the modules that frames reference
 * are written to `debug_meta`, if they have a `debug_id`.
 *
 * A frame is `in_app` when the file name of its module equals
 * `executable_name`, ignoring case. Without a name, no frame gets `in_app`.
 *
 * Returns a string to free with `sentry_free`, or NULL when the tree has no
 * samples or serializing fails. Allocates: call only after sampling.
 */
char *sentry__app_hang_flamegraph_to_json(
    const sentry_app_hang_flamegraph_t *fg, uint64_t thread_id,
    sentry_value_t modules, const char *executable_name, size_t *len_out);

/**
 * Whether Sentry can symbolicate frames in `module`: it drops images without a
 * `debug_id`, and Relay's `rel:N` frame indices must count the same list as
 * Sentry, so the event and the flamegraph leave those images out.
 */
bool sentry__app_hang_module_has_debug_id(sentry_value_t module);

#endif
