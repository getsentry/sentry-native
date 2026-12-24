#include "sentry_crash_daemon.h"

#include "minidump/sentry_minidump_writer.h"
#include "sentry_alloc.h"
#include "sentry_attachment.h"
#include "sentry_core.h"
#include "sentry_crash_handler.h"
#include "sentry_crash_ipc.h"
#include "sentry_database.h"
#include "sentry_elf.h"
#include "sentry_envelope.h"
#include "sentry_json.h"
#include "sentry_logger.h"
#include "sentry_options.h"
#include "sentry_os.h"
#include "sentry_path.h"
#include "sentry_process.h"
#include "sentry_screenshot.h"
#include "sentry_session_replay.h"
#include "sentry_string.h"
#include "sentry_symbolizer.h"
#include "sentry_sync.h"
#include "sentry_transport.h"
#include "sentry_unix_pageallocator.h"
#include "sentry_utils.h"
#include "sentry_uuid.h"
#include "sentry_value.h"
#include "transports/sentry_http_transport.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(SENTRY_PLATFORM_UNIX)
#    include <dirent.h>
#    include <dlfcn.h>
#    include <errno.h>
#    include <fcntl.h>
#    include <inttypes.h>
#    include <signal.h>
#    include <sys/mman.h>
#    include <sys/stat.h>
#    include <sys/types.h>
#    include <sys/uio.h>
#    include <sys/wait.h>
#    include <unistd.h>
#    if defined(SENTRY_PLATFORM_MACOS)
#        include <crt_externs.h>
#        include <mach-o/dyld.h>
#        include <spawn.h>
#    endif
#    if defined(SENTRY_PLATFORM_LINUX)
#        include "unwinder/sentry_unwinder.h"
#    endif
#    if defined(SENTRY_PLATFORM_ANDROID)
#        include <sys/system_properties.h>
#    endif
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
/**
 * Read one logical line of `/proc/<pid>/maps`. A pathname longer than the
 * buffer is truncated, and the rest of that line is consumed rather than
 * handed to the next `fgets` as if it were a mapping of its own.
 */
static bool
read_maps_line(FILE *f, char *line, size_t size)
{
    if (!fgets(line, size, f)) {
        return false;
    }
    size_t len = strlen(line);
    if (len > 0 && line[len - 1] == '\n') {
        return true;
    }
    int c;
    while ((c = fgetc(f)) != EOF && c != '\n') { }
    return true;
}
#    endif
#    if defined(__arm__)
/**
 * Every mapping of the crashed process, with its permission bits, recorded
 * by `vma_capture` immediately after a thread's stack bytes have been copied
 * out. Unlike the module inventory this includes anonymous and special
 * mappings, so the ARM32 frame-pointer walk can answer "is this a return
 * address" (executable, not writable) and "is this a saved frame pointer"
 * (writable, above the current frame) without guessing. It is read after
 * the stack copy on purpose: only the crashing thread is stopped while the
 * daemon works, so the freshest view of the mappings is the one taken next
 * to the bytes it will be asked about. `g_vma_complete` is true only when
 * the whole file was read and recorded.
 * ARM32 only: nothing else consumes it, so nothing else pays for it.
 */
typedef struct {
    uint64_t start;
    uint64_t end;
    bool write;
    bool exec;
} vma_range_t;
// per daemon thread, the Android crash service hosts several in one process
static __thread vma_range_t *g_vmas = NULL;
static __thread size_t g_vma_count = 0;
static __thread size_t g_vma_capacity = 0;
static __thread bool g_vma_alloc_failed = false;
static __thread bool g_vma_complete = false;

static bool
vma_record(uint64_t start, uint64_t end, const char *perms)
{
    if (g_vma_alloc_failed) {
        return false;
    }
    if (g_vma_count == g_vma_capacity) {
        size_t capacity = g_vma_capacity ? g_vma_capacity * 2 : 256;
        if (capacity < g_vma_capacity
            || capacity > SIZE_MAX / sizeof(vma_range_t)) {
            g_vma_alloc_failed = true;
            return false;
        }
        vma_range_t *grown = sentry_malloc(capacity * sizeof(vma_range_t));
        if (!grown) {
            g_vma_alloc_failed = true;
            return false;
        }
        if (g_vmas) {
            memcpy(grown, g_vmas, g_vma_count * sizeof(vma_range_t));
            sentry_free(g_vmas);
        }
        g_vmas = grown;
        g_vma_capacity = capacity;
    }
    g_vmas[g_vma_count].start = start;
    g_vmas[g_vma_count].end = end;
    g_vmas[g_vma_count].write = perms[1] == 'w';
    g_vmas[g_vma_count].exec = perms[2] == 'x';
    g_vma_count++;
    return true;
}

static const vma_range_t *
vma_containing(uint64_t addr)
{
    for (size_t i = 0; i < g_vma_count; i++) {
        if (addr >= g_vmas[i].start && addr < g_vmas[i].end) {
            return &g_vmas[i];
        }
    }
    return NULL;
}

/**
 * Read `/proc/<pid>/maps` into the VMA table, replacing whatever it held.
 * Called right after a stack copy, so the walk judges the copied bytes
 * against the mappings as they were at (nearly) the same moment.
 */
static void
vma_capture(pid_t pid)
{
    g_vma_count = 0;
    g_vma_complete = false;
    g_vma_alloc_failed = false;

    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", pid);
    FILE *f = fopen(maps_path, "r");
    if (!f) {
        SENTRY_WARNF("Failed to open %s for mapping capture", maps_path);
        return;
    }
    char line[1024];
    bool ok = true;
    while (read_maps_line(f, line, sizeof(line))) {
        unsigned long long start, end;
        char perms[5];
        if (sscanf(line, "%llx-%llx %4s", &start, &end, perms) != 3) {
            ok = false; // a line this parser cannot read is a mapping it
                        // does not know about
            continue;
        }
        if (!vma_record(start, end, perms)) {
            ok = false;
        }
    }
    g_vma_complete = ok && !ferror(f);
    fclose(f);
    SENTRY_DEBUGF("Captured %zu mappings (%s) from %s", g_vma_count,
        g_vma_complete ? "complete" : "INCOMPLETE", maps_path);
}
#    endif
#elif defined(SENTRY_PLATFORM_WINDOWS)
#    include <dbghelp.h>
#    include <fcntl.h>
#    include <io.h>
#    include <sys/stat.h>
#    include <windows.h>

// https://learn.microsoft.com/en-us/windows/win32/api/dbghelp/ns-dbghelp-symbol_info
#    ifndef SYMFLAG_EXPORT
#        define SYMFLAG_EXPORT 0x00000200
#    endif

// Global handle for ReadProcessMemory callback and shared stack-walk session
static HANDLE g_stack_walk_process = NULL;

// Forward declaration for StackWalk64-based stack unwinding (defined later)
static size_t walk_stack_with_dbghelp(HANDLE hProcess, DWORD crashed_tid,
    const CONTEXT *ctx_record, const sentry_crash_context_t *crash_ctx,
    sentry_frame_info_t *frames, size_t max_frames);
#endif

#if defined(SENTRY_PLATFORM_ANDROID)
// matches io.sentry.ndk.SentryNdk.CrashDaemon.SendResult
typedef enum {
    SENTRY_ANDROID_SEND_FAILED,
    SENTRY_ANDROID_SEND_SENT,
    SENTRY_ANDROID_SEND_KEPT,
} sentry_android_send_result_t;

struct sentry_crash_daemon_s {
    sentry_options_t *options;
    sentry_crash_ipc_t *ipc;
    sentry_transport_t *transport;
    FILE *log_file;
    char envelope_path[SENTRY_CRASH_MAX_PATH];
    bool transport_shutdown;
    sentry_value_t event;
};

static void android_cleanup_pending_crash_daemon(
    sentry_crash_daemon_t *daemon, bool discard_envelope);

static pthread_once_t g_android_logcat_once = PTHREAD_ONCE_INIT;

// daemons in one crash service process share the global logger
static void
android_install_logcat_logger(void)
{
    sentry_logger_t logger = { .logger_func = sentry__logger_defaultlogger,
        .logger_data = NULL,
        .logger_level = SENTRY_LEVEL_DEBUG };
    sentry__logger_set_global(logger);
}

__attribute__((visibility("default"))) sentry_crash_daemon_t *
sentry_android_crash_daemon_run(pid_t app_pid, uint64_t app_tid, int notify_fd,
    int ready_fd, int message_fd, int shm_fd, sentry_transport_t *transport)
{
    if (!transport || shm_fd < 0) {
        goto fail;
    }

    // app configuration must be complete before attaching to shm
    sentry_crash_ipc_t ipc = { .notify_fd = notify_fd };
    if (!sentry__crash_ipc_wait(&ipc, SENTRY_CRASH_DAEMON_READY_TIMEOUT_MS)) {
        goto fail;
    }

    sentry_crash_daemon_t *daemon = SENTRY_MAKE(sentry_crash_daemon_t);
    if (!daemon) {
        goto fail;
    }
    daemon->transport = transport;
    daemon->event = sentry_value_new_null();

    int rv = sentry__crash_daemon_main(
        app_pid, app_tid, notify_fd, ready_fd, shm_fd, message_fd, daemon);

    if (rv != 0 || !daemon->envelope_path[0]) {
        android_cleanup_pending_crash_daemon(daemon, true);
        return NULL;
    }

    return daemon;

fail:
    // the daemon owns the fds, even when it does not start
    close(notify_fd);
    close(ready_fd);
    close(message_fd);
    if (shm_fd >= 0) {
        close(shm_fd);
    }
    sentry_transport_free(transport);
    return NULL;
}

__attribute__((visibility("default"))) const char *
sentry_android_crash_daemon_get_envelope_path(
    const sentry_crash_daemon_t *daemon)
{
    return daemon->envelope_path;
}
#endif

// Provide default ASAN options for sentry-crash daemon executable
// This suppresses false positives from fork() which ASAN doesn't handle well
#if defined(__has_feature)
#    if __has_feature(address_sanitizer)
const char *
__asan_default_options(void)
{
    // Disable stack-use-after-return detection which causes false positives
    // with fork+exec since ASAN's shadow memory gets confused about ownership
    return "detect_stack_use_after_return=0:halt_on_error=0";
}
#    endif
#endif

/**
 * Helper to write a file as an attachment to an envelope
 * Returns true on success, false on failure
 */
static bool
write_attachment_to_envelope(int fd, const char *file_path,
    const char *filename, const char *attachment_type, const char *content_type)
{
#if defined(SENTRY_PLATFORM_UNIX)
    int attach_fd = open(file_path, O_RDONLY);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // Use wide-char API for proper UTF-8 path support
    wchar_t *wpath = sentry__string_to_wstr(file_path);
    int attach_fd = wpath ? _wopen(wpath, _O_RDONLY | _O_BINARY) : -1;
    sentry_free(wpath);
#endif
    if (attach_fd < 0) {
        SENTRY_WARNF("Failed to open attachment file: %s", file_path);
        return false;
    }

#if defined(SENTRY_PLATFORM_UNIX)
    struct stat st;
    if (fstat(attach_fd, &st) != 0) {
        SENTRY_WARNF("Failed to stat attachment file: %s", file_path);
        close(attach_fd);
        return false;
    }
    long long file_size = (long long)st.st_size;
#elif defined(SENTRY_PLATFORM_WINDOWS)
    struct __stat64 st;
    if (_fstat64(attach_fd, &st) != 0) {
        SENTRY_WARNF("Failed to stat attachment file: %s", file_path);
        _close(attach_fd);
        return false;
    }
    long long file_size = (long long)st.st_size;
#endif

    // Write attachment item header
    sentry_jsonwriter_t *jw = sentry__jsonwriter_new_sb(NULL);
    if (!jw) {
        SENTRY_WARN("Failed to create attachment header writer");
#if defined(SENTRY_PLATFORM_UNIX)
        close(attach_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
        _close(attach_fd);
#endif
        return false;
    }

    sentry__jsonwriter_write_object_start(jw);
    sentry__jsonwriter_write_key(jw, "type");
    sentry__jsonwriter_write_str(jw, "attachment");
    sentry__jsonwriter_write_key(jw, "length");
    sentry__jsonwriter_write_int64(jw, file_size);
    sentry__jsonwriter_write_key(jw, "attachment_type");
    sentry__jsonwriter_write_str(jw,
        sentry__string_empty(attachment_type) ? SENTRY_ATTACHMENT_TYPE_GENERIC
                                              : attachment_type);
    if (content_type) {
        sentry__jsonwriter_write_key(jw, "content_type");
        sentry__jsonwriter_write_str(jw, content_type);
    }
    sentry__jsonwriter_write_key(jw, "filename");
    sentry__jsonwriter_write_str(jw, filename ? filename : "attachment");
    sentry__jsonwriter_write_object_end(jw);

    size_t header_written = 0;
    char *header = sentry__jsonwriter_into_string(jw, &header_written);
    if (!header) {
        SENTRY_WARN("Failed to write attachment header");
#if defined(SENTRY_PLATFORM_UNIX)
        close(attach_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
        _close(attach_fd);
#endif
        return false;
    }

#if defined(SENTRY_PLATFORM_UNIX)
    if (write(fd, header, header_written) != (ssize_t)header_written
        || write(fd, "\n", 1) != 1) {
        SENTRY_WARN("Failed to write attachment header to envelope");
    }
#elif defined(SENTRY_PLATFORM_WINDOWS)
    _write(fd, header, (unsigned int)header_written);
    _write(fd, "\n", 1);
#endif
    sentry_free(header);

    // Copy attachment content
    char buf[SENTRY_CRASH_FILE_BUFFER_SIZE];
#if defined(SENTRY_PLATFORM_UNIX)
    ssize_t n;
    while ((n = read(attach_fd, buf, sizeof(buf))) > 0) {
        ssize_t written = write(fd, buf, n);
        if (written != n) {
            SENTRY_WARNF(
                "Failed to write attachment content for: %s", file_path);
            close(attach_fd);
            return false;
        }
    }

    if (n < 0) {
        SENTRY_WARNF("Failed to read attachment file: %s", file_path);
        close(attach_fd);
        return false;
    }

    if (write(fd, "\n", 1) != 1) {
        SENTRY_WARN("Failed to write newline to envelope");
    }
    close(attach_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    int n;
    while ((n = _read(attach_fd, buf, sizeof(buf))) > 0) {
        int written = _write(fd, buf, (unsigned int)n);
        if (written != n) {
            SENTRY_WARNF(
                "Failed to write attachment content for: %s", file_path);
            _close(attach_fd);
            return false;
        }
    }

    if (n < 0) {
        SENTRY_WARNF("Failed to read attachment file: %s", file_path);
        _close(attach_fd);
        return false;
    }

    _write(fd, "\n", 1);
    _close(attach_fd);
#endif
    return true;
}

static bool
attachment_is_placeholder(const sentry_options_t *options, const char *path)
{
    sentry_value_t attachment = sentry__attachment_from_file(path);
    bool is_placeholder
        = sentry__attachment_is_placeholder(attachment, options);
    sentry_value_decref(attachment);
    return is_placeholder;
}

/**
 * Reads a legacy JSON attachment manifest (TODO: remove in 1.0)
 */
static sentry_value_t
read_legacy_manifest(const sentry_path_t *manifest_path)
{
    size_t buf_len = 0;
    char *buf = sentry__path_read_to_buffer(manifest_path, &buf_len);
    if (!buf) {
        return sentry_value_new_null();
    }

    const char *start = buf;
    const char *end = buf + buf_len;
    while (start < end
        && (*start == ' ' || *start == '\t' || *start == '\r'
            || *start == '\n')) {
        start++;
    }
    const char *trimmed_end = end;
    while (trimmed_end > start
        && (trimmed_end[-1] == ' ' || trimmed_end[-1] == '\t'
            || trimmed_end[-1] == '\r' || trimmed_end[-1] == '\n')) {
        trimmed_end--;
    }
    sentry_value_t legacy
        = start < trimmed_end && *start == '[' && trimmed_end[-1] == ']'
        ? sentry_value_from_json(start, (size_t)(trimmed_end - start))
        : sentry_value_new_null();
    sentry_free(buf);
    if (sentry_value_get_type(legacy) != SENTRY_VALUE_TYPE_LIST) {
        sentry_value_decref(legacy);
        return sentry_value_new_null();
    }

    sentry_value_t attachments = sentry_value_new_list();
    size_t len = sentry_value_get_length(legacy);
    for (size_t i = 0; i < len; i++) {
        sentry_value_t info = sentry_value_get_by_index(legacy, i);
        const char *path
            = sentry_value_as_string(sentry_value_get_by_key(info, "path"));
        const char *filename
            = sentry_value_as_string(sentry_value_get_by_key(info, "filename"));
        if (sentry__string_empty(path) || sentry__string_empty(filename)) {
            continue;
        }
        sentry_value_t attachment = sentry__attachment_from_file(path);
        if (sentry_value_is_null(attachment)) {
            continue;
        }
        sentry_attachment_set_filename(attachment, filename);
        sentry_attachment_set_type(attachment,
            sentry_value_as_string(
                sentry_value_get_by_key(info, "attachment_type")));
        sentry_attachment_set_content_type(attachment,
            sentry_value_as_string(
                sentry_value_get_by_key(info, "content_type")));
        sentry_value_append(attachments, attachment);
    }
    sentry_value_decref(legacy);
    return attachments;
}

static sentry_value_t
read_attachment_manifest(const sentry_path_t *run_folder)
{
    sentry_path_t *path
        = sentry__path_join_str(run_folder, "__sentry-attachments");
    if (!path) {
        return sentry_value_new_null();
    }
    sentry_value_t attachments = sentry__read_attachment_manifest(path);
    if (sentry_value_is_null(attachments)) {
        attachments = read_legacy_manifest(path);
    }
    sentry__path_free(path);
    return attachments;
}
#if defined(SENTRY_PLATFORM_ANDROID)
static sentry_path_t *
make_run_envelope_path(
    const sentry_run_t *run, const sentry_envelope_t *envelope)
{
    if (!run || !envelope || !run->run_path) {
        return NULL;
    }

    sentry_uuid_t event_id = sentry__envelope_get_event_id(envelope);
    if (sentry_uuid_is_nil(&event_id)) {
        return NULL;
    }

    char *filename = sentry__uuid_as_filename(&event_id, ".envelope");
    if (!filename) {
        return NULL;
    }

    sentry_path_t *path = sentry__path_join_str(run->run_path, filename);
    sentry_free(filename);
    return path;
}
#endif

// cache large staged attachments as attachment-ref items
static void
add_attachment_refs(sentry_envelope_t *envelope,
    const sentry_options_t *options, sentry_value_t list)
{
    if (!envelope || !options || !options->run
        || !options->enable_large_attachments) {
        return;
    }
    bool materialized = false;
    size_t len = sentry_value_get_length(list);
    for (size_t i = 0; i < len; i++) {
        sentry_value_t attachment = sentry_value_get_by_index(list, i);
        if (!sentry__attachment_is_placeholder(attachment, options)) {
            continue;
        }
        if (!materialized && !sentry__envelope_materialize(envelope)) {
            SENTRY_WARN("Failed to materialize envelope for attachment-refs");
            break;
        }
        materialized = true;
        if (!sentry__cache_attachment_ref(
                envelope, attachment, options->run->cache_path, NULL)) {
            SENTRY_WARN("failed to cache attachment-ref");
        }
    }
}

// cache a large minidump as an attachment-ref item
static void
add_minidump_ref(sentry_envelope_t *envelope, const sentry_options_t *options,
    const char *path, const sentry_path_t *run_folder)
{
    sentry_value_t attachment = sentry__attachment_from_file(path);
    sentry_attachment_set_filename(attachment, "minidump.dmp");
    sentry_attachment_set_type(attachment, SENTRY_ATTACHMENT_TYPE_MINIDUMP);
    if (!sentry__envelope_materialize(envelope)
        || !sentry__cache_attachment_ref(
            envelope, attachment, options->run->cache_path, run_folder)) {
        SENTRY_WARN("failed to cache minidump attachment-ref");
    }
    sentry_value_decref(attachment);
}

/**
 * Build registers value from crash context for a specific thread.
 *
 * @param ctx The crash context
 * @param thread_idx Index of the thread in ctx->platform.threads[]
 *                   Pass SIZE_MAX to use the crashed thread context
 * @return Registers value object
 */
static sentry_value_t
build_registers_from_ctx(const sentry_crash_context_t *ctx, size_t thread_idx)
{
    sentry_ucontext_t uctx = { 0 };
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // Use thread-specific context, defaulting to crashed thread
    const ucontext_t *context = &ctx->platform.context;
    if (thread_idx != SIZE_MAX && thread_idx < ctx->platform.num_threads) {
        context = &ctx->platform.threads[thread_idx].context;
    }
    uctx.user_context = (ucontext_t *)context;
#elif defined(SENTRY_PLATFORM_MACOS)
    // Use thread-specific context, defaulting to crashed thread
    const _STRUCT_MCONTEXT *mcontext = &ctx->platform.mcontext;
    if (thread_idx != SIZE_MAX && thread_idx < ctx->platform.num_threads) {
        mcontext = &ctx->platform.threads[thread_idx].state;
    }
    ucontext_t context = { 0 };
    context.uc_mcontext = (_STRUCT_MCONTEXT *)mcontext;
    uctx.user_context = &context;
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // Use thread-specific context, defaulting to crashed thread
    const CONTEXT *context = &ctx->platform.context;
    if (thread_idx != SIZE_MAX && thread_idx < ctx->platform.num_threads) {
        context = &ctx->platform.threads[thread_idx].context;
    }
    uctx.exception_ptrs.ContextRecord = (CONTEXT *)context;
#endif
    return sentry__build_registers(&uctx);
}

#if defined(SENTRY_WITH_UNWINDER_LIBUNWIND_REMOTE)                             \
    || defined(SENTRY_WITH_UNWINDER_LIBUNWINDSTACK_REMOTE)
static sentry_value_t
build_registers_from_remote_registers(
    const sentry_remote_registers_t *remote_registers)
{
    sentry_value_t registers = sentry_value_new_object();

    for (size_t i = 0; i < remote_registers->count; i++) {
        const sentry_remote_register_t *remote_register
            = &remote_registers->values[i];
        sentry_value_set_by_key(registers, remote_register->name,
            sentry__value_new_addr(remote_register->value));
    }

    return registers;
}
#endif

/**
 * Maximum number of frames to unwind
 */
#define MAX_STACK_FRAMES 128

/**
 * Read a pointer-sized value from the stack buffer.
 * Returns true if successful, false if address is outside the buffer.
 */
static bool
read_stack_value(const uint8_t *stack_buf, uint64_t stack_start,
    uint64_t stack_size, uint64_t addr, uint64_t *out_value)
{
    // Range-check by subtraction: `addr` comes from a frame pointer in a
    // crashed process, and a corrupted value near the top of the address
    // space would wrap an `addr + size` sum past the naive comparison.
    if (addr < stack_start) {
        return false;
    }
    uint64_t offset = addr - stack_start;
    if (offset > stack_size || stack_size - offset < sizeof(uintptr_t)) {
        return false;
    }
    uintptr_t value = 0;
    memcpy(&value, stack_buf + (size_t)offset, sizeof(value));
    *out_value = (uint64_t)value;
    return true;
}

#if defined(__arm__)
/**
 * Does a (saved fp, return address) pair look like a frame record?
 *
 * Judged against the crashed process's mappings. A return address must be in
 * an executable mapping that is not writable: that is what separates code
 * from a stack (writable, and on some systems executable too) and from the
 * heap. A non-zero saved fp must be above the current frame and in a
 * writable mapping: stacks are writable, code is not, so the other compiler's
 * record shape - whose "saved fp" is really a return address - is rejected
 * even when code sits numerically below the stack. The walk reads frame
 * records out of the one captured window, so a chain is followed only while
 * it stays inside that window; a signal stack or a split stack that links to
 * a lower or non-contiguous segment ends the walk. Not walked either: JIT
 * code in writable mappings.
 */
static bool
arm_frame_record_plausible(
    uint64_t saved_fp, uint64_t return_addr, uint64_t current_fp)
{
    const vma_range_t *code = vma_containing(return_addr);
    if (!code || !code->exec || code->write) {
        return false;
    }
    if (saved_fp == 0) {
        return true;
    }
    if (saved_fp <= current_fp) {
        return false;
    }
    const vma_range_t *stack = vma_containing(saved_fp);
    return stack && stack->write;
}
#endif

/**
 * Check if an address looks like a valid code pointer.
 * Basic sanity check to avoid garbage in the stacktrace.
 */
static bool
is_valid_code_addr(uint64_t addr)
{
    // Must be non-null and in typical code range
    if (addr < 0x1000) {
        return false;
    }
#if defined(__x86_64__) || defined(_M_AMD64)
    // On x86_64, user space is below the canonical address boundary
    if (addr > 0x00007FFFFFFFFFFF) {
        return false;
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    // On ARM64 with 48-bit VA, user space is typically 0x0 to 0xFFFF_FFFF_FFFF
    // Kernel space starts at 0xFFFF_0000_0000_0000
    // Addresses like 0xAAAA_xxxx are valid user space addresses with ASLR
    if (addr >= 0xFFFF000000000000ULL) {
        return false; // Kernel space
    }
#endif
    return true;
}

/**
 * Find the module containing the given address and add module info to frame.
 * Sets 'package' (module name) and 'image_addr' on the frame if found.
 *
 * @param ctx The crash context containing module list
 * @param frame The frame value to enrich
 * @param addr The instruction address to look up
 */
static void
enrich_frame_with_module_info(
    const sentry_crash_context_t *ctx, sentry_value_t frame, uint64_t addr)
{
    uint32_t module_count = MIN(ctx->module_count, SENTRY_CRASH_MAX_MODULES);
    for (uint32_t i = 0; i < module_count; i++) {
        const sentry_module_info_t *mod = &ctx->modules[i];
        if (addr >= mod->base_address && addr < mod->base_address + mod->size) {
            // Set package to full module path (matches minidump format)
            sentry_value_set_by_key(
                frame, "package", sentry_value_new_string(mod->name));
            // Note: Do NOT set image_addr on frames - it's not present in
            // minidump-derived events and may cause symbolicator issues
            SENTRY_TRACEF("Frame 0x%llx -> module %s", (unsigned long long)addr,
                mod->name);
            return;
        }
    }
    // No matching module found - log for debugging
    SENTRY_TRACEF("Frame 0x%llx NOT matched to any module (module_count=%u)",
        (unsigned long long)addr, module_count);
}

#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)         \
    || defined(SENTRY_PLATFORM_MACOS)
static void enrich_frame_with_symbol(
    const sentry_crash_context_t *ctx, sentry_value_t frame, uint64_t addr);
#elif defined(SENTRY_PLATFORM_WINDOWS)
static void
enrich_frame_with_symbol(
    const sentry_crash_context_t *ctx, sentry_value_t frame, uint64_t addr)
{
    if (!ctx->symbolize_stacktraces || !g_stack_walk_process) {
        return;
    }
    const size_t size = sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(WCHAR);
    SYMBOL_INFOW *symbol = sentry_malloc(size);
    if (!symbol) {
        return;
    }
    memset(symbol, 0, size);
    symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
    symbol->MaxNameLen = MAX_SYM_NAME;
    if (SymFromAddrW(g_stack_walk_process, addr, NULL, symbol)
        && !(symbol->Flags & SYMFLAG_EXPORT)) {
        char *name = sentry__string_from_wstr(symbol->Name);
        if (name) {
            sentry_value_set_by_key(
                frame, "function", sentry_value_new_string(name));
            sentry_free(name);
        }
        sentry_value_set_by_key(
            frame, "symbol_addr", sentry__value_new_addr(symbol->Address));
    }
    sentry_free(symbol);
}
#endif

static void enrich_stacktrace(
    const sentry_crash_context_t *ctx, sentry_value_t stacktrace);

/**
 * Does the handler's capture hold the crashed thread's stack? Neither the
 * fault IP alone nor a frame-pointer walk counts with libunwindstack, which can
 * unwind the saved context. The walk only backs up the unwind.
 */
static bool
has_captured_stack(const sentry_crash_context_t *ctx)
{
#ifdef SENTRY_WITH_UNWINDER_LIBUNWINDSTACK_REMOTE
    return ctx->capture.count > 1 && !ctx->capture.frame_pointer;
#else
    return ctx->capture.count > 1
        || (ctx->capture.count == 1 && ctx->capture.ips[0] != 0);
#endif
}

// A return address belongs to the next function when the call was the last
// instruction of the caller, so resolve the call instruction instead.
static inline uint64_t
caller_lookup_addr(uint64_t return_addr)
{
    return return_addr > 0 ? return_addr - 1 : 0;
}

/**
 * Build stacktrace frames for a specific thread using frame pointer-based
 * unwinding. Reads the captured stack memory and walks the frame chain.
 *
 * @param ctx The crash context
 * @param thread_idx Index of the thread in ctx->platform.threads[]
 *                   Pass SIZE_MAX to use the crashed thread from mcontext
 * @return Stacktrace value with frames array
 */
static sentry_value_t
build_stacktrace_for_thread(
    const sentry_crash_context_t *ctx, size_t thread_idx)
{
    if (thread_idx == SIZE_MAX && has_captured_stack(ctx)) {
        sentry_value_t captured = sentry__crash_context_build_stacktrace(
            ctx, build_registers_from_ctx(ctx, SIZE_MAX));
        enrich_stacktrace(ctx, captured);
        return captured;
    }

    sentry_value_t stacktrace = sentry_value_new_object();
    sentry_value_t frames = sentry_value_new_list();

    // Suppress unused parameter warning on platforms where thread_idx isn't
    // used
    (void)thread_idx;

    // Get instruction pointer and frame pointer from crash context
    uint64_t ip = 0;
    uint64_t fp = 0;
    uint64_t sp = 0;
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // Use thread-specific context, defaulting to crashed thread
    const ucontext_t *thread_context = &ctx->platform.context;
    if (thread_idx != SIZE_MAX && ctx->platform.num_threads > 0
        && thread_idx < ctx->platform.num_threads) {
        thread_context = &ctx->platform.threads[thread_idx].context;
    }

#    if defined(__x86_64__)
    ip = (uint64_t)thread_context->uc_mcontext.gregs[REG_RIP];
    fp = (uint64_t)thread_context->uc_mcontext.gregs[REG_RBP];
    sp = (uint64_t)thread_context->uc_mcontext.gregs[REG_RSP];
#    elif defined(__aarch64__)
    ip = (uint64_t)thread_context->uc_mcontext.pc;
    fp = (uint64_t)thread_context->uc_mcontext.regs[29]; // x29 is FP
    sp = (uint64_t)thread_context->uc_mcontext.sp;
#    elif defined(__i386__)
    ip = (uint64_t)thread_context->uc_mcontext.gregs[REG_EIP];
    fp = (uint64_t)thread_context->uc_mcontext.gregs[REG_EBP];
    sp = (uint64_t)thread_context->uc_mcontext.gregs[REG_ESP];
#    elif defined(__arm__)
    ip = (uint64_t)thread_context->uc_mcontext.arm_pc;
    fp = (uint64_t)thread_context->uc_mcontext.arm_fp;
    sp = (uint64_t)thread_context->uc_mcontext.arm_sp;
#    elif defined(__riscv) && __riscv_xlen == 64
    ip = (uint64_t)thread_context->uc_mcontext.__gregs[REG_PC];
    fp = (uint64_t)thread_context->uc_mcontext.__gregs[REG_S0];
    sp = (uint64_t)thread_context->uc_mcontext.__gregs[REG_SP];
#    endif
#elif defined(SENTRY_PLATFORM_MACOS)
#    if defined(__x86_64__)
    ip = ctx->platform.mcontext.__ss.__rip;
    fp = ctx->platform.mcontext.__ss.__rbp;
    sp = ctx->platform.mcontext.__ss.__rsp;
#    elif defined(__aarch64__)
    ip = sentry__strip_pac(SENTRY__ARM64_GET_PC(ctx->platform.mcontext.__ss));
    fp = sentry__strip_pac(SENTRY__ARM64_GET_FP(ctx->platform.mcontext.__ss));
    sp = sentry__strip_pac(SENTRY__ARM64_GET_SP(ctx->platform.mcontext.__ss));
#    endif
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // Use thread-specific context, defaulting to crashed thread
    const CONTEXT *thread_context = &ctx->platform.context;
    if (thread_idx != SIZE_MAX && ctx->platform.num_threads > 0
        && thread_idx < ctx->platform.num_threads) {
        thread_context = &ctx->platform.threads[thread_idx].context;
    }

#    if defined(_M_AMD64)
    ip = thread_context->Rip;
    fp = thread_context->Rbp;
    sp = thread_context->Rsp;
#    elif defined(_M_IX86)
    ip = thread_context->Eip;
    fp = thread_context->Ebp;
    sp = thread_context->Esp;
#    elif defined(_M_ARM64)
    ip = thread_context->Pc;
    fp = thread_context->Fp;
    sp = thread_context->Sp;
#    endif
#endif

    (void)sp; // May be unused depending on platform

    // Try to read stack memory from the captured stack file or process memory
    uint8_t *stack_buf = NULL;
    uint64_t stack_start = 0;
    uint64_t stack_size = 0;

#if defined(SENTRY_PLATFORM_MACOS)
    // On macOS, stack is saved to a file by the signal handler.
    // Use the specified thread index, or find the crashed thread if SIZE_MAX.
    if (ctx->platform.num_threads > 0) {
        size_t idx = thread_idx;

        // If SIZE_MAX, find the crashed thread
        if (idx == SIZE_MAX) {
            idx = 0;
            for (size_t i = 0; i < ctx->platform.num_threads; i++) {
                if (ctx->platform.threads[i].tid
                    == (uint64_t)ctx->crashed_tid) {
                    idx = i;
                    break;
                }
            }
        }

        // Validate index
        if (idx >= ctx->platform.num_threads) {
            SENTRY_WARNF("Invalid thread index %zu (max %zu)", idx,
                ctx->platform.num_threads);
            sentry_value_set_by_key(stacktrace, "frames", frames);
            return stacktrace;
        }

        const sentry_thread_context_darwin_t *thread
            = &ctx->platform.threads[idx];

        // Use IP/FP/SP from the thread state (matches saved stack)
#    if defined(__x86_64__)
        ip = thread->state.__ss.__rip;
        fp = thread->state.__ss.__rbp;
        sp = thread->state.__ss.__rsp;
#    elif defined(__aarch64__)
        ip = sentry__strip_pac(SENTRY__ARM64_GET_PC(thread->state.__ss));
        fp = sentry__strip_pac(SENTRY__ARM64_GET_FP(thread->state.__ss));
        sp = sentry__strip_pac(SENTRY__ARM64_GET_SP(thread->state.__ss));
#    endif

        SENTRY_TRACEF("Thread %zu: IP=0x%llx FP=0x%llx SP=0x%llx", idx,
            (unsigned long long)ip, (unsigned long long)fp,
            (unsigned long long)sp);

        const char *stack_path = thread->stack_path;
        stack_size = thread->stack_size;
        if (stack_path[0] != '\0' && stack_size > 0) {
            int stack_fd = open(stack_path, O_RDONLY);
            if (stack_fd >= 0) {
                stack_buf = sentry_malloc(stack_size);
                if (stack_buf) {
                    ssize_t bytes_read = read(stack_fd, stack_buf, stack_size);
                    if (bytes_read == (ssize_t)stack_size) {
                        // Stack was captured from SP upward
                        stack_start = sp;
                        SENTRY_TRACEF(
                            "Loaded stack: start=0x%llx size=%llu, FP offset "
                            "from SP=%lld",
                            (unsigned long long)stack_start,
                            (unsigned long long)stack_size,
                            (long long)(fp - sp));
                    } else {
                        SENTRY_WARNF(
                            "Stack read failed: got %zd, expected %llu",
                            bytes_read, (unsigned long long)stack_size);
                        sentry_free(stack_buf);
                        stack_buf = NULL;
                    }
                }
                close(stack_fd);
            } else {
                SENTRY_WARNF("Failed to open stack file: %s", stack_path);
            }
        } else {
            SENTRY_TRACEF("No stack file for thread %zu", idx);
        }
    }
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // On Linux, use process_vm_readv to read stack memory from crashed process
    // (threads enumerated from /proc have no registers)
    if (ctx->platform.num_threads > 0 && sp != 0) {
        pid_t pid = ctx->crashed_pid;
        stack_size = SENTRY_CRASH_MAX_STACK_CAPTURE;
        stack_start = sp;
        stack_buf = sentry_malloc(stack_size);
        if (stack_buf) {
            struct iovec local_iov
                = { .iov_base = stack_buf, .iov_len = stack_size };
            struct iovec remote_iov
                = { .iov_base = (void *)(uintptr_t)stack_start,
                      .iov_len = stack_size };
            ssize_t bytes_read = sentry__process_vm_readv(
                pid, &local_iov, 1, &remote_iov, 1, 0);
            if (bytes_read <= 0) {
                SENTRY_DEBUGF("process_vm_readv failed for %d: %s, falling "
                              "back to single frame",
                    pid, strerror(errno));
                sentry_free(stack_buf);
                stack_buf = NULL;
            } else {
                stack_size = (uint64_t)bytes_read;
                SENTRY_DEBUGF(
                    "Read %zd bytes of stack from process %d", bytes_read, pid);
#    if defined(__arm__)
                vma_capture(pid);
#    endif
            }
        }
    }
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // On Windows, use StackWalk64 for proper stack unwinding
    // This uses PE unwind info and works reliably on x64/ARM64

    // Get thread-specific context for stack walking
    const CONTEXT *walk_context = &ctx->platform.context;
    DWORD walk_thread_id = (DWORD)ctx->crashed_tid;
    if (thread_idx != SIZE_MAX && ctx->platform.num_threads > 0
        && thread_idx < ctx->platform.num_threads) {
        const sentry_thread_context_windows_t *tctx
            = &ctx->platform.threads[thread_idx];
        walk_context = &tctx->context;
        walk_thread_id = tctx->thread_id;
    }

    if (g_stack_walk_process) {
        sentry_frame_info_t stack_frames[MAX_STACK_FRAMES];
        // Make a copy since StackWalk64 may modify the context
        CONTEXT ctx_copy = *walk_context;
        size_t dbghelp_frame_count
            = walk_stack_with_dbghelp(g_stack_walk_process, walk_thread_id,
                &ctx_copy, ctx, stack_frames, MAX_STACK_FRAMES);

        if (dbghelp_frame_count > 0) {
            // Build sentry frames from StackWalk64 results
            sentry_value_t temp_frames[MAX_STACK_FRAMES];
            int frame_count = 0;

            for (size_t i = 0;
                i < dbghelp_frame_count && frame_count < MAX_STACK_FRAMES;
                i++) {
                uint64_t frame_addr
                    = (uint64_t)(uintptr_t)stack_frames[i].instruction_addr;
                temp_frames[frame_count] = sentry_value_new_object();
                sentry_value_set_by_key(temp_frames[frame_count],
                    "instruction_addr", sentry__value_new_addr(frame_addr));
                // First frame is from context, rest are from CFI unwinding
                sentry_value_set_by_key(temp_frames[frame_count], "trust",
                    sentry_value_new_string(i == 0 ? "context" : "cfi"));
                enrich_frame_with_module_info(
                    ctx, temp_frames[frame_count], frame_addr);
                if (stack_frames[i].symbol) {
                    sentry_value_set_by_key(temp_frames[frame_count],
                        "function",
                        sentry_value_new_string(stack_frames[i].symbol));
                }
                if (stack_frames[i].symbol_addr) {
                    sentry_value_set_by_key(temp_frames[frame_count],
                        "symbol_addr",
                        sentry__value_new_addr(
                            (uint64_t)(uintptr_t)stack_frames[i].symbol_addr));
                }
                frame_count++;
            }

            for (size_t i = 0; i < dbghelp_frame_count; i++) {
                sentry_free((char *)stack_frames[i].symbol);
            }

            // Sentry expects frames in reverse order (outermost caller first)
            for (int i = frame_count - 1; i >= 0; i--) {
                sentry_value_append(frames, temp_frames[i]);
            }

            sentry_value_set_by_key(stacktrace, "frames", frames);
            sentry_value_set_by_key(stacktrace, "registers",
                build_registers_from_ctx(ctx, thread_idx));
            return stacktrace;
        }
    }
    // Fall through to add at least the IP frame below
#endif

    // Build frame list - collect in callee-first order, then reverse for Sentry
    sentry_value_t temp_frames[MAX_STACK_FRAMES];
    int frame_count = 0;

#if defined(SENTRY_PLATFORM_LINUX)
    // Remote DWARF unwinding. Do not attach to the crashed thread from the
    // daemon. Unwind its saved fault context instead.
    {
#    if defined(SENTRY_WITH_UNWINDER_LIBUNWIND_REMOTE)                         \
        || defined(SENTRY_WITH_UNWINDER_LIBUNWINDSTACK_REMOTE)
        pid_t tid = 0;
        if (thread_idx == SIZE_MAX) {
            tid = ctx->crashed_tid;
        } else if (thread_idx < ctx->platform.num_threads) {
            tid = ctx->platform.threads[thread_idx].tid;
        }

        bool is_crashed_thread
            = thread_idx == SIZE_MAX || tid == ctx->crashed_tid;

        if (tid > 0) {
            sentry_remote_registers_t registers = { 0 };
            sentry_remote_frame_t *remote_frames
                = sentry_malloc(sizeof(*remote_frames) * MAX_STACK_FRAMES);
            size_t remote_count = remote_frames
                ? sentry__unwind_stack_from_thread(tid,
                      is_crashed_thread ? &ctx->platform.context : NULL,
                      remote_frames, MAX_STACK_FRAMES, &registers,
                      ctx->symbolize_stacktraces)
                : 0;

            if (remote_count > 0) {
                SENTRY_TRACEF("Remote unwound %zu frames for thread %d",
                    remote_count, tid);

                for (size_t i = 0;
                    i < remote_count && frame_count < MAX_STACK_FRAMES; i++) {
                    if (remote_frames[i].ip == 0
                        || !is_valid_code_addr(remote_frames[i].ip)) {
                        continue;
                    }
                    temp_frames[frame_count] = sentry_value_new_object();
                    sentry_value_set_by_key(temp_frames[frame_count],
                        "instruction_addr",
                        sentry__value_new_addr(remote_frames[i].ip));
                    // Trust describes the unwind source, not the emitted
                    // frame index. If the initial cursor frame is filtered
                    // out, the next emitted frame was still reached via CFI.
                    sentry_value_set_by_key(temp_frames[frame_count], "trust",
                        sentry_value_new_string(i == 0 ? "context" : "cfi"));
                    enrich_frame_with_module_info(
                        ctx, temp_frames[frame_count], remote_frames[i].ip);
                    if (remote_frames[i].symbol[0]) {
                        sentry_value_set_by_key(temp_frames[frame_count],
                            "function",
                            sentry_value_new_string(remote_frames[i].symbol));
                        if (remote_frames[i].symbol_offset > 0
                            && remote_frames[i].symbol_offset
                                <= remote_frames[i].ip) {
                            sentry_value_set_by_key(temp_frames[frame_count],
                                "symbol_addr",
                                sentry__value_new_addr(remote_frames[i].ip
                                    - remote_frames[i].symbol_offset));
                        }
                    }
                    frame_count++;
                }

                if (frame_count > 0) {
                    if (stack_buf) {
                        sentry_free(stack_buf);
                    }

                    for (int i = frame_count - 1; i >= 0; i--) {
                        sentry_value_append(frames, temp_frames[i]);
                    }
                    sentry_value_set_by_key(stacktrace, "frames", frames);
                    if (registers.count > 0) {
                        sentry_value_set_by_key(stacktrace, "registers",
                            build_registers_from_remote_registers(&registers));
                    }
#        ifdef SENTRY_WITH_UNWINDER_LIBUNWINDSTACK_REMOTE
                    // libunwindstack already adjusts the caller frames
                    sentry_value_set_by_key(stacktrace,
                        "instruction_addr_adjustment",
                        sentry_value_new_string("none"));
#        endif
                    sentry_free(remote_frames);
                    return stacktrace;
                }
            }

            if (remote_frames) {
                sentry_free(remote_frames);
            }
        }

        // Fall back to the handler's frame-pointer walk, e.g. when the
        // crashed process is gone
        if (thread_idx == SIZE_MAX && ctx->capture.count > 1) {
            if (stack_buf) {
                sentry_free(stack_buf);
            }
            sentry_value_decref(frames);
            sentry_value_decref(stacktrace);
            sentry_value_t captured = sentry__crash_context_build_stacktrace(
                ctx, build_registers_from_ctx(ctx, SIZE_MAX));
            enrich_stacktrace(ctx, captured);
            return captured;
        }
#    endif
    }
    // Fall through to pre-captured backtrace or FP-walking if remote
    // unwinding failed
#endif

    // Add the crashing frame (instruction pointer)
    if (ip != 0 && is_valid_code_addr(ip)) {
        temp_frames[frame_count] = sentry_value_new_object();
        sentry_value_set_by_key(temp_frames[frame_count], "instruction_addr",
            sentry__value_new_addr(ip));
        // Trust "context" = from CPU context (the crashing frame)
        sentry_value_set_by_key(temp_frames[frame_count], "trust",
            sentry_value_new_string("context"));
        enrich_frame_with_module_info(ctx, temp_frames[frame_count], ip);
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)         \
    || defined(SENTRY_PLATFORM_MACOS)
        enrich_frame_with_symbol(ctx, temp_frames[frame_count], ip);
#endif
        frame_count++;
    }

    // Walk the frame pointer chain if we have stack memory
    if (stack_buf && fp != 0 && frame_count < MAX_STACK_FRAMES) {
        uint64_t current_fp = fp;
        int walk_count = 0;
#if defined(__arm__)
        // Fail closed: without a complete picture of the mappings neither
        // frame-record shape can be told from the other, and guessing would
        // emit fabricated frames rather than a shorter, honest stack.
        if (!g_vma_complete) {
            SENTRY_TRACE(
                "Mappings incomplete; skipping the ARM32 frame-pointer walk");
            walk_count = MAX_STACK_FRAMES;
        }
#endif

        // Check if FP is within captured stack range
        uint64_t stack_end = stack_start + stack_size;
        if (current_fp < stack_start || current_fp >= stack_end) {
            SENTRY_WARNF("FP 0x%llx outside captured stack [0x%llx - 0x%llx]",
                (unsigned long long)current_fp, (unsigned long long)stack_start,
                (unsigned long long)stack_end);
        }

        while (walk_count < MAX_STACK_FRAMES - frame_count) {
            uint64_t saved_fp = 0;
            uint64_t return_addr = 0;

#if defined(__arm__)
            // Two frame-record shapes coexist in one ARM32 process. GCC's
            // `push {.., fp, lr}; add fp, sp, #N` leaves fp on the LR slot
            // ([fp-4] = saved fp, [fp] = return address), while clang/LLVM's
            // leaves it on the saved-fp slot ([fp] = saved fp, [fp+4] = return
            // address). Read both records and keep the one shaped like a
            // frame.
            {
                uint64_t fp_llvm = 0, ret_llvm = 0, fp_gcc = 0, ret_gcc = 0;
                bool ok_llvm = read_stack_value(stack_buf, stack_start,
                                   stack_size, current_fp, &fp_llvm)
                    && read_stack_value(stack_buf, stack_start, stack_size,
                        current_fp + sizeof(uintptr_t), &ret_llvm);
                bool ok_gcc
                    = read_stack_value(stack_buf, stack_start, stack_size,
                          current_fp - sizeof(uintptr_t), &fp_gcc)
                    && read_stack_value(stack_buf, stack_start, stack_size,
                        current_fp, &ret_gcc);
                if (ok_llvm
                    && arm_frame_record_plausible(
                        fp_llvm, ret_llvm, current_fp)) {
                    saved_fp = fp_llvm;
                    return_addr = ret_llvm;
                } else if (ok_gcc
                    && arm_frame_record_plausible(
                        fp_gcc, ret_gcc, current_fp)) {
                    saved_fp = fp_gcc;
                    return_addr = ret_gcc;
                } else {
                    SENTRY_TRACEF("No frame record at FP=0x%llx (stack: 0x%llx "
                                  "- 0x%llx)",
                        (unsigned long long)current_fp,
                        (unsigned long long)stack_start,
                        (unsigned long long)stack_end);
                    break;
                }
            }
#elif defined(__riscv) && __riscv_xlen == 64
            // RISC-V frame records precede the CFA held in s0
            if (!read_stack_value(stack_buf, stack_start, stack_size,
                    current_fp - 2 * sizeof(uintptr_t), &saved_fp)
                || !read_stack_value(stack_buf, stack_start, stack_size,
                    current_fp - sizeof(uintptr_t), &return_addr)) {
                break;
            }
            // GCC < 14 leaf frames save only s0, so the caller is in ra
            if (walk_count == 0 && return_addr >= stack_start
                && return_addr < stack_end) {
                saved_fp = return_addr;
                return_addr
                    = (uint64_t)thread_context->uc_mcontext.__gregs[REG_RA];
            }
#else
            // Read saved frame pointer and return address
            // Frame layout: [FP] = saved FP, [FP + pointer size] = return addr
            if (!read_stack_value(stack_buf, stack_start, stack_size,
                    current_fp, &saved_fp)) {
                SENTRY_TRACEF(
                    "Cannot read saved FP at 0x%llx (stack: 0x%llx - 0x%llx)",
                    (unsigned long long)current_fp,
                    (unsigned long long)stack_start,
                    (unsigned long long)stack_end);
                break;
            }
            if (!read_stack_value(stack_buf, stack_start, stack_size,
                    current_fp + sizeof(uintptr_t), &return_addr)) {
                SENTRY_TRACEF("Cannot read return addr at 0x%llx",
                    (unsigned long long)(current_fp + sizeof(uintptr_t)));
                break;
            }
#endif
            saved_fp = sentry__strip_pac(saved_fp);
            return_addr = sentry__strip_pac(return_addr);

            SENTRY_TRACEF("Frame %d: FP=0x%llx saved_fp=0x%llx ret=0x%llx",
                walk_count, (unsigned long long)current_fp,
                (unsigned long long)saved_fp, (unsigned long long)return_addr);

            // Validate the return address
            if (!is_valid_code_addr(return_addr)) {
                SENTRY_TRACEF("Invalid return addr 0x%llx",
                    (unsigned long long)return_addr);
                break;
            }

            // Add frame
            temp_frames[frame_count] = sentry_value_new_object();
            sentry_value_set_by_key(temp_frames[frame_count],
                "instruction_addr", sentry__value_new_addr(return_addr));
            // Trust "fp" = frame pointer based unwinding
            sentry_value_set_by_key(temp_frames[frame_count], "trust",
                sentry_value_new_string("fp"));
            enrich_frame_with_module_info(
                ctx, temp_frames[frame_count], return_addr);
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)         \
    || defined(SENTRY_PLATFORM_MACOS)
            enrich_frame_with_symbol(
                ctx, temp_frames[frame_count], caller_lookup_addr(return_addr));
#endif
            frame_count++;
            walk_count++;

            // Check for end of chain
            if (saved_fp == 0 || saved_fp == current_fp) {
                SENTRY_TRACEF(
                    "End of frame chain at FP=0x%llx (saved_fp=0x%llx)",
                    (unsigned long long)current_fp,
                    (unsigned long long)saved_fp);
                break;
            }

            // Sanity check: frame pointer should increase (stack grows down)
            if (saved_fp < current_fp) {
                SENTRY_TRACEF("FP went backwards: 0x%llx -> 0x%llx",
                    (unsigned long long)current_fp,
                    (unsigned long long)saved_fp);
                break;
            }

            current_fp = saved_fp;
        }

        SENTRY_TRACEF("Unwound %d frames total", frame_count);
    }

    // Free stack buffer
    if (stack_buf) {
        sentry_free(stack_buf);
    }

    // If no frames, return null (Sentry rejects empty frames arrays)
    if (frame_count == 0) {
        sentry_value_decref(frames);
        sentry_value_decref(stacktrace);
        return sentry_value_new_null();
    }

    // Sentry expects frames in reverse order (outermost caller first)
    for (int i = frame_count - 1; i >= 0; i--) {
        sentry_value_append(frames, temp_frames[i]);
    }

    sentry_value_set_by_key(stacktrace, "frames", frames);
    sentry_value_set_by_key(
        stacktrace, "registers", build_registers_from_ctx(ctx, thread_idx));

    return stacktrace;
}

#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
#    include "sentry_elf.h"
#    include <elf.h>

/**
 * Extract Build ID from the ELF image at `elf_offset` in a file
 * (for debug_meta)
 * Returns the Build ID length, or 0 if not found
 */
static size_t
extract_elf_build_id_for_module(const char *elf_path, uint64_t elf_offset,
    uint8_t *build_id, size_t max_len)
{
    int fd = sentry__elf_open(elf_path);
    if (fd < 0) {
        return 0;
    }

    // Read ELF header
#    if defined(__x86_64__) || defined(__aarch64__)                            \
        || (defined(__riscv) && __riscv_xlen == 64)
    Elf64_Ehdr ehdr;
#    else
    Elf32_Ehdr ehdr;
#    endif

    if (pread(fd, &ehdr, sizeof(ehdr), (off_t)elf_offset) != sizeof(ehdr)) {
        close(fd);
        return 0;
    }

    // Verify ELF magic
    if (memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0) {
        close(fd);
        return 0;
    }

    if (!sentry__elf_has_shdr_size(ehdr.e_ident, ehdr.e_shentsize)) {
        close(fd);
        return 0;
    }

    // Read section headers
    size_t shdr_size = (size_t)ehdr.e_shentsize * ehdr.e_shnum;
    void *shdr_buf = sentry_malloc(shdr_size);
    if (!shdr_buf) {
        close(fd);
        return 0;
    }

    uint64_t shoff = elf_offset + ehdr.e_shoff;
    if (lseek(fd, (off_t)shoff, SEEK_SET) != (off_t)shoff
        || read(fd, shdr_buf, shdr_size) != (ssize_t)shdr_size) {
        sentry_free(shdr_buf);
        close(fd);
        return 0;
    }

#    if defined(__x86_64__) || defined(__aarch64__)                            \
        || (defined(__riscv) && __riscv_xlen == 64)
    Elf64_Shdr *sections = (Elf64_Shdr *)shdr_buf;
#    else
    Elf32_Shdr *sections = (Elf32_Shdr *)shdr_buf;
#    endif

    // Look for .note.gnu.build-id section
    size_t build_id_len = 0;
    for (int i = 0; i < ehdr.e_shnum; i++) {
        if (sections[i].sh_type != SHT_NOTE) {
            continue;
        }

        size_t note_size = sections[i].sh_size;
        if (note_size > 4096) {
            continue; // Sanity check
        }

        void *note_buf = sentry_malloc(note_size);
        if (!note_buf) {
            continue;
        }

        uint64_t note_offset = elf_offset + sections[i].sh_offset;
        if (lseek(fd, (off_t)note_offset, SEEK_SET) != (off_t)note_offset
            || read(fd, note_buf, note_size) != (ssize_t)note_size) {
            sentry_free(note_buf);
            continue;
        }

        size_t desc_size;
        const void *desc = sentry__elf_find_note(
            note_buf, note_size, 4, NT_GNU_BUILD_ID, "GNU", 4, &desc_size);

        if (desc) {
            size_t len = desc_size < max_len ? desc_size : max_len;
            memcpy(build_id, desc, len);
            build_id_len = len;
            sentry_free(note_buf);
            goto done;
        }

        sentry_free(note_buf);
    }

done:
    sentry_free(shdr_buf);
    close(fd);
    return build_id_len;
}

/**
 * A symbol-table source for a module: either the module's own ELF file or
 * its split-debug companion located via the `.gnu_debuglink` section.
 * Cached per module so the section-header parse and the debug-file search
 * run once per module rather than once per frame.
 */
typedef struct {
    char sym_path[SENTRY_CRASH_MAX_PATH];
    int state; // 0 = unused, 1 = usable, -1 = no symbol table found
    uint16_t e_type; // e_type of the loaded module (st_value semantics)
    uint64_t symtab_off;
    uint64_t symtab_size;
    uint64_t strtab_off;
    uint64_t strtab_size;
} sym_source_t;

// Upper bound on a resolved symbol name; mirrors dbghelp's MAX_SYM_NAME.
#    define SENTRY_MAX_SYM_NAME 2000

// Direct-mapped by module index; see get_sym_source. Being BSS, only the
// slots touched during resolution are committed to physical memory.
#    if defined(SENTRY_PLATFORM_ANDROID)
// Each daemon thread of the Android crash service maps its own instead, which
// is zero-filled on demand the same way.
static __thread sym_source_t *g_sym_sources = NULL;
#    else
static sym_source_t g_sym_sources[SENTRY_CRASH_MAX_MODULES];
#    endif

/**
 * Parse the ELF file at `path` and record the location of its symbol table
 * in `src`. Prefers the full `.symtab` and only falls back to `.dynsym`
 * when `allow_dynsym` is set: the dynamic table covers exported symbols
 * only, so lookups against it are unreliable for binaries whose `.symtab`
 * was stripped. When `debuglink_out` is non-NULL, also extracts the file
 * name stored in a `.gnu_debuglink` section, if present.
 * Returns 1 when a usable symbol table was found, 0 otherwise.
 */
static int
elf_locate_symtab(const char *path, int allow_dynsym, sym_source_t *src,
    char *debuglink_out, size_t debuglink_out_size, uint16_t *e_type_out)
{
    if (debuglink_out && debuglink_out_size > 0) {
        debuglink_out[0] = '\0';
    }

    int fd = sentry__elf_open(path);
    if (fd < 0) {
        return 0;
    }

#    if defined(__x86_64__) || defined(__aarch64__)                            \
        || (defined(__riscv) && __riscv_xlen == 64)
    Elf64_Ehdr ehdr;
#    else
    Elf32_Ehdr ehdr;
#    endif
    if (read(fd, &ehdr, sizeof(ehdr)) != sizeof(ehdr)
        || memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0
        || !sentry__elf_is_native_class(ehdr.e_ident)
        || !sentry__elf_has_shdr_size(ehdr.e_ident, ehdr.e_shentsize)) {
        close(fd);
        return 0;
    }

    if (e_type_out) {
        *e_type_out = ehdr.e_type;
    }

    size_t shdr_size = (size_t)ehdr.e_shentsize * ehdr.e_shnum;
    void *shdr_buf = sentry_malloc(shdr_size);
    if (!shdr_buf) {
        close(fd);
        return 0;
    }

    if (lseek(fd, ehdr.e_shoff, SEEK_SET) != (off_t)ehdr.e_shoff
        || read(fd, shdr_buf, shdr_size) != (ssize_t)shdr_size) {
        sentry_free(shdr_buf);
        close(fd);
        return 0;
    }

#    if defined(__x86_64__) || defined(__aarch64__)                            \
        || (defined(__riscv) && __riscv_xlen == 64)
    Elf64_Shdr *sections = (Elf64_Shdr *)shdr_buf;
#    else
    Elf32_Shdr *sections = (Elf32_Shdr *)shdr_buf;
#    endif

    int symtab_idx = -1;
    int dynsym_idx = -1;
    for (int j = 0; j < ehdr.e_shnum; j++) {
        if (sections[j].sh_type == SHT_SYMTAB && symtab_idx < 0) {
            symtab_idx = j;
        } else if (sections[j].sh_type == SHT_DYNSYM && dynsym_idx < 0) {
            dynsym_idx = j;
        }
    }

    // Extract the .gnu_debuglink file name, identified via the section name
    // string table (the section has no dedicated sh_type).
    if (debuglink_out && ehdr.e_shstrndx < ehdr.e_shnum) {
        size_t shstr_size = sections[ehdr.e_shstrndx].sh_size;
        if (shstr_size > 0 && shstr_size <= 1024 * 1024) {
            char *shstr_buf = sentry_malloc(shstr_size);
            if (shstr_buf
                && lseek(fd, sections[ehdr.e_shstrndx].sh_offset, SEEK_SET)
                    == (off_t)sections[ehdr.e_shstrndx].sh_offset
                && read(fd, shstr_buf, shstr_size) == (ssize_t)shstr_size) {
                for (int j = 0; j < ehdr.e_shnum; j++) {
                    size_t name_off = sections[j].sh_name;
                    if (name_off >= shstr_size
                        || strnlen(shstr_buf + name_off, shstr_size - name_off)
                            == shstr_size - name_off
                        || strcmp(shstr_buf + name_off, ".gnu_debuglink")
                            != 0) {
                        continue;
                    }
                    // Content: NUL-terminated file name, padding, CRC32.
                    size_t link_size = sections[j].sh_size;
                    if (link_size < 5 || link_size > 4096 + 4) {
                        break;
                    }
                    char link_buf[4096 + 4];
                    if (lseek(fd, sections[j].sh_offset, SEEK_SET)
                            == (off_t)sections[j].sh_offset
                        && read(fd, link_buf, link_size)
                            == (ssize_t)link_size) {
                        size_t name_max = link_size - 4;
                        size_t name_len = strnlen(link_buf, name_max);
                        if (name_len > 0 && name_len < name_max
                            && name_len < debuglink_out_size) {
                            memcpy(debuglink_out, link_buf, name_len + 1);
                        }
                    }
                    break;
                }
            }
            sentry_free(shstr_buf);
        }
    }

    int chosen
        = symtab_idx >= 0 ? symtab_idx : (allow_dynsym ? dynsym_idx : -1);
    int found = 0;
    if (chosen >= 0
        && sentry__elf_has_sym_entsize(
            ehdr.e_ident, sections[chosen].sh_entsize)) {
        uint32_t strtab_idx = sections[chosen].sh_link;
        if (strtab_idx > 0 && strtab_idx < ehdr.e_shnum
            && sections[strtab_idx].sh_size > 0
            && (size_t)snprintf(
                   src->sym_path, sizeof(src->sym_path), "%s", path)
                < sizeof(src->sym_path)) {
            src->symtab_off = sections[chosen].sh_offset;
            src->symtab_size = sections[chosen].sh_size;
            src->strtab_off = sections[strtab_idx].sh_offset;
            src->strtab_size = sections[strtab_idx].sh_size;
            found = 1;
        }
    }

    sentry_free(shdr_buf);
    close(fd);
    return found;
}

/**
 * Resolve the symbol-table source for a module. If the module's own ELF was
 * stripped of its `.symtab`, follow the GDB split-debug conventions to find
 * the debug companion (`<dir>/<debuglink>`, `<dir>/.debug/<debuglink>`,
 * `/usr/lib/debug/<dir>/<debuglink>`), validated by GNU build-id equality.
 * Falls back to the module's `.dynsym` when no companion is found.
 * Returns NULL when the module has no usable symbol table.
 */
static const sym_source_t *
get_sym_source(const sentry_module_info_t *mod, uint32_t mod_idx)
{
    // The cache is direct-mapped by module index: within a frozen crash
    // context each index maps to exactly one module, so a slot is resolved at
    // most once and reused for every frame in that module. This covers all
    // modules the context can hold, so no frame is left unsymbolicated for
    // want of a cache slot.
#    if defined(SENTRY_PLATFORM_ANDROID)
    if (!g_sym_sources) {
        return NULL;
    }
#    endif
    sym_source_t *slot = &g_sym_sources[mod_idx];
    if (slot->state != 0) {
        return slot->state > 0 ? slot : NULL;
    }
    slot->state = -1;

    // 1) The module's own .symtab (also picks up the .gnu_debuglink name).
    char debuglink[4096];
    uint16_t e_type = ET_DYN;
    if (elf_locate_symtab(
            mod->name, 0, slot, debuglink, sizeof(debuglink), &e_type)) {
        slot->e_type = e_type;
        slot->state = 1;
        return slot;
    }

    // 2) The split-debug companion. Candidates are validated by comparing
    // GNU build-ids; when either file lacks one, the candidate is accepted
    // as-is (the CRC32 stored in .gnu_debuglink is not verified here).
    if (debuglink[0]) {
        uint8_t mod_bid[16];
        size_t mod_bid_len = extract_elf_build_id_for_module(
            mod->name, mod->elf_offset, mod_bid, sizeof(mod_bid));

        const char *slash = strrchr(mod->name, '/');
        int dir_len = slash ? (int)(slash - mod->name) : 0;

        char candidate[SENTRY_CRASH_MAX_PATH];
        for (int c = 0; slash && c < 3; c++) {
            int n;
            switch (c) {
            case 0:
                n = snprintf(candidate, sizeof(candidate), "%.*s/%s", dir_len,
                    mod->name, debuglink);
                break;
            case 1:
                n = snprintf(candidate, sizeof(candidate), "%.*s/.debug/%s",
                    dir_len, mod->name, debuglink);
                break;
            default:
                n = snprintf(candidate, sizeof(candidate),
                    "/usr/lib/debug%.*s/%s", dir_len, mod->name, debuglink);
                break;
            }
            if (n < 0 || (size_t)n >= sizeof(candidate)) {
                continue;
            }

            // The companion must carry a real .symtab; its .dynsym (if any)
            // adds nothing over the module's own.
            if (!elf_locate_symtab(candidate, 0, slot, NULL, 0, NULL)) {
                continue;
            }

            uint8_t dbg_bid[16];
            size_t dbg_bid_len = extract_elf_build_id_for_module(
                candidate, 0, dbg_bid, sizeof(dbg_bid));
            if (mod_bid_len && dbg_bid_len
                && (mod_bid_len != dbg_bid_len
                    || memcmp(mod_bid, dbg_bid, mod_bid_len) != 0)) {
                SENTRY_TRACEF(
                    "Split-debug candidate %s rejected: build-id mismatch",
                    candidate);
                continue;
            }

            SENTRY_DEBUGF("Using split-debug file %s for module %s", candidate,
                mod->name);
            slot->e_type = e_type;
            slot->state = 1;
            return slot;
        }
    }

    // 3) Fall back to the module's .dynsym.
    if (elf_locate_symtab(mod->name, 1, slot, NULL, 0, &e_type)) {
        slot->e_type = e_type;
        slot->state = 1;
        return slot;
    }

    return NULL;
}

/**
 * Find the symbol covering `sym_target` in the source's symbol table and
 * copy its name into `name_out`. The table is scanned in fixed-size chunks
 * and only the winning name is read from the string table, so large tables
 * (debug companions of big binaries) are never loaded wholesale. A symbol
 * only matches when the target lies within [st_value, st_value + st_size):
 * a nearest-preceding fallback without the size bound would attribute
 * addresses in symbol-table gaps to unrelated neighboring functions.
 * Returns 1 when a name was resolved.
 */
static int
sym_source_lookup(const sym_source_t *src, uint64_t sym_target, char *name_out,
    size_t name_out_size)
{
    int fd = sentry__elf_open(src->sym_path);
    if (fd < 0) {
        return 0;
    }

#    if defined(__x86_64__) || defined(__aarch64__)                            \
        || (defined(__riscv) && __riscv_xlen == 64)
    Elf64_Sym chunk[256];
#    else
    Elf32_Sym chunk[256];
#    endif

    uint64_t best_value = 0;
    uint64_t best_name_off = 0;
    int have_best = 0;

    uint64_t sym_count = src->symtab_size / sizeof(chunk[0]);
    for (uint64_t idx = 1; idx < sym_count;) {
        size_t n = sym_count - idx;
        if (n > sizeof(chunk) / sizeof(chunk[0])) {
            n = sizeof(chunk) / sizeof(chunk[0]);
        }
        ssize_t want = (ssize_t)(n * sizeof(chunk[0]));
        if (pread(fd, chunk, (size_t)want,
                (off_t)(src->symtab_off + idx * sizeof(chunk[0])))
            != want) {
            break;
        }

        for (size_t k = 0; k < n; k++) {
#    if defined(__x86_64__) || defined(__aarch64__)                            \
        || (defined(__riscv) && __riscv_xlen == 64)
            unsigned char sym_type = ELF64_ST_TYPE(chunk[k].st_info);
#    else
            unsigned char sym_type = ELF32_ST_TYPE(chunk[k].st_info);
#    endif
            if (sym_type != STT_FUNC && sym_type != STT_NOTYPE) {
                continue;
            }
            if (chunk[k].st_value == 0 || sym_target < chunk[k].st_value
                || sym_target - chunk[k].st_value >= chunk[k].st_size) {
                continue;
            }
            if ((!have_best || chunk[k].st_value > best_value)
                && chunk[k].st_name != 0
                && chunk[k].st_name < src->strtab_size) {
                best_value = chunk[k].st_value;
                best_name_off = chunk[k].st_name;
                have_best = 1;
            }
        }

        idx += n;
    }

    int resolved = 0;
    if (have_best) {
        size_t max_read = src->strtab_size - best_name_off;
        if (max_read > name_out_size - 1) {
            max_read = name_out_size - 1;
        }
        ssize_t got = pread(
            fd, name_out, max_read, (off_t)(src->strtab_off + best_name_off));
        if (got > 0) {
            name_out[got] = '\0';
            resolved = name_out[0] != '\0';
        }
    }

    close(fd);
    return resolved;
}

/**
 * Resolve the symbol name for a given instruction address from the ELF
 * symbol table of the containing module (or its split-debug companion) and
 * set the "function" key on the frame value.
 */
static void
enrich_frame_with_symbol(
    const sentry_crash_context_t *ctx, sentry_value_t frame, uint64_t addr)
{
    if (!ctx->symbolize_stacktraces) {
        return;
    }

    uint32_t module_count = MIN(ctx->module_count, SENTRY_CRASH_MAX_MODULES);
    for (uint32_t i = 0; i < module_count; i++) {
        const sentry_module_info_t *mod = &ctx->modules[i];
        if (addr < mod->base_address || addr >= mod->base_address + mod->size) {
            continue;
        }

        const sym_source_t *src = get_sym_source(mod, i);
        if (!src) {
            return;
        }

        // For ET_DYN (shared libs, PIE) st_value is base-relative; for
        // ET_EXEC (non-PIE) st_value is an absolute virtual address.
        uint64_t sym_target
            = src->e_type == ET_EXEC ? addr : addr - mod->base_address;

        char name[SENTRY_MAX_SYM_NAME];
        if (sym_source_lookup(src, sym_target, name, sizeof(name))) {
            sentry_value_set_by_key(
                frame, "function", sentry_value_new_string(name));
        }
        return;
    }
}

/**
 * Capture modules from /proc/<pid>/maps for debug_meta
 * This is called from the daemon to populate ctx->modules[] on Linux,
 * since the signal handler cannot safely enumerate modules.
 */
static void
capture_modules_from_proc_maps(sentry_crash_context_t *ctx)
{
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", ctx->crashed_pid);

    FILE *f = fopen(maps_path, "r");
    if (!f) {
        SENTRY_WARNF("Failed to open %s for module capture", maps_path);
        return;
    }

    char line[1024];
    ctx->module_count = 0;

    while (read_maps_line(f, line, sizeof(line))) {

        // Parse line: "start-end perms offset dev inode pathname"
        unsigned long long start, end, offset;
        char perms[5];
        int pathname_offset = 0;

        int parsed = sscanf(line, "%llx-%llx %4s %llx %*s %*s %n", &start, &end,
            perms, &offset, &pathname_offset);

        if (parsed < 4) {
            continue;
        }

        if (ctx->module_count >= SENTRY_CRASH_MAX_MODULES) {
            break;
        }

        // Must have a valid pathname (not [stack], [heap], etc.)
        if (pathname_offset <= 0 || line[pathname_offset] == '\0'
            || line[pathname_offset] == '[' || line[pathname_offset] == '\n') {
            continue; // No pathname or special mapping like [stack]
        }

        // Skip non-readable mappings
        if (perms[0] != 'r') {
            continue;
        }

        const char *pathname = line + pathname_offset;
        // Trim newline
        size_t len = strlen(pathname);
        if (len > 0 && pathname[len - 1] == '\n') {
            len--;
        }
        if (len == 0) {
            continue;
        }

        // Check if this file is already captured - if so, extend size if needed
        // A mapping at offset 0 starts another load of the file, unless the
        // file was captured last (small libraries can map all segments at
        // offset 0)
        sentry_module_info_t *existing_mod = NULL;
        for (uint32_t j = ctx->module_count; j > 0; j--) {
            sentry_module_info_t *other = &ctx->modules[j - 1];
            if (strncmp(other->name, pathname, len) == 0
                && other->name[len] == '\0') {
                // An ELF image inside a larger file only owns its load range
                if (other->elf_offset != 0) {
                    if (start >= other->base_address
                        && start < other->base_address + other->size) {
                        existing_mod = other;
                        break;
                    }
                    continue;
                }
                if (offset != 0 || j == ctx->module_count) {
                    existing_mod = other;
                }
                break;
            }
        }

        if (existing_mod) {
            // Update size to cover this mapping as well
            // The module spans from base_address to max(end) of all its
            // mappings
            uint64_t new_end = end;
            uint64_t current_end
                = existing_mod->base_address + existing_mod->size;
            if (new_end > current_end) {
                existing_mod->size = new_end - existing_mod->base_address;
            }
            continue;
        }

        sentry_module_info_t *mod = &ctx->modules[ctx->module_count];

        // Calculate base address: for PIE binaries, the file offset tells us
        // how far into the file this mapping starts, so we subtract it to get
        // the actual load base address
        mod->base_address = start - offset;
        // Initial size covers from base to end of this mapping
        mod->size = end - mod->base_address;

        // Copy pathname
        size_t copy_len
            = len < sizeof(mod->name) - 1 ? len : sizeof(mod->name) - 1;
        memcpy(mod->name, pathname, copy_len);
        mod->name[copy_len] = '\0';

        // An ELF image can also start inside a larger file, such as a library
        // that Android maps straight from an APK. Its load size is known up
        // front to group the image's other segments.
        mod->elf_offset = 0;
        if (offset != 0 && sentry__elf_is_file_at(mod->name, offset)) {
            uint64_t elf_size
                = sentry__elf_compute_size_from_phdrs(mod->name, offset);
            mod->elf_offset = offset;
            mod->base_address = start;
            mod->size = MAX(end - start, elf_size);
        } else if (offset > start || !sentry__elf_is_file(mod->name)) {
            continue;
        }

        // Extract Build ID from ELF file
        memset(mod->uuid, 0, sizeof(mod->uuid));
        mod->pdb_age = 0; // Not used on Linux, only for Windows PE modules
        extract_elf_build_id_for_module(
            mod->name, mod->elf_offset, mod->uuid, sizeof(mod->uuid));

        // Convert to little-endian GUID format for Sentry debug_id
        sentry__uuid_swap_guid_bytes(mod->uuid);

        SENTRY_TRACEF("Captured module: %s base=0x%llx size=0x%llx", mod->name,
            (unsigned long long)mod->base_address,
            (unsigned long long)mod->size);

        ctx->module_count++;
    }

    fclose(f);
    SENTRY_DEBUGF("Captured %u modules from /proc/%d/maps", ctx->module_count,
        ctx->crashed_pid);
}

/**
 * Enumerate threads from /proc/<pid>/task for the native event
 * This is called from the daemon to populate ctx->platform.threads[] on Linux,
 * since the signal handler can only capture the crashing thread.
 */
static void
enumerate_threads_from_proc(sentry_crash_context_t *ctx)
{
    char task_path[64];
    snprintf(task_path, sizeof(task_path), "/proc/%d/task", ctx->crashed_pid);

    DIR *dir = opendir(task_path);
    if (!dir) {
        SENTRY_WARNF("Failed to open %s for thread enumeration: %s", task_path,
            strerror(errno));
        return;
    }

    // Keep the crashed thread at index 0 (already captured by signal handler)
    pid_t crashed_tid = ctx->platform.threads[0].tid;
    size_t thread_count = 1; // Start at 1 since we already have crashed thread

    // Read thread name for the crashed thread (index 0)
    ctx->platform.threads[0].name[0] = '\0';
    {
        char comm_path[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/%d/task/%d/comm",
            ctx->crashed_pid, crashed_tid);
        FILE *comm_file = fopen(comm_path, "r");
        if (comm_file) {
            if (fgets(ctx->platform.threads[0].name,
                    sizeof(ctx->platform.threads[0].name), comm_file)) {
                // Trim trailing newline
                size_t len = strlen(ctx->platform.threads[0].name);
                if (len > 0 && ctx->platform.threads[0].name[len - 1] == '\n') {
                    ctx->platform.threads[0].name[len - 1] = '\0';
                }
            }
            fclose(comm_file);
        }
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) && thread_count < SENTRY_CRASH_MAX_THREADS) {
        if (entry->d_name[0] == '.') {
            continue;
        }

        pid_t tid = (pid_t)atoi(entry->d_name);
        if (tid <= 0 || tid == crashed_tid) {
            continue; // Skip invalid or already-captured crashed thread
        }

        // Add this thread (without full context - just the TID)
        ctx->platform.threads[thread_count].tid = tid;
        memset(&ctx->platform.threads[thread_count].context, 0,
            sizeof(ctx->platform.threads[thread_count].context));

        // Read thread name from /proc/[pid]/task/[tid]/comm
        ctx->platform.threads[thread_count].name[0] = '\0';
        char comm_path[64];
        snprintf(comm_path, sizeof(comm_path), "/proc/%d/task/%d/comm",
            ctx->crashed_pid, tid);
        FILE *comm_file = fopen(comm_path, "r");
        if (comm_file) {
            if (fgets(ctx->platform.threads[thread_count].name,
                    sizeof(ctx->platform.threads[thread_count].name),
                    comm_file)) {
                // Trim trailing newline
                size_t len = strlen(ctx->platform.threads[thread_count].name);
                if (len > 0
                    && ctx->platform.threads[thread_count].name[len - 1]
                        == '\n') {
                    ctx->platform.threads[thread_count].name[len - 1] = '\0';
                }
            }
            fclose(comm_file);
        }

        thread_count++;
    }

    closedir(dir);

    ctx->platform.num_threads = thread_count;
    SENTRY_DEBUGF("Enumerated %zu threads from /proc/%d/task", thread_count,
        ctx->crashed_pid);
}
#endif // SENTRY_PLATFORM_LINUX || SENTRY_PLATFORM_ANDROID

#if defined(SENTRY_PLATFORM_MACOS)
#    include <libkern/OSByteOrder.h>
#    include <mach-o/fat.h>
#    include <mach-o/loader.h>
#    include <mach-o/nlist.h>

// Upper bound on a resolved symbol name; mirrors dbghelp's MAX_SYM_NAME.
#    define SENTRY_MAX_SYM_NAME 2000

#    if defined(__x86_64__)
#        define SENTRY_MACHO_CPU_TYPE CPU_TYPE_X86_64
#    elif defined(__aarch64__)
#        define SENTRY_MACHO_CPU_TYPE CPU_TYPE_ARM64
#    endif

/**
 * Location of the symbol/string tables and the LC_FUNCTION_STARTS payload
 * within a Mach-O file. All offsets are absolute file offsets (already
 * adjusted for the fat slice on universal binaries).
 */
typedef struct {
    char path[SENTRY_CRASH_MAX_PATH];
    int state; // 0 = unused, 1 = usable, -1 = no symbol table found
    uint64_t text_vmaddr; // unslid __TEXT vmaddr of this image
    uint64_t symtab_off;
    uint32_t nsyms;
    uint64_t strtab_off;
    uint32_t strtab_size;
    uint64_t fn_starts_off;
    uint32_t fn_starts_size; // 0 when LC_FUNCTION_STARTS is absent
} macho_sym_info_t;

/**
 * Per-module symbol sources: the module's own symbol table plus the dSYM
 * companion consulted when the module was stripped of local symbols. The
 * companion is resolved lazily on the first lookup miss in the module's
 * own table.
 */
typedef struct {
    macho_sym_info_t own;
    macho_sym_info_t dsym;
} sym_source_t;

// Direct-mapped by module index; see enrich_frame_with_symbol. Being BSS,
// only the slots touched during resolution are committed to physical memory.
static sym_source_t g_sym_sources[SENTRY_CRASH_MAX_MODULES];

static int
is_zero_uuid(const uint8_t uuid[16])
{
    for (int i = 0; i < 16; i++) {
        if (uuid[i]) {
            return 0;
        }
    }
    return 1;
}

/**
 * Parse the Mach-O file at `path` and record the location of its symbol
 * table, its __TEXT vmaddr and its LC_FUNCTION_STARTS payload in `info`;
 * the LC_UUID is reported via `uuid_out` for validation against the loaded
 * image. Universal (fat) binaries are resolved to the slice matching the
 * daemon's own architecture, which on macOS always matches the crashed
 * process. Returns 1 when a usable symbol table was found, 0 otherwise
 * (`info` may still carry usable function-starts data in that case).
 */
static int
macho_locate_symtab(const char *path, macho_sym_info_t *info, uint8_t *uuid_out,
    int *has_uuid_out)
{
    memset(info, 0, sizeof(*info));
    *has_uuid_out = 0;
    if ((size_t)snprintf(info->path, sizeof(info->path), "%s", path)
        >= sizeof(info->path)) {
        return 0;
    }

    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }

    // Universal binaries store fat headers big-endian.
    uint64_t slice_off = 0;
    struct fat_header fh;
    if (pread(fd, &fh, sizeof(fh), 0) != sizeof(fh)) {
        close(fd);
        return 0;
    }
    if (fh.magic == FAT_MAGIC || fh.magic == FAT_CIGAM
        || fh.magic == FAT_MAGIC_64 || fh.magic == FAT_CIGAM_64) {
        int is64 = fh.magic == FAT_MAGIC_64 || fh.magic == FAT_CIGAM_64;
        uint32_t nfat = OSSwapBigToHostInt32(fh.nfat_arch);
        if (nfat > 128) {
            close(fd);
            return 0;
        }
        for (uint32_t i = 0; i < nfat && !slice_off; i++) {
            if (is64) {
                struct fat_arch_64 fa;
                if (pread(fd, &fa, sizeof(fa),
                        (off_t)(sizeof(fh) + i * sizeof(fa)))
                    != sizeof(fa)) {
                    break;
                }
                if ((cpu_type_t)OSSwapBigToHostInt32((uint32_t)fa.cputype)
                    == SENTRY_MACHO_CPU_TYPE) {
                    slice_off = OSSwapBigToHostInt64(fa.offset);
                }
            } else {
                struct fat_arch fa;
                if (pread(fd, &fa, sizeof(fa),
                        (off_t)(sizeof(fh) + i * sizeof(fa)))
                    != sizeof(fa)) {
                    break;
                }
                if ((cpu_type_t)OSSwapBigToHostInt32((uint32_t)fa.cputype)
                    == SENTRY_MACHO_CPU_TYPE) {
                    slice_off = OSSwapBigToHostInt32(fa.offset);
                }
            }
        }
        if (!slice_off) {
            close(fd);
            return 0;
        }
    }

    struct mach_header_64 mh;
    if (pread(fd, &mh, sizeof(mh), (off_t)slice_off) != sizeof(mh)
        || mh.magic != MH_MAGIC_64 || mh.cputype != SENTRY_MACHO_CPU_TYPE) {
        close(fd);
        return 0;
    }

    // Cap keeps a corrupt sizeofcmds from driving a huge allocation.
    if (mh.sizeofcmds == 0 || mh.sizeofcmds > 32 * 1024 * 1024) {
        close(fd);
        return 0;
    }
    uint8_t *cmds = sentry_malloc(mh.sizeofcmds);
    if (!cmds
        || pread(fd, cmds, mh.sizeofcmds, (off_t)(slice_off + sizeof(mh)))
            != (ssize_t)mh.sizeofcmds) {
        sentry_free(cmds);
        close(fd);
        return 0;
    }
    close(fd);

    int have_text = 0;
    struct symtab_command symtab;
    int have_symtab = 0;

    uint32_t pos = 0;
    for (uint32_t i = 0; i < mh.ncmds; i++) {
        if (pos + sizeof(struct load_command) > mh.sizeofcmds) {
            break;
        }
        const struct load_command *lc
            = (const struct load_command *)(cmds + pos);
        if (lc->cmdsize < sizeof(struct load_command)
            || lc->cmdsize > mh.sizeofcmds - pos) {
            break;
        }

        if (lc->cmd == LC_SEGMENT_64
            && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg
                = (const struct segment_command_64 *)lc;
            if (strncmp(seg->segname, SEG_TEXT, sizeof(seg->segname)) == 0) {
                info->text_vmaddr = seg->vmaddr;
                have_text = 1;
            }
        } else if (lc->cmd == LC_SYMTAB
            && lc->cmdsize >= sizeof(struct symtab_command)) {
            symtab = *(const struct symtab_command *)lc;
            have_symtab = 1;
        } else if (lc->cmd == LC_FUNCTION_STARTS
            && lc->cmdsize >= sizeof(struct linkedit_data_command)) {
            const struct linkedit_data_command *led
                = (const struct linkedit_data_command *)lc;
            info->fn_starts_off = slice_off + led->dataoff;
            info->fn_starts_size = led->datasize;
        } else if (lc->cmd == LC_UUID
            && lc->cmdsize >= sizeof(struct uuid_command)) {
            memcpy(uuid_out, ((const struct uuid_command *)lc)->uuid, 16);
            *has_uuid_out = 1;
        }

        pos += lc->cmdsize;
    }
    sentry_free(cmds);

    // Function starts are deltas from the __TEXT vmaddr; without it they
    // cannot be interpreted.
    if (!have_text) {
        info->fn_starts_size = 0;
        return 0;
    }
    if (!have_symtab || symtab.nsyms == 0 || symtab.strsize == 0) {
        return 0;
    }
    info->symtab_off = slice_off + symtab.symoff;
    info->nsyms = symtab.nsyms;
    info->strtab_off = slice_off + symtab.stroff;
    info->strtab_size = symtab.strsize;
    return 1;
}

/**
 * Find the start address of the function containing `target` (an unslid
 * vmaddr) using the module's LC_FUNCTION_STARTS payload (ULEB128 deltas
 * accumulating from the __TEXT vmaddr). The payload survives `strip`, so
 * it bounds symbol matches even when the symbol table doesn't: without the
 * bound, addresses in symbol-table gaps would be attributed to unrelated
 * neighboring functions (the ELF resolver gets the same guarantee from
 * st_size). Returns 1 and sets `start_out` when the target falls at or
 * after some function start, 0 otherwise.
 */
static int
fn_starts_find(
    const macho_sym_info_t *info, uint64_t target, uint64_t *start_out)
{
    // The payload is a few MB even for very large binaries; read it whole.
    if (info->fn_starts_size == 0 || info->fn_starts_size > 64 * 1024 * 1024) {
        return 0;
    }
    int fd = open(info->path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }
    uint8_t *buf = sentry_malloc(info->fn_starts_size);
    if (!buf
        || pread(fd, buf, info->fn_starts_size, (off_t)info->fn_starts_off)
            != (ssize_t)info->fn_starts_size) {
        sentry_free(buf);
        close(fd);
        return 0;
    }
    close(fd);

    uint64_t address = info->text_vmaddr;
    uint64_t prev = 0;
    int have_prev = 0;
    size_t pos = 0;
    while (pos < info->fn_starts_size) {
        uint64_t delta = 0;
        unsigned shift = 0;
        int complete = 0;
        while (pos < info->fn_starts_size && shift < 64) {
            uint8_t byte = buf[pos++];
            delta |= (uint64_t)(byte & 0x7f) << shift;
            shift += 7;
            if (!(byte & 0x80)) {
                complete = 1;
                break;
            }
        }
        if (!complete || delta == 0) {
            break; // truncated entry or zero-padding terminator
        }
        address += delta;
        if (address > target) {
            break;
        }
        prev = address;
        have_prev = 1;
    }
    sentry_free(buf);

    if (!have_prev) {
        return 0;
    }
    *start_out = prev;
    return 1;
}

/**
 * Resolve the dSYM companion for a module following the standard bundle
 * layout `<X>.dSYM/Contents/Resources/DWARF/<binary>`. Candidates are
 * checked next to the module itself and - for executables nested in an
 * .app bundle (the Unreal Engine packaged-game layout) - next to the
 * bundle. Candidates are validated by LC_UUID equality with the loaded
 * image; a companion without a matching UUID would resolve unrelated
 * names.
 */
static void
resolve_dsym(const sentry_module_info_t *mod, macho_sym_info_t *info)
{
    static const char app_suffix[] = ".app/Contents/MacOS/";

    const char *slash = strrchr(mod->name, '/');
    const char *base = slash ? slash + 1 : mod->name;
    size_t base_len = strlen(base);

    char candidate[SENTRY_CRASH_MAX_PATH];
    for (int c = 0; c < 2; c++) {
        int n;
        if (c == 0) {
            n = snprintf(candidate, sizeof(candidate),
                "%s.dSYM/Contents/Resources/DWARF/%s", mod->name, base);
        } else {
            // <dir>/<name>.app/Contents/MacOS/<name> -> <dir>/<name>.dSYM
            size_t suffix_len = base_len + (sizeof(app_suffix) - 1) + base_len;
            size_t full_len = strlen(mod->name);
            if (full_len <= suffix_len) {
                continue;
            }
            size_t app_pos = full_len - suffix_len;
            if (strncmp(mod->name + app_pos, base, base_len) != 0
                || strncmp(mod->name + app_pos + base_len, app_suffix,
                       sizeof(app_suffix) - 1)
                    != 0) {
                continue;
            }
            n = snprintf(candidate, sizeof(candidate),
                "%.*s%s.dSYM/Contents/Resources/DWARF/%s", (int)app_pos,
                mod->name, base, base);
        }
        if (n < 0 || (size_t)n >= sizeof(candidate)) {
            continue;
        }

        uint8_t uuid[16];
        int has_uuid = 0;
        if (!macho_locate_symtab(candidate, info, uuid, &has_uuid)) {
            continue;
        }
        if (has_uuid && !is_zero_uuid(mod->uuid)
            && memcmp(uuid, mod->uuid, 16) != 0) {
            SENTRY_TRACEF(
                "dSYM candidate %s rejected: UUID mismatch", candidate);
            continue;
        }

        SENTRY_DEBUGF("Using dSYM %s for module %s", candidate, mod->name);
        info->state = 1;
        return;
    }

    info->state = -1;
}

/**
 * Find the symbol covering `target` (an unslid vmaddr in `info`'s address
 * space) in the file's symbol table and copy its name into `name_out`. The
 * table is scanned in fixed-size chunks and only the winning name is read
 * from the string table, so large tables (dSYM companions of big binaries)
 * are never loaded wholesale. When `fn_start` is non-NULL only a symbol
 * placed exactly at the containing function's entry matches (Mach-O nlist
 * entries carry no size, so nothing looser can be validated). Returns 1
 * when a name was resolved.
 */
static int
macho_sym_lookup(const macho_sym_info_t *info, uint64_t target,
    const uint64_t *fn_start, char *name_out, size_t name_out_size)
{
    int fd = open(info->path, O_RDONLY);
    if (fd < 0) {
        return 0;
    }

    struct nlist_64 chunk[256];

    uint64_t best_value = 0;
    uint32_t best_strx = 0;
    int have_best = 0;

    for (uint32_t idx = 0; idx < info->nsyms && !(have_best && fn_start);) {
        size_t n = info->nsyms - idx;
        if (n > sizeof(chunk) / sizeof(chunk[0])) {
            n = sizeof(chunk) / sizeof(chunk[0]);
        }
        ssize_t want = (ssize_t)(n * sizeof(chunk[0]));
        if (pread(fd, chunk, (size_t)want,
                (off_t)(info->symtab_off + (uint64_t)idx * sizeof(chunk[0])))
            != want) {
            break;
        }

        for (size_t k = 0; k < n; k++) {
            uint8_t type = chunk[k].n_type;
            if ((type & N_STAB) || (type & N_TYPE) != N_SECT) {
                continue;
            }
            uint64_t value = chunk[k].n_value;
            uint32_t strx = chunk[k].n_un.n_strx;
            if (value == 0 || strx == 0 || strx >= info->strtab_size) {
                continue;
            }
            if (fn_start) {
                if (value == *fn_start) {
                    best_value = value;
                    best_strx = strx;
                    have_best = 1;
                    break;
                }
            } else if (value <= target && (!have_best || value > best_value)) {
                best_value = value;
                best_strx = strx;
                have_best = 1;
            }
        }

        idx += (uint32_t)n;
    }

    int resolved = 0;
    if (have_best) {
        size_t max_read = info->strtab_size - best_strx;
        if (max_read > name_out_size - 1) {
            max_read = name_out_size - 1;
        }
        ssize_t got = pread(
            fd, name_out, max_read, (off_t)(info->strtab_off + best_strx));
        if (got > 0) {
            name_out[got] = '\0';
            resolved = name_out[0] != '\0';
        }
    }

    close(fd);
    return resolved;
}

/**
 * Resolve the symbol name for a given instruction address from the Mach-O
 * symbol table of the containing module (or its dSYM companion when the
 * module was stripped of local symbols) and set the "function" key on the
 * frame value.
 */
static void
enrich_frame_with_symbol(
    const sentry_crash_context_t *ctx, sentry_value_t frame, uint64_t addr)
{
    if (!ctx->symbolize_stacktraces) {
        return;
    }

    uint32_t module_count = MIN(ctx->module_count, SENTRY_CRASH_MAX_MODULES);
    for (uint32_t i = 0; i < module_count; i++) {
        const sentry_module_info_t *mod = &ctx->modules[i];
        if (addr < mod->base_address || addr >= mod->base_address + mod->size) {
            continue;
        }

        // The cache is direct-mapped by module index: within a frozen crash
        // context each index maps to exactly one module, so a slot is
        // resolved at most once and reused for every frame in that module.
        sym_source_t *slot = &g_sym_sources[i];
        if (slot->own.state == 0) {
            uint8_t uuid[16];
            int has_uuid = 0;
            int usable
                = macho_locate_symtab(mod->name, &slot->own, uuid, &has_uuid);
            // A stale binary on disk would resolve unrelated names; trust
            // the file only when its UUID matches the loaded image.
            if (has_uuid && !is_zero_uuid(mod->uuid)
                && memcmp(uuid, mod->uuid, 16) != 0) {
                SENTRY_TRACEF(
                    "Module file %s rejected: UUID mismatch", mod->name);
                usable = 0;
                slot->own.fn_starts_size = 0;
            }
            slot->own.state = usable ? 1 : -1;
        }

        uint64_t fn_start_rel = 0;
        int have_bounds = 0;
        if (slot->own.fn_starts_size > 0) {
            uint64_t own_target
                = addr - mod->base_address + slot->own.text_vmaddr;
            uint64_t fn_start = 0;
            if (!fn_starts_find(&slot->own, own_target, &fn_start)) {
                // Not covered by any known function: an unresolved frame
                // beats a wrong name.
                return;
            }
            fn_start_rel = fn_start - slot->own.text_vmaddr;
            have_bounds = 1;
        }

        char name[SENTRY_MAX_SYM_NAME];
        int resolved = 0;
        if (slot->own.state > 0) {
            uint64_t target = addr - mod->base_address + slot->own.text_vmaddr;
            uint64_t fn_start = fn_start_rel + slot->own.text_vmaddr;
            resolved = macho_sym_lookup(&slot->own, target,
                have_bounds ? &fn_start : NULL, name, sizeof(name));
        }
        if (!resolved) {
            // A miss in the module's own table typically means stripped
            // local symbols.
            if (slot->dsym.state == 0) {
                resolve_dsym(mod, &slot->dsym);
            }
            if (slot->dsym.state > 0) {
                uint64_t target
                    = addr - mod->base_address + slot->dsym.text_vmaddr;
                uint64_t fn_start = fn_start_rel + slot->dsym.text_vmaddr;
                resolved = macho_sym_lookup(&slot->dsym, target,
                    have_bounds ? &fn_start : NULL, name, sizeof(name));
            }
        }

        if (resolved) {
            // Mach-O symbol names carry the C-ABI leading underscore.
            const char *fn_name = name[0] == '_' ? name + 1 : name;
            sentry_value_set_by_key(
                frame, "function", sentry_value_new_string(fn_name));
        }
        return;
    }
}
#endif // SENTRY_PLATFORM_MACOS

#if defined(SENTRY_PLATFORM_WINDOWS)
#    include <psapi.h>
#    include <tlhelp32.h>

/**
 * Custom read memory callback for StackWalk64 to read from crashed process
 */
static BOOL CALLBACK
stack_walk_read_memory(HANDLE hProcess, DWORD64 lpBaseAddress, PVOID lpBuffer,
    DWORD nSize, LPDWORD lpNumberOfBytesRead)
{
    (void)hProcess; // Use our global handle instead
    SIZE_T bytesRead = 0;
    BOOL result = ReadProcessMemory(g_stack_walk_process,
        (LPCVOID)(uintptr_t)lpBaseAddress, lpBuffer, nSize, &bytesRead);
    if (lpNumberOfBytesRead) {
        *lpNumberOfBytesRead = (DWORD)bytesRead;
    }
    return result;
}

/**
 * Walk stack using StackWalk64 for out-of-process unwinding
 * Returns number of frames captured
 */
static size_t
walk_stack_with_dbghelp(HANDLE hProcess, DWORD crashed_tid,
    const CONTEXT *ctx_record, const sentry_crash_context_t *crash_ctx,
    sentry_frame_info_t *frames, size_t max_frames)
{
    // Open thread handle for the crashed thread
    HANDLE hThread = OpenThread(
        THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, crashed_tid);
    if (!hThread) {
        SENTRY_WARNF("Failed to open thread %lu for stack walk",
            (unsigned long)crashed_tid);
        return 0;
    }

    // Set up global handle for read callback
    g_stack_walk_process = hProcess;

    // Build a dbghelp search path from every loaded module's directory so it
    // can find each module's PDB next to its DLL and resolve symbols
    static wchar_t *s_sym_search_path = NULL;
    static BOOL s_sym_search_path_built = FALSE;
    if (!s_sym_search_path_built && crash_ctx && crash_ctx->module_count > 0) {
        s_sym_search_path_built = TRUE;
        uint32_t module_count
            = MIN(crash_ctx->module_count, SENTRY_CRASH_MAX_MODULES);
        sentry_stringbuilder_t sb;
        sentry__stringbuilder_init(&sb);
        size_t appended = 0;
        for (uint32_t mi = 0; mi < module_count; mi++) {
            const char *path = crash_ctx->modules[mi].name;
            size_t dir_len = 0;
            for (size_t k = 0; path[k]; k++) {
                if (path[k] == '\\' || path[k] == '/') {
                    dir_len = k;
                }
            }
            if (dir_len == 0) {
                continue;
            }
            // de-duplicate the directory against earlier modules
            BOOL dup = FALSE;
            for (uint32_t pj = 0; pj < mi && !dup; pj++) {
                const char *pp = crash_ctx->modules[pj].name;
                size_t pj_len = 0;
                for (size_t k = 0; pp[k]; k++) {
                    if (pp[k] == '\\' || pp[k] == '/') {
                        pj_len = k;
                    }
                }
                dup = (pj_len == dir_len && _strnicmp(pp, path, dir_len) == 0);
            }
            if (dup) {
                continue;
            }
            if (appended++) {
                sentry__stringbuilder_append_char(&sb, ';');
            }
            sentry__stringbuilder_append_buf(&sb, path, dir_len);
        }
        char *path_utf8 = sentry__stringbuilder_into_string(&sb);
        if (!sentry__string_empty(path_utf8)) {
            s_sym_search_path = sentry__string_to_wstr(path_utf8);
        }
        sentry_free(path_utf8);
    }
    if (s_sym_search_path) {
        SymSetSearchPathW(hProcess, s_sym_search_path);
    }

    CONTEXT ctx = *ctx_record;
    STACKFRAME64 stack_frame;
    memset(&stack_frame, 0, sizeof(stack_frame));

    DWORD machine_type;
#    if defined(_M_AMD64)
    machine_type = IMAGE_FILE_MACHINE_AMD64;
    stack_frame.AddrPC.Offset = ctx.Rip;
    stack_frame.AddrFrame.Offset = ctx.Rbp;
    stack_frame.AddrStack.Offset = ctx.Rsp;
#    elif defined(_M_IX86)
    machine_type = IMAGE_FILE_MACHINE_I386;
    stack_frame.AddrPC.Offset = ctx.Eip;
    stack_frame.AddrFrame.Offset = ctx.Ebp;
    stack_frame.AddrStack.Offset = ctx.Esp;
#    elif defined(_M_ARM64)
    machine_type = IMAGE_FILE_MACHINE_ARM64;
    stack_frame.AddrPC.Offset = ctx.Pc;
#        if defined(NONAMELESSUNION)
    stack_frame.AddrFrame.Offset = ctx.DUMMYUNIONNAME.DUMMYSTRUCTNAME.Fp;
#        else
    stack_frame.AddrFrame.Offset = ctx.Fp;
#        endif
    stack_frame.AddrStack.Offset = ctx.Sp;
#    elif defined(_M_ARM)
    machine_type = IMAGE_FILE_MACHINE_ARM;
    stack_frame.AddrPC.Offset = ctx.Pc;
    stack_frame.AddrFrame.Offset = ctx.R11;
    stack_frame.AddrStack.Offset = ctx.Sp;
#    else
    // Unsupported architecture
    CloseHandle(hThread);
    return 0;
#    endif
    stack_frame.AddrPC.Mode = AddrModeFlat;
    stack_frame.AddrFrame.Mode = AddrModeFlat;
    stack_frame.AddrStack.Mode = AddrModeFlat;

    const size_t sym_info_size
        = sizeof(SYMBOL_INFOW) + MAX_SYM_NAME * sizeof(WCHAR);
    SYMBOL_INFOW *sym_info = crash_ctx && crash_ctx->symbolize_stacktraces
        ? (SYMBOL_INFOW *)sentry_malloc(sym_info_size)
        : NULL;

    size_t frame_count = 0;
    while (frame_count < max_frames
        && StackWalk64(machine_type, hProcess, hThread, &stack_frame, &ctx,
            stack_walk_read_memory, SymFunctionTableAccess64,
            SymGetModuleBase64, NULL)) {
        if (stack_frame.AddrPC.Offset == 0) {
            break;
        }
        memset(&frames[frame_count], 0, sizeof(sentry_frame_info_t));
        frames[frame_count].instruction_addr
            = (void *)(uintptr_t)stack_frame.AddrPC.Offset;

        if (sym_info) {
            memset(sym_info, 0, sym_info_size);
            sym_info->SizeOfStruct = sizeof(SYMBOL_INFOW);
            sym_info->MaxNameLen = MAX_SYM_NAME;

            // reject SYMFLAG_EXPORT: export fallback can misidentify functions
            if (SymFromAddrW(
                    hProcess, stack_frame.AddrPC.Offset, NULL, sym_info)
                && !(sym_info->Flags & SYMFLAG_EXPORT)) {
                frames[frame_count].symbol
                    = sentry__string_from_wstr(sym_info->Name);
                frames[frame_count].symbol_addr
                    = (void *)(uintptr_t)sym_info->Address;
            }
        }

        SENTRY_TRACEF("StackWalk64 frame %zu: 0x%llx %s", frame_count,
            (unsigned long long)stack_frame.AddrPC.Offset,
            frames[frame_count].symbol ? frames[frame_count].symbol : "");
        frame_count++;
    }

    sentry_free(sym_info);

    CloseHandle(hThread);

    SENTRY_TRACEF("StackWalk64 captured %zu frames", frame_count);
    return frame_count;
}

/**
 * Extract PE TimeDateStamp from a module file for code_id
 * Returns 0 on failure
 */
static DWORD
get_pe_timestamp(const char *module_path)
{
    HANDLE hFile = CreateFileA(module_path, GENERIC_READ, FILE_SHARE_READ, NULL,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        return 0;
    }

    // Read DOS header
    IMAGE_DOS_HEADER dos_header;
    DWORD bytes_read;
    if (!ReadFile(hFile, &dos_header, sizeof(dos_header), &bytes_read, NULL)
        || bytes_read != sizeof(dos_header) || dos_header.e_magic != 0x5A4D) {
        CloseHandle(hFile);
        return 0;
    }

    // Seek to PE header
    if (SetFilePointer(hFile, dos_header.e_lfanew, NULL, FILE_BEGIN)
        == INVALID_SET_FILE_POINTER) {
        CloseHandle(hFile);
        return 0;
    }

    // Read PE signature and COFF header
    DWORD pe_sig;
    IMAGE_FILE_HEADER coff_header;
    if (!ReadFile(hFile, &pe_sig, sizeof(pe_sig), &bytes_read, NULL)
        || bytes_read != sizeof(pe_sig) || pe_sig != 0x00004550) {
        CloseHandle(hFile);
        return 0;
    }
    if (!ReadFile(hFile, &coff_header, sizeof(coff_header), &bytes_read, NULL)
        || bytes_read != sizeof(coff_header)) {
        CloseHandle(hFile);
        return 0;
    }

    CloseHandle(hFile);
    return coff_header.TimeDateStamp;
}

// CodeView signature for PDB 7.0 format (RSDS)
#    define CV_SIGNATURE_RSDS 0x53445352

/**
 * CodeView PDB 7.0 debug info structure
 */
struct CodeViewRecord70 {
    uint32_t signature;
    GUID pdb_signature;
    uint32_t pdb_age;
    char pdb_filename[1];
};

/**
 * Extract PDB debug info (GUID, age, and filename) from a module in another
 * process. Uses ReadProcessMemory to read PE headers from the crashed process.
 *
 * @param hProcess Handle to the crashed process
 * @param module_base Base address of the module in the crashed process
 * @param uuid Output: 16-byte PDB GUID (set to zeros on failure)
 * @param pdb_age Output: PDB age value (set to 0 on failure)
 * @param pdb_name Output: PDB filename buffer (set to empty on failure)
 * @param pdb_name_size Size of pdb_name buffer
 * @return true if PDB info was successfully extracted
 */
static bool
extract_pdb_info_from_process(HANDLE hProcess, uint64_t module_base,
    uint8_t *uuid, uint32_t *pdb_age, char *pdb_name, size_t pdb_name_size)
{
    // Initialize outputs to zero/empty
    memset(uuid, 0, 16);
    *pdb_age = 0;
    if (pdb_name && pdb_name_size > 0) {
        pdb_name[0] = '\0';
    }

    if (!module_base) {
        return false;
    }

    // Read DOS header
    IMAGE_DOS_HEADER dos_header;
    SIZE_T bytes_read;
    if (!ReadProcessMemory(hProcess, (LPCVOID)(uintptr_t)module_base,
            &dos_header, sizeof(dos_header), &bytes_read)
        || bytes_read != sizeof(dos_header)
        || dos_header.e_magic != IMAGE_DOS_SIGNATURE) {
        return false;
    }

    // Read NT headers
    IMAGE_NT_HEADERS nt_headers;
    uint64_t nt_headers_addr = module_base + (uint64_t)dos_header.e_lfanew;
    if (!ReadProcessMemory(hProcess, (LPCVOID)(uintptr_t)nt_headers_addr,
            &nt_headers, sizeof(nt_headers), &bytes_read)
        || bytes_read != sizeof(nt_headers)
        || nt_headers.Signature != IMAGE_NT_SIGNATURE) {
        return false;
    }

    // Get debug directory
    IMAGE_DATA_DIRECTORY debug_dir
        = nt_headers.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];

    if (debug_dir.VirtualAddress == 0 || debug_dir.Size == 0) {
        // No debug directory
        return false;
    }

    // Iterate through debug directory entries
    size_t entry_count = debug_dir.Size / sizeof(IMAGE_DEBUG_DIRECTORY);
    for (size_t i = 0; i < entry_count; i++) {
        IMAGE_DEBUG_DIRECTORY debug_entry;
        uint64_t entry_addr = module_base + debug_dir.VirtualAddress
            + i * sizeof(IMAGE_DEBUG_DIRECTORY);

        if (!ReadProcessMemory(hProcess, (LPCVOID)(uintptr_t)entry_addr,
                &debug_entry, sizeof(debug_entry), &bytes_read)
            || bytes_read != sizeof(debug_entry)) {
            continue;
        }

        // Look for CodeView debug info
        if (debug_entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW) {
            continue;
        }

        // Read CodeView header (just the fixed part, not the variable filename)
        // The structure is: signature (4) + GUID (16) + age (4) + filename[]
        uint8_t cv_header[24]; // signature + GUID + age
        uint64_t cv_addr = module_base + debug_entry.AddressOfRawData;

        if (!ReadProcessMemory(hProcess, (LPCVOID)(uintptr_t)cv_addr, cv_header,
                sizeof(cv_header), &bytes_read)
            || bytes_read != sizeof(cv_header)) {
            continue;
        }

        // Check for RSDS signature (PDB 7.0)
        uint32_t cv_sig;
        memcpy(&cv_sig, cv_header, sizeof(cv_sig));
        if (cv_sig != CV_SIGNATURE_RSDS) {
            continue;
        }

        // Extract GUID (bytes 4-19)
        memcpy(uuid, cv_header + 4, 16);

        // Extract age (bytes 20-23)
        memcpy(pdb_age, cv_header + 20, sizeof(*pdb_age));

        // Extract PDB filename (variable length, null-terminated, starts at
        // byte 24) The filename can be up to (SizeOfData - 24) bytes
        if (pdb_name && pdb_name_size > 0) {
            size_t max_filename_len = pdb_name_size - 1;
            if (debug_entry.SizeOfData > 24) {
                size_t available = debug_entry.SizeOfData - 24;
                if (available < max_filename_len) {
                    max_filename_len = available;
                }
            }
            uint64_t filename_addr = cv_addr + 24;
            SIZE_T filename_read;
            if (ReadProcessMemory(hProcess, (LPCVOID)(uintptr_t)filename_addr,
                    pdb_name, max_filename_len, &filename_read)) {
                pdb_name[filename_read] = '\0';
                // Ensure null termination within buffer
                pdb_name[pdb_name_size - 1] = '\0';
            }
        }

        SENTRY_TRACEF("Extracted PDB info: age=%u, pdb=%s", *pdb_age,
            pdb_name ? pdb_name : "(null)");
        return true;
    }

    return false;
}

#    if defined(_MSC_VER)
#        pragma warning(push)
#        pragma warning(disable : 6262) // fits the default 1 MB stack
#    endif
/**
 * Capture modules from the crashed process for debug_meta on Windows
 */
static void
capture_modules_from_process(sentry_crash_context_t *ctx)
{
    HANDLE hProcess = OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, ctx->crashed_pid);
    if (!hProcess) {
        SENTRY_WARNF("Failed to open process %d for module enumeration",
            ctx->crashed_pid);
        return;
    }

    HMODULE hMods[SENTRY_CRASH_MAX_MODULES];
    DWORD cbNeeded;

    if (!EnumProcessModules(hProcess, hMods, sizeof(hMods), &cbNeeded)) {
        SENTRY_WARN("EnumProcessModules failed");
        CloseHandle(hProcess);
        return;
    }

    DWORD module_count = cbNeeded / sizeof(HMODULE);
    if (module_count > SENTRY_CRASH_MAX_MODULES) {
        module_count = SENTRY_CRASH_MAX_MODULES;
    }

    ctx->module_count = 0;
    for (DWORD i = 0; i < module_count; i++) {
        sentry_module_info_t *mod = &ctx->modules[ctx->module_count];

        // Get module file name
        char modName[MAX_PATH];
        if (!GetModuleFileNameExA(
                hProcess, hMods[i], modName, sizeof(modName))) {
            continue;
        }

        // Get module info for base address and size
        MODULEINFO modInfo;
        if (!GetModuleInformation(
                hProcess, hMods[i], &modInfo, sizeof(modInfo))) {
            continue;
        }

        mod->base_address = (uint64_t)(uintptr_t)modInfo.lpBaseOfDll;
        mod->size = (uint64_t)modInfo.SizeOfImage;
        strncpy(mod->name, modName, sizeof(mod->name) - 1);
        mod->name[sizeof(mod->name) - 1] = '\0';

        // Extract PDB GUID, age, and filename from PE debug directory
        extract_pdb_info_from_process(hProcess, mod->base_address, mod->uuid,
            &mod->pdb_age, mod->pdb_name, sizeof(mod->pdb_name));

        SENTRY_TRACEF("Captured module: %s base=0x%llx size=0x%llx pdb_age=%u",
            mod->name, (unsigned long long)mod->base_address,
            (unsigned long long)mod->size, mod->pdb_age);

        ctx->module_count++;
    }

    CloseHandle(hProcess);
    SENTRY_DEBUGF("Captured %u modules from process %d", ctx->module_count,
        ctx->crashed_pid);
}
#    if defined(_MSC_VER)
#        pragma warning(pop)
#    endif

/**
 * Check if thread ID already exists in the threads array
 */
static bool
thread_id_exists(
    const sentry_crash_context_t *ctx, DWORD thread_id, DWORD count)
{
    for (DWORD i = 0; i < count; i++) {
        if (ctx->platform.threads[i].thread_id == thread_id) {
            return true;
        }
    }
    return false;
}

/**
 * Retrieve the thread name via GetThreadDescription (Windows 10 1607+).
 */
static void
get_thread_name(HANDLE hThread, sentry_thread_context_windows_t *tctx)
{
    typedef HRESULT(WINAPI * GetThreadDescription_t)(HANDLE, PWSTR *);
    static GetThreadDescription_t get_thread_description
        = (GetThreadDescription_t)-1;
    if (get_thread_description == (GetThreadDescription_t)-1) {
        HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
        get_thread_description = kernel32
            ? (GetThreadDescription_t)GetProcAddress(
                  kernel32, "GetThreadDescription")
            : NULL;
    }

    tctx->name[0] = '\0';
    if (!get_thread_description || !hThread) {
        return;
    }

    PWSTR description = NULL;
    HRESULT hr = get_thread_description(hThread, &description);
    if (SUCCEEDED(hr) && description && description[0] != L'\0') {
        WideCharToMultiByte(CP_UTF8, 0, description, -1, tctx->name,
            sizeof(tctx->name), NULL, NULL);
        tctx->name[sizeof(tctx->name) - 1] = '\0';
    }
    LocalFree(description);
}

/**
 * Enumerate threads from the crashed process for the native event on Windows
 * Captures thread contexts for stack walking.
 *
 * Not available on Xbox (the ToolHelp32 API is not part of the gaming
 * partition). MiniDumpWriteDump still captures all thread contexts from the
 * target process independently, so skipping this only loses supplementary
 * per-thread metadata from the Sentry event payload.
 */
static void
enumerate_threads_from_process(sentry_crash_context_t *ctx)
{
#    if defined(SENTRY_PLATFORM_XBOX)
    (void)ctx;
    return;
#    else
    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (hSnapshot == INVALID_HANDLE_VALUE) {
        SENTRY_WARN("CreateToolhelp32Snapshot failed");
        return;
    }

    // Keep the crashed thread at index 0 (already captured)
    DWORD crashed_tid = (DWORD)ctx->crashed_tid;
    DWORD thread_count = 1;

    // Retrieve the name for the crashed thread (index 0)
    HANDLE hCrashedThread
        = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, crashed_tid);
    get_thread_name(hCrashedThread, &ctx->platform.threads[0]);
    if (hCrashedThread) {
        CloseHandle(hCrashedThread);
    }

    SENTRY_DEBUGF(
        "enumerate_threads: start, crashed_tid=%lu, threads[0].id=%lu",
        (unsigned long)crashed_tid,
        (unsigned long)ctx->platform.threads[0].thread_id);

    THREADENTRY32 te32;
    te32.dwSize = sizeof(THREADENTRY32);

    if (Thread32First(hSnapshot, &te32)) {
        do {
            // Skip if not our process, is the crashed thread, or already seen
            if (te32.th32OwnerProcessID != (DWORD)ctx->crashed_pid
                || te32.th32ThreadID == crashed_tid
                || thread_count >= SENTRY_CRASH_MAX_THREADS) {
                continue;
            }

            // Check for duplicates (defensive - shouldn't happen normally)
            if (thread_id_exists(ctx, te32.th32ThreadID, thread_count)) {
                SENTRY_WARNF("Duplicate thread ID %lu in snapshot, skipping",
                    (unsigned long)te32.th32ThreadID);
                continue;
            }

            // Open thread to capture its context
            HANDLE hThread = OpenThread(THREAD_GET_CONTEXT
                    | THREAD_SUSPEND_RESUME | THREAD_QUERY_INFORMATION,
                FALSE, te32.th32ThreadID);

            if (hThread == NULL) {
                SENTRY_WARNF("Failed to open thread %lu: %lu",
                    (unsigned long)te32.th32ThreadID, GetLastError());
                continue;
            }

            // Retrieve thread name before suspending
            get_thread_name(hThread, &ctx->platform.threads[thread_count]);

            // Suspend thread to safely capture context
            // (likely already suspended due to crash, but be safe)
            DWORD suspend_count = SuspendThread(hThread);
            bool was_running = (suspend_count == 0);

            // Capture thread context
            CONTEXT thread_ctx;
            memset(&thread_ctx, 0, sizeof(thread_ctx));
            thread_ctx.ContextFlags = CONTEXT_FULL;

            BOOL got_context = GetThreadContext(hThread, &thread_ctx);

            // Resume thread if we suspended it
            if (was_running || suspend_count != (DWORD)-1) {
                ResumeThread(hThread);
            }

            CloseHandle(hThread);

            if (!got_context) {
                SENTRY_WARNF("Failed to get context for thread %lu: %lu",
                    (unsigned long)te32.th32ThreadID, GetLastError());
                continue;
            }

            // Store thread info with captured context
            ctx->platform.threads[thread_count].thread_id = te32.th32ThreadID;
            ctx->platform.threads[thread_count].context = thread_ctx;
            thread_count++;

            SENTRY_TRACEF("Captured context for thread %lu",
                (unsigned long)te32.th32ThreadID);
        } while (Thread32Next(hSnapshot, &te32));
    }

    CloseHandle(hSnapshot);

    ctx->platform.num_threads = thread_count;
    SENTRY_DEBUGF("Enumerated %u threads from process %d", thread_count,
        ctx->crashed_pid);
#    endif // SENTRY_PLATFORM_XBOX
}
#endif // SENTRY_PLATFORM_WINDOWS

/**
 * Build stacktrace for the crashed thread.
 * Convenience wrapper around build_stacktrace_for_thread().
 */
static sentry_value_t
build_stacktrace_from_ctx(const sentry_crash_context_t *ctx)
{
    return build_stacktrace_for_thread(ctx, SIZE_MAX);
}

/**
 * Unwind the crashed thread, unless the event's stacktrace is a complete
 * capture or `on_crash` or `before_send` changed its frames.
 */
static sentry_value_t
unwind_stack(const sentry_crash_context_t *ctx, sentry_value_t stacktrace)
{
    if (has_captured_stack(ctx)) {
        return sentry_value_new_null();
    }
    sentry_value_t frames = sentry_value_get_by_key(stacktrace, "frames");
    size_t count = sentry_value_get_length(frames);
    if (count != ctx->capture.count
        || count > SENTRY_CRASH_MAX_BACKTRACE_FRAMES) {
        return sentry_value_new_null();
    }
    // frames list the outermost caller first
    for (size_t i = 0; i < count; i++) {
        const char *addr = sentry_value_as_string(sentry_value_get_by_key(
            sentry_value_get_by_index(frames, i), "instruction_addr"));
        char *end = NULL;
        if (strtoull(addr, &end, 0) != ctx->capture.ips[count - 1 - i]
            || end == addr || *end != '\0') {
            return sentry_value_new_null();
        }
    }
    return build_stacktrace_from_ctx(ctx);
}

#if defined(SENTRY_PLATFORM_WINDOWS)
static bool
is_wer_done(const sentry_crash_context_t *ctx)
{
    return sentry__atomic_fetch((volatile long *)&ctx->platform.wer_done) != 0;
}

static void
apply_wer_context(sentry_value_t event, const sentry_crash_context_t *ctx)
{
    if (!is_wer_done(ctx)
        || sentry__string_empty(ctx->platform.wer_report_id)) {
        return;
    }

    sentry_value_t contexts = sentry_value_get_by_key(event, "contexts");
    if (sentry_value_get_type(contexts) != SENTRY_VALUE_TYPE_OBJECT) {
        contexts = sentry_value_new_object();
        sentry_value_set_by_key(event, "contexts", contexts);
    }

    sentry_value_t wer = sentry_value_get_by_key(contexts, "wer");
    if (sentry_value_get_type(wer) != SENTRY_VALUE_TYPE_OBJECT) {
        wer = sentry_value_new_object();
        sentry_value_set_by_key(contexts, "wer", wer);
    }

    sentry_value_set_by_key(
        wer, "report_id", sentry_value_new_string(ctx->platform.wer_report_id));
}

static void
add_stowed_exception(sentry_value_t event, const sentry_crash_context_t *ctx)
{
    const sentry_crash_capture_t *stowed = &ctx->platform.stowed;
    size_t count = MIN(stowed->count, SENTRY_CRASH_MAX_BACKTRACE_FRAMES);
    if (count == 0) {
        return;
    }

    sentry_value_t frames = sentry_value_new_list();
    for (size_t i = count; i > 0; i--) {
        sentry_value_t frame = sentry_value_new_object();
        sentry_value_set_by_key(frame, "instruction_addr",
            sentry__value_new_addr(stowed->ips[i - 1]));
        sentry_value_append(frames, frame);
    }
    sentry_value_t stacktrace = sentry_value_new_object();
    sentry_value_set_by_key(stacktrace, "frames", frames);
    // the stack trace holds only return addresses
    sentry_value_set_by_key(stacktrace, "instruction_addr_adjustment",
        sentry_value_new_string("all"));
    enrich_stacktrace(ctx, stacktrace);

    char type[16];
    snprintf(type, sizeof(type), "0x%08lx",
        (unsigned long)ctx->platform.stowed_result);
    sentry_value_t exc = sentry_value_new_exception(type, "Stowed exception");
    sentry_value_set_by_key(exc, "stacktrace", stacktrace);
    sentry_event_add_exception(event, exc);
}
#endif

static void
enrich_stacktrace(const sentry_crash_context_t *ctx, sentry_value_t stacktrace)
{
    sentry_value_t frames = sentry_value_get_by_key(stacktrace, "frames");
    if (sentry_value_get_type(frames) != SENTRY_VALUE_TYPE_LIST) {
        return;
    }
    // Frames run outermost first, so only the last is the crashing frame;
    // the others hold return addresses unless the unwinder already adjusted
    // them.
    const char *adjustment = sentry_value_as_string(
        sentry_value_get_by_key(stacktrace, "instruction_addr_adjustment"));
    const bool adjust_none = strcmp(adjustment, "none") == 0;
    const bool adjust_all = strcmp(adjustment, "all") == 0;
    const size_t frame_count = sentry_value_get_length(frames);
    for (size_t i = 0; i < frame_count; i++) {
        sentry_value_t frame = sentry_value_get_by_index(frames, i);
        sentry_value_t value
            = sentry_value_get_by_key(frame, "instruction_addr");
        uint64_t addr = sentry_value_as_uint64(value);
        if (sentry_value_get_type(value) == SENTRY_VALUE_TYPE_STRING) {
            const char *text = sentry_value_as_string(value);
            char *end = NULL;
            addr = strtoull(text, &end, 0);
            if (end == text || *end != '\0') {
                continue;
            }
        }
        if (!addr) {
            continue;
        }
        if (sentry_value_is_null(sentry_value_get_by_key(frame, "package"))) {
            enrich_frame_with_module_info(ctx, frame, addr);
        }
        if (sentry_value_is_null(sentry_value_get_by_key(frame, "function"))
            && sentry_value_is_null(
                sentry_value_get_by_key(frame, "symbol_addr"))) {
            const bool is_return_addr
                = !adjust_none && (adjust_all || i + 1 < frame_count);
            enrich_frame_with_symbol(
                ctx, frame, is_return_addr ? caller_lookup_addr(addr) : addr);
        }
    }
}

/**
 * Build a native event and set the level, mechanism, and handled state
 *
 * @param ctx Crash context
 * @param base Staged event received from the parent process, completed in place
 * @param level Event level (e.g. "fatal")
 * @param mechanism_type Exception mechanism type (e.g. "signalhandler")
 * @param handled Whether the mechanism was handled
 */
static sentry_value_t
build_native_event(const sentry_crash_context_t *ctx, sentry_value_t base,
    const char *level, const char *mechanism_type, bool handled)
{
    sentry_value_t event = sentry_value_incref(base);
    sentry__ensure_event_id(event, NULL);

#if defined(SENTRY_PLATFORM_WINDOWS)
    apply_wer_context(event, ctx);
#endif

    // Set platform to native
    sentry_value_set_by_key(
        event, "platform", sentry_value_new_string("native"));

    sentry_value_set_by_key(event, "level", sentry_value_new_string(level));

    // other threads and missing local captures may still need DbgHelp
#if defined(SENTRY_PLATFORM_WINDOWS)
    g_stack_walk_process
        = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE,
            (DWORD)ctx->crashed_pid);
    if (g_stack_walk_process) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS
            | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
        if (!SymInitializeW(g_stack_walk_process, NULL, TRUE)) {
            SENTRY_WARNF("SymInitialize failed: %lu", GetLastError());
            CloseHandle(g_stack_walk_process);
            g_stack_walk_process = NULL;
        }
    } else {
        SENTRY_WARNF("Failed to open process %d for stack walk (error %lu)",
            ctx->crashed_pid, GetLastError());
    }
#endif

    sentry_value_t exception = sentry_value_get_by_key(event, "exception");
    sentry_value_t values = sentry_value_get_by_key(exception, "values");
    sentry_value_t exc = sentry_value_get_by_index(values, 0);
    if (sentry_value_is_null(exc)) {
        sentry_value_t stacktrace = build_stacktrace_from_ctx(ctx);
        if (sentry_value_is_null(stacktrace)) {
            stacktrace = sentry__crash_context_build_stacktrace(
                ctx, build_registers_from_ctx(ctx, SIZE_MAX));
        }
        exc = sentry__crash_context_build_exception(
            ctx, mechanism_type, handled, stacktrace);
#if defined(SENTRY_PLATFORM_WINDOWS)
        add_stowed_exception(event, ctx);
#endif
        // Wrap exception in values array
        sentry_event_add_exception(event, exc);
    } else {
        sentry_value_t stacktrace = sentry_value_get_by_key(exc, "stacktrace");
        sentry_value_t unwound = unwind_stack(ctx, stacktrace);
        if (!sentry_value_is_null(unwound)) {
            sentry_value_set_by_key(exc, "stacktrace", unwound);
            stacktrace = unwound;
        }
        enrich_stacktrace(ctx, stacktrace);
    }

    // Always add threads with names to the event JSON
    {
        sentry_value_t threads = sentry_value_new_object();
        sentry_value_t thread_values = sentry_value_new_list();

        // Threads are always listed with their id and name. Whether the
        // non-crashed ones also get a stacktrace depends on the configured
        // stackwalk mode - walking every thread of a process with a high
        // thread count can add a noticeable delay to crash collection.
        const bool walk_all_threads
            = ctx->thread_stackwalk_mode != SENTRY_THREAD_STACKWALK_MODE_SINGLE;
        if (!walk_all_threads) {
            SENTRY_DEBUG("Stackwalk limited to the crashed thread");
        }

#if defined(SENTRY_PLATFORM_MACOS)
        // Add all captured threads
        for (size_t i = 0; i < ctx->platform.num_threads; i++) {
            const sentry_thread_context_darwin_t *tctx
                = &ctx->platform.threads[i];
            sentry_value_t thread = sentry_value_new_object();

            sentry_value_set_by_key(
                thread, "id", sentry_value_new_int32((int32_t)tctx->tid));

            // Set thread name if available
            if (tctx->name[0] != '\0') {
                sentry_value_set_by_key(
                    thread, "name", sentry_value_new_string(tctx->name));
            }

            bool is_crashed = (tctx->tid == (uint64_t)ctx->crashed_tid);
            sentry_value_set_by_key(
                thread, "crashed", sentry_value_new_bool(is_crashed));
            sentry_value_set_by_key(
                thread, "current", sentry_value_new_bool(is_crashed));

            // Build stacktrace for non-crashed threads only
            // (crashed thread's stacktrace is already in exception.values)
            if (!is_crashed && walk_all_threads) {
                sentry_value_t stacktrace = build_stacktrace_for_thread(ctx, i);
                if (!sentry_value_is_null(stacktrace)) {
                    sentry_value_set_by_key(thread, "stacktrace", stacktrace);
                }
            }

            sentry_value_append(thread_values, thread);
        }
        SENTRY_DEBUGF("Added %zu threads to event", ctx->platform.num_threads);
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
        // Add all captured threads
        for (size_t i = 0; i < ctx->platform.num_threads; i++) {
            const sentry_thread_context_linux_t *tctx
                = &ctx->platform.threads[i];
            sentry_value_t thread = sentry_value_new_object();

            sentry_value_set_by_key(
                thread, "id", sentry_value_new_int32((int32_t)tctx->tid));

            // Set thread name if available
            if (tctx->name[0] != '\0') {
                sentry_value_set_by_key(
                    thread, "name", sentry_value_new_string(tctx->name));
            }

            bool is_crashed = (tctx->tid == ctx->crashed_tid);
            sentry_value_set_by_key(
                thread, "crashed", sentry_value_new_bool(is_crashed));
            sentry_value_set_by_key(
                thread, "current", sentry_value_new_bool(is_crashed));

            // Build stacktrace for non-crashed threads only
            // (crashed thread's stacktrace is already in exception.values)
            if (!is_crashed && walk_all_threads) {
                sentry_value_t stacktrace = build_stacktrace_for_thread(ctx, i);
                if (!sentry_value_is_null(stacktrace)) {
                    sentry_value_set_by_key(thread, "stacktrace", stacktrace);
                }
            }

            sentry_value_append(thread_values, thread);
        }
        SENTRY_DEBUGF("Added %zu threads to event", ctx->platform.num_threads);
#elif defined(SENTRY_PLATFORM_WINDOWS)
        // Add all captured threads
        SENTRY_DEBUGF("Windows: adding %lu threads to event JSON",
            (unsigned long)ctx->platform.num_threads);
        for (DWORD i = 0; i < ctx->platform.num_threads; i++) {
            const sentry_thread_context_windows_t *tctx
                = &ctx->platform.threads[i];
            sentry_value_t thread = sentry_value_new_object();

            sentry_value_set_by_key(
                thread, "id", sentry_value_new_int32((int32_t)tctx->thread_id));

            // Set thread name if available
            if (tctx->name[0] != '\0') {
                sentry_value_set_by_key(
                    thread, "name", sentry_value_new_string(tctx->name));
            }

            bool is_crashed = (tctx->thread_id == (DWORD)ctx->crashed_tid);
            sentry_value_set_by_key(
                thread, "crashed", sentry_value_new_bool(is_crashed));
            sentry_value_set_by_key(
                thread, "current", sentry_value_new_bool(is_crashed));

            // Build stacktrace for non-crashed threads only
            // (crashed thread's stacktrace is already in exception.values)
            if (!is_crashed && walk_all_threads) {
                sentry_value_t stacktrace = build_stacktrace_for_thread(ctx, i);
                if (!sentry_value_is_null(stacktrace)) {
                    sentry_value_set_by_key(thread, "stacktrace", stacktrace);
                }
            }

            sentry_value_append(thread_values, thread);
        }
        SENTRY_DEBUGF("Added %lu threads to event",
            (unsigned long)ctx->platform.num_threads);
#else
        // Fallback: just add the crashed thread (without stacktrace since
        // it's already in exception.values)
        sentry_value_t crashed_thread = sentry_value_new_object();
        sentry_value_set_by_key(crashed_thread, "id",
            sentry_value_new_int32((int32_t)ctx->crashed_tid));
        sentry_value_set_by_key(
            crashed_thread, "crashed", sentry_value_new_bool(true));
        sentry_value_set_by_key(
            crashed_thread, "current", sentry_value_new_bool(true));
        // Note: stacktrace is NOT added here - it's in exception.values[0]
        sentry_value_append(thread_values, crashed_thread);
#endif

        sentry_value_set_by_key(threads, "values", thread_values);
        sentry_value_set_by_key(event, "threads", threads);
    }

#if defined(SENTRY_PLATFORM_WINDOWS)
    if (g_stack_walk_process) {
        SymCleanup(g_stack_walk_process);
        CloseHandle(g_stack_walk_process);
        g_stack_walk_process = NULL;
    }
#endif

    // Add debug_meta with module images from crashed process
    // (ctx->modules[] was captured in the signal handler of the crashed
    // process)
    uint32_t module_count = MIN(ctx->module_count, SENTRY_CRASH_MAX_MODULES);
    SENTRY_DEBUGF("Module count for debug_meta: %u", module_count);
    if (module_count > 0) {
        sentry_value_t images = sentry_value_new_list();

        for (uint32_t i = 0; i < module_count; i++) {
            const sentry_module_info_t *mod = &ctx->modules[i];
            sentry_value_t image = sentry_value_new_object();

            // Set image type based on platform
#if defined(SENTRY_PLATFORM_MACOS)
            sentry_value_set_by_key(
                image, "type", sentry_value_new_string("macho"));
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
            sentry_value_set_by_key(
                image, "type", sentry_value_new_string("elf"));
#elif defined(SENTRY_PLATFORM_WINDOWS)
            sentry_value_set_by_key(
                image, "type", sentry_value_new_string("pe"));

            // Set arch for Windows PE modules (required for Sentry
            // symbolication)
#    if defined(_M_AMD64)
            sentry_value_set_by_key(
                image, "arch", sentry_value_new_string("x86_64"));
#    elif defined(_M_IX86)
            sentry_value_set_by_key(
                image, "arch", sentry_value_new_string("x86"));
#    elif defined(_M_ARM64)
            sentry_value_set_by_key(
                image, "arch", sentry_value_new_string("arm64"));
#    endif
#endif

            // Set code_file (path to the module)
            if (mod->name[0]) {
                sentry_value_set_by_key(
                    image, "code_file", sentry_value_new_string(mod->name));
            }

            // Set image_addr as hex string
            char addr_buf[32];
            snprintf(
                addr_buf, sizeof(addr_buf), "0x%" PRIx64, mod->base_address);
            sentry_value_set_by_key(
                image, "image_addr", sentry_value_new_string(addr_buf));

            sentry_value_set_by_key(image, "image_size",
                sentry_value_new_int64((int64_t)mod->size));

#if defined(SENTRY_PLATFORM_WINDOWS)
            // Set code_id for PE modules (TimeDateStamp + SizeOfImage)
            // Format: 8-digit zero-padded timestamp (uppercase) + size
            // (uppercase) Must match sentry_modulefinder_windows.c format
            if (mod->name[0]) {
                DWORD timestamp = get_pe_timestamp(mod->name);
                if (timestamp != 0) {
                    char code_id_buf[32];
                    snprintf(code_id_buf, sizeof(code_id_buf), "%08lX%lX",
                        (unsigned long)timestamp, (unsigned long)mod->size);
                    // Ensure uppercase (defensive - some runtimes may differ)
                    for (char *p = code_id_buf; *p; p++) {
                        if (*p >= 'a' && *p <= 'f') {
                            *p = *p - 'a' + 'A';
                        }
                    }
                    sentry_value_set_by_key(
                        image, "code_id", sentry_value_new_string(code_id_buf));
                }
            }

            // Set debug_id from PDB GUID + age (format: GUID-age)
            // Only set if we have valid PDB info (non-zero GUID)
            // The GUID bytes from PE are in Windows mixed-endian format
            // (Data1/2/3 are little-endian, Data4 is big-endian)
            {
                // Check if UUID is non-zero (valid PDB info was extracted)
                bool has_valid_uuid = false;
                for (int j = 0; j < 16; j++) {
                    if (mod->uuid[j] != 0) {
                        has_valid_uuid = true;
                        break;
                    }
                }

                if (has_valid_uuid) {
                    // Copy to aligned GUID structure to avoid alignment issues
                    // (mod->uuid is uint8_t[] with 1-byte alignment, GUID
                    // needs 4)
                    GUID guid;
                    memcpy(&guid, mod->uuid, sizeof(GUID));
                    sentry_uuid_t uuid = sentry__uuid_from_native(&guid);
                    char debug_id_buf[50]; // GUID (36) + '-' (1) + age (up to
                                           // 10) + null
                    sentry_uuid_as_string(&uuid, debug_id_buf);
                    debug_id_buf[36] = '-';
                    snprintf(debug_id_buf + 37, 12, "%x",
                        (unsigned int)mod->pdb_age);
                    sentry_value_set_by_key(image, "debug_id",
                        sentry_value_new_string(debug_id_buf));
                }
            }

            // Set debug_file (path to PDB file for symbolication)
            if (mod->pdb_name[0]) {
                sentry_value_set_by_key(image, "debug_file",
                    sentry_value_new_string(mod->pdb_name));
            }
#else
            // Set debug_id from UUID (macOS/Linux)
            sentry_uuid_t uuid
                = sentry_uuid_from_bytes((const char *)mod->uuid);
            sentry_value_set_by_key(
                image, "debug_id", sentry__value_new_uuid(&uuid));
#endif

            sentry_value_append(images, image);
        }

        sentry_value_t debug_meta = sentry_value_new_object();
        sentry_value_set_by_key(debug_meta, "images", images);
        sentry_value_set_by_key(event, "debug_meta", debug_meta);
        SENTRY_DEBUGF("Added %u modules from crashed process to debug_meta",
            module_count);
    } else {
        SENTRY_WARN("No modules captured - debug_meta.images will be empty!");
    }

    return event;
}

/**
 * Write envelope with native stacktrace event
 * If minidump_path is provided, also attach it as an attachment
 */
static bool
write_envelope_with_native_stacktrace(const sentry_options_t *options,
    const char *envelope_path, const sentry_crash_context_t *ctx,
    sentry_value_t base, const char *minidump_path, sentry_path_t *run_folder,
    sentry_value_t attachments)
{
    // Build native crash event (always include threads with names)
    SENTRY_DEBUGF("write_envelope_with_native_stacktrace: minidump_path=%s",
        minidump_path ? minidump_path : "(null)");
    sentry_value_t event
        = build_native_event(ctx, base, "fatal", "signalhandler", false);

    // Serialize event to JSON
    size_t event_size = 0;
    char *event_json = sentry__value_to_json(event, &event_size);
    char *event_id = sentry__string_clone(
        sentry_value_as_string(sentry_value_get_by_key(event, "event_id")));
    sentry_value_decref(event);

    if (!event_json) {
        SENTRY_WARN("Failed to serialize native crash event to JSON");
        sentry_free(event_id);
        return false;
    }

    // Open envelope file for writing
#if defined(SENTRY_PLATFORM_UNIX)
    int fd = open(envelope_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    wchar_t *wpath = sentry__string_to_wstr(envelope_path);
    int fd = wpath ? _wopen(wpath, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY,
                         _S_IREAD | _S_IWRITE)
                   : -1;
    sentry_free(wpath);
#endif
    if (fd < 0) {
        SENTRY_WARN("Failed to open envelope file for writing");
        sentry_free(event_json);
        sentry_free(event_id);
        return false;
    }

    // Write envelope header
    const char *dsn
        = options && options->dsn ? sentry_options_get_dsn(options) : NULL;
    char header_buf[SENTRY_CRASH_ENVELOPE_HEADER_SIZE];
    int header_len;
    if (dsn && !sentry__string_empty(event_id)) {
        header_len = snprintf(header_buf, sizeof(header_buf),
            "{\"dsn\":\"%s\",\"event_id\":\"%s\"}\n", dsn, event_id);
    } else if (dsn) {
        header_len = snprintf(
            header_buf, sizeof(header_buf), "{\"dsn\":\"%s\"}\n", dsn);
    } else if (!sentry__string_empty(event_id)) {
        header_len = snprintf(header_buf, sizeof(header_buf),
            "{\"event_id\":\"%s\"}\n", event_id);
    } else {
        header_len = snprintf(header_buf, sizeof(header_buf), "{}\n");
    }
    sentry_free(event_id);
    if (header_len > 0 && header_len < (int)sizeof(header_buf)) {
#if defined(SENTRY_PLATFORM_UNIX)
        if (write(fd, header_buf, header_len) != header_len) {
            SENTRY_WARN("Failed to write envelope header");
        }
#elif defined(SENTRY_PLATFORM_WINDOWS)
        _write(fd, header_buf, (unsigned int)header_len);
#endif
    }

    // Write event item
    char event_header[SENTRY_CRASH_ITEM_HEADER_SIZE];
    int ev_header_len = snprintf(event_header, sizeof(event_header),
        "{\"type\":\"event\",\"length\":%zu}\n", event_size);
    if (ev_header_len > 0 && ev_header_len < (int)sizeof(event_header)) {
#if defined(SENTRY_PLATFORM_UNIX)
        if (write(fd, event_header, ev_header_len) != ev_header_len) {
            SENTRY_WARN("Failed to write event header to envelope");
        }
        if (write(fd, event_json, event_size) != (ssize_t)event_size) {
            SENTRY_WARN("Failed to write event data to envelope");
        }
        if (write(fd, "\n", 1) != 1) {
            SENTRY_WARN("Failed to write event newline to envelope");
        }
#elif defined(SENTRY_PLATFORM_WINDOWS)
        _write(fd, event_header, (unsigned int)ev_header_len);
        _write(fd, event_json, (unsigned int)event_size);
        _write(fd, "\n", 1);
#endif
    }

    sentry_free(event_json);

    // Add minidump as attachment if provided
    if (!sentry__string_empty(minidump_path)) {
#if defined(SENTRY_PLATFORM_UNIX)
        int minidump_fd = open(minidump_path, O_RDONLY);
#elif defined(SENTRY_PLATFORM_WINDOWS)
        wchar_t *wpath_md = sentry__string_to_wstr(minidump_path);
        int minidump_fd
            = wpath_md ? _wopen(wpath_md, _O_RDONLY | _O_BINARY) : -1;
        sentry_free(wpath_md);
#endif
        if (minidump_fd >= 0) {
#if defined(SENTRY_PLATFORM_UNIX)
            struct stat st;
            if (fstat(minidump_fd, &st) == 0) {
                long long minidump_size = (long long)st.st_size;
#elif defined(SENTRY_PLATFORM_WINDOWS)
            struct __stat64 st;
            if (_fstat64(minidump_fd, &st) == 0) {
                long long minidump_size = (long long)st.st_size;
#endif
                // Write minidump attachment header
                char md_header[SENTRY_CRASH_ITEM_HEADER_SIZE];
                int md_header_len = snprintf(md_header, sizeof(md_header),
                    "{\"type\":\"attachment\",\"length\":%lld,"
                    "\"attachment_type\":\"event.minidump\","
                    "\"filename\":\"minidump.dmp\"}\n",
                    minidump_size);

                if (md_header_len > 0
                    && md_header_len < (int)sizeof(md_header)) {
#if defined(SENTRY_PLATFORM_UNIX)
                    if (write(fd, md_header, md_header_len) != md_header_len) {
                        SENTRY_WARN(
                            "Failed to write minidump header to envelope");
                    }
#elif defined(SENTRY_PLATFORM_WINDOWS)
                    _write(fd, md_header, (unsigned int)md_header_len);
#endif
                }

                // Copy minidump content
                char buf[SENTRY_CRASH_FILE_BUFFER_SIZE];
#if defined(SENTRY_PLATFORM_UNIX)
                ssize_t n;
                while ((n = read(minidump_fd, buf, sizeof(buf))) > 0) {
                    if (write(fd, buf, n) != n) {
                        SENTRY_WARN("Failed to write minidump to envelope");
                        break;
                    }
                }
                if (write(fd, "\n", 1) != 1) {
                    SENTRY_WARN("Failed to write newline to envelope");
                }
                close(minidump_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
                int n;
                while ((n = _read(minidump_fd, buf, sizeof(buf))) > 0) {
                    _write(fd, buf, (unsigned int)n);
                }
                _write(fd, "\n", 1);
                _close(minidump_fd);
#endif
            } else {
#if defined(SENTRY_PLATFORM_UNIX)
                close(minidump_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
                _close(minidump_fd);
#endif
            }
        }
    }

    size_t len = sentry_value_get_length(attachments);
    for (size_t i = 0; i < len; i++) {
        sentry_value_t attach_info = sentry_value_get_by_index(attachments, i);
        sentry_value_t path_val = sentry_value_get_by_key(attach_info, "path");
        sentry_value_t filename_val
            = sentry_value_get_by_key(attach_info, "filename");
        sentry_value_t attachment_type_val
            = sentry_value_get_by_key(attach_info, "type");

        const char *path = sentry_value_as_string(path_val);
        const char *filename = sentry_value_as_string(filename_val);
        const char *attachment_type
            = sentry_value_as_string(attachment_type_val);
        const char *content_type
            = sentry__attachment_get_content_type(attach_info);

        if (path && filename && !attachment_is_placeholder(options, path)) {
            write_attachment_to_envelope(
                fd, path, filename, attachment_type, content_type);
        }
    }

    // Add screenshot attachment if captured by the daemon
    if (ctx->attach_screenshot && run_folder) {
        sentry_path_t *screenshot_path
            = sentry__path_join_str(run_folder, "screenshot.png");
        if (screenshot_path) {
            write_attachment_to_envelope(
                fd, screenshot_path->path, "screenshot.png", NULL, "image/png");
            sentry__path_free(screenshot_path);
        }
    }

    // Add session replay attachment if captured by the daemon
    if (ctx->attach_session_replay && run_folder) {
        sentry_path_t *replay_path
            = sentry__path_join_str(run_folder, "session-replay.mp4");
        if (replay_path) {
            write_attachment_to_envelope(
                fd, replay_path->path, "session-replay.mp4", NULL, "video/mp4");
            sentry__path_free(replay_path);
        }
    }

#if defined(SENTRY_PLATFORM_UNIX)
    close(fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    _close(fd);
#endif

    return true;
}

/**
 * Manually write a Sentry envelope with event, minidump, and attachments.
 * Format matches what Crashpad's Envelope class does.
 */
static bool
write_envelope_with_minidump(const sentry_options_t *options,
    const sentry_crash_context_t *ctx, const char *envelope_path,
    sentry_value_t base, const char *minidump_path, sentry_path_t *run_folder,
    sentry_value_t attachments)
{
    sentry_value_t event = sentry_value_incref(base);
    // The minidump holds the exception. Drop the one built for `on_crash`.
    sentry_value_remove_by_key(event, "exception");
#if defined(SENTRY_PLATFORM_WINDOWS)
    apply_wer_context(event, ctx);
#endif
    size_t event_size = 0;
    char *event_json = sentry__value_to_json(event, &event_size);
    char *event_id = sentry__string_clone(
        sentry_value_as_string(sentry_value_get_by_key(event, "event_id")));
    sentry_value_decref(event);
    if (!event_json) {
        sentry_free(event_id);
        return false;
    }

    // Open envelope file for writing
#if defined(SENTRY_PLATFORM_UNIX)
    int fd = open(envelope_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // Use wide-char API for proper UTF-8 path support
    wchar_t *wpath = sentry__string_to_wstr(envelope_path);
    int fd = wpath ? _wopen(wpath, _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY,
                         _S_IREAD | _S_IWRITE)
                   : -1;
    sentry_free(wpath);
#endif
    if (fd < 0) {
        SENTRY_WARN("Failed to open envelope file for writing");
        sentry_free(event_json);
        sentry_free(event_id);
        return false;
    }

    // Write envelope headers (just DSN and event ID if available)
    const char *dsn
        = options && options->dsn ? sentry_options_get_dsn(options) : NULL;
    char header_buf[SENTRY_CRASH_ENVELOPE_HEADER_SIZE];
    int header_len;
    if (dsn && !sentry__string_empty(event_id)) {
        header_len = snprintf(header_buf, sizeof(header_buf),
            "{\"dsn\":\"%s\",\"event_id\":\"%s\"}\n", dsn, event_id);
    } else if (dsn) {
        header_len = snprintf(
            header_buf, sizeof(header_buf), "{\"dsn\":\"%s\"}\n", dsn);
    } else if (!sentry__string_empty(event_id)) {
        header_len = snprintf(header_buf, sizeof(header_buf),
            "{\"event_id\":\"%s\"}\n", event_id);
    } else {
        header_len = snprintf(header_buf, sizeof(header_buf), "{}\n");
    }
    sentry_free(event_id);
    if (header_len > 0 && header_len < (int)sizeof(header_buf)) {
#if defined(SENTRY_PLATFORM_UNIX)
        if (write(fd, header_buf, header_len) != header_len) {
            SENTRY_WARN("Failed to write envelope header");
        }
#elif defined(SENTRY_PLATFORM_WINDOWS)
        _write(fd, header_buf, (unsigned int)header_len);
#endif
    }

    // Write event item
    if (event_json && event_size > 0) {
        char event_header[SENTRY_CRASH_ITEM_HEADER_SIZE];
        int ev_header_len = snprintf(event_header, sizeof(event_header),
            "{\"type\":\"event\",\"length\":%zu}\n", event_size);
        if (ev_header_len > 0 && ev_header_len < (int)sizeof(event_header)) {
#if defined(SENTRY_PLATFORM_UNIX)
            if (write(fd, event_header, ev_header_len) != ev_header_len) {
                SENTRY_WARN("Failed to write event header to envelope");
            }
            if (write(fd, event_json, event_size) != (ssize_t)event_size) {
                SENTRY_WARN("Failed to write event data to envelope");
            }
            if (write(fd, "\n", 1) != 1) {
                SENTRY_WARN("Failed to write event newline to envelope");
            }
#elif defined(SENTRY_PLATFORM_WINDOWS)
            _write(fd, event_header, (unsigned int)ev_header_len);
            _write(fd, event_json, (unsigned int)event_size);
            _write(fd, "\n", 1);
#endif
        }
    }
    sentry_free(event_json);

    // Add minidump as attachment
#if defined(SENTRY_PLATFORM_UNIX)
    int minidump_fd = open(minidump_path, O_RDONLY);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // Use wide-char API for proper UTF-8 path support
    wchar_t *wpath_md = sentry__string_to_wstr(minidump_path);
    int minidump_fd = wpath_md ? _wopen(wpath_md, _O_RDONLY | _O_BINARY) : -1;
    sentry_free(wpath_md);
#endif
    if (minidump_fd >= 0) {
#if defined(SENTRY_PLATFORM_UNIX)
        struct stat st;
        if (fstat(minidump_fd, &st) == 0) {
            long long minidump_size = (long long)st.st_size;
#elif defined(SENTRY_PLATFORM_WINDOWS)
        struct __stat64 st;
        if (_fstat64(minidump_fd, &st) == 0) {
            long long minidump_size = (long long)st.st_size;
#endif
            // Write minidump item header
            char minidump_header[SENTRY_CRASH_ITEM_HEADER_SIZE];
            int md_header_len
                = snprintf(minidump_header, sizeof(minidump_header),
                    "{\"type\":\"attachment\",\"length\":%lld,"
                    "\"attachment_type\":\"event.minidump\","
                    "\"filename\":\"minidump.dmp\"}\n",
                    minidump_size);

            if (md_header_len > 0
                && md_header_len < (int)sizeof(minidump_header)) {
#if defined(SENTRY_PLATFORM_UNIX)
                if (write(fd, minidump_header, md_header_len)
                    != md_header_len) {
                    SENTRY_WARN("Failed to write minidump header to envelope");
                }
#elif defined(SENTRY_PLATFORM_WINDOWS)
                _write(fd, minidump_header, (unsigned int)md_header_len);
#endif
            }

            // Copy minidump content
            char buf[SENTRY_CRASH_READ_BUFFER_SIZE];
#if defined(SENTRY_PLATFORM_UNIX)
            ssize_t n;
            while ((n = read(minidump_fd, buf, sizeof(buf))) > 0) {
                if (write(fd, buf, (size_t)n) != n) {
                    SENTRY_WARN("Failed to write minidump data to envelope");
                    break;
                }
            }
            if (n < 0) {
                SENTRY_WARN("Failed to read minidump data");
            }
            if (write(fd, "\n", 1) != 1) {
                SENTRY_WARN("Failed to write minidump newline to envelope");
            }
#elif defined(SENTRY_PLATFORM_WINDOWS)
            int n;
            while ((n = _read(minidump_fd, buf, sizeof(buf))) > 0) {
                _write(fd, buf, (unsigned int)n);
            }
            _write(fd, "\n", 1);
#endif
        }
#if defined(SENTRY_PLATFORM_UNIX)
        close(minidump_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
        _close(minidump_fd);
#endif
    }

    size_t len = sentry_value_get_length(attachments);
    for (size_t i = 0; i < len; i++) {
        sentry_value_t attach_info = sentry_value_get_by_index(attachments, i);
        sentry_value_t path_val = sentry_value_get_by_key(attach_info, "path");
        sentry_value_t filename_val
            = sentry_value_get_by_key(attach_info, "filename");
        sentry_value_t attachment_type_val
            = sentry_value_get_by_key(attach_info, "type");

        const char *path = sentry_value_as_string(path_val);
        const char *filename = sentry_value_as_string(filename_val);
        const char *attachment_type
            = sentry_value_as_string(attachment_type_val);
        const char *content_type
            = sentry__attachment_get_content_type(attach_info);

        if (path && filename && !attachment_is_placeholder(options, path)) {
            write_attachment_to_envelope(
                fd, path, filename, attachment_type, content_type);
        }
    }

    // Add screenshot attachment if captured by the daemon
    if (ctx->attach_screenshot && run_folder) {
        sentry_path_t *screenshot_path
            = sentry__path_join_str(run_folder, "screenshot.png");
        if (screenshot_path) {
            write_attachment_to_envelope(
                fd, screenshot_path->path, "screenshot.png", NULL, "image/png");
            sentry__path_free(screenshot_path);
        }
    }

    // Add session replay attachment if captured by the daemon
    if (ctx->attach_session_replay && run_folder) {
        sentry_path_t *replay_path
            = sentry__path_join_str(run_folder, "session-replay.mp4");
        if (replay_path) {
            write_attachment_to_envelope(
                fd, replay_path->path, "session-replay.mp4", NULL, "video/mp4");
            sentry__path_free(replay_path);
        }
    }

#if defined(SENTRY_PLATFORM_UNIX)
    close(fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    _close(fd);
#endif
    SENTRY_DEBUG("Envelope written successfully");
    return true;
}

/**
 * Process crash and generate minidump
 * Uses Sentry's API to reuse all existing functionality
 *
 * Called by the crash daemon (out-of-process on Linux/macOS).
 */
#if defined(SENTRY_PLATFORM_ANDROID)
static void
set_device_property(sentry_value_t device, const char *key, const char *name)
{
    char value[PROP_VALUE_MAX];
    if (sentry_value_is_null(sentry_value_get_by_key(device, key))
        && __system_property_get(name, value) > 0) {
        sentry_value_set_by_key(device, key, sentry_value_new_string(value));
    }
}
#endif

// Sentry's symbolicator needs `contexts.device.arch` to process PE modules. If
// the scope already carries a device context with arch (host SDKs like Unity
// provide one), leave it; otherwise synthesize a minimal one so native-only
// consumers still symbolicate.
static void
ensure_device_context(sentry_value_t event)
{
    sentry_value_t contexts = sentry_value_get_by_key(event, "contexts");
    if (sentry_value_is_null(contexts)) {
        contexts = sentry_value_new_object();
        if (sentry_value_set_by_key(event, "contexts", contexts) != 0) {
            return;
        }
    }
    sentry_value_t device = sentry_value_get_by_key(contexts, "device");
    if (sentry_value_is_null(device)) {
        device = sentry_value_new_object();
        sentry_value_set_by_key(
            device, "type", sentry_value_new_string("device"));
        if (sentry_value_set_by_key(contexts, "device", device) != 0) {
            return;
        }
    }
    sentry_value_t base = sentry__get_device_context();
    sentry__value_merge_objects(device, base);
    sentry_value_decref(base);
#if defined(SENTRY_PLATFORM_ANDROID)
    // The Android SDK adds the device context only to the crashes it sends from
    // the outbox, so synthesize the same static fields for the daemon's events.
    set_device_property(device, "manufacturer", "ro.product.manufacturer");
    set_device_property(device, "brand", "ro.product.brand");
    set_device_property(device, "model", "ro.product.model");
    set_device_property(device, "model_id", "ro.build.id");
    const char *model
        = sentry_value_as_string(sentry_value_get_by_key(device, "model"));
    if (model[0] != '\0'
        && sentry_value_is_null(sentry_value_get_by_key(device, "family"))) {
        const char *space = strchr(model, ' ');
        sentry_value_set_by_key(device, "family",
            sentry_value_new_string_n(
                model, space ? (size_t)(space - model) : strlen(model)));
    }
#endif
}

/**
 * Removes the crash envelope once the transport has sent or dumped the crash,
 * or renames it for a later send. Either way, it also removes the crash event,
 * which the next launch would otherwise send.
 */
static void
retain_crash_envelope(const sentry_options_t *options,
    const sentry_crash_context_t *ctx, sentry_uuid_t event_id)
{
    if (sentry_uuid_is_nil(&event_id) || !options->run) {
        return;
    }
    char *filename = sentry__uuid_as_filename(&event_id, ".envelope");
    sentry_path_t *run_path = filename
        ? sentry__path_join_str(options->run->run_path, filename)
        : NULL;
    sentry_free(filename);
    sentry_path_t *path = sentry__path_from_str(ctx->envelope_path);
    sentry_uuid_t last_event_id
        = sentry__http_transport_get_last_event_id(options->transport);
    if (path && run_path) {
        if (sentry__uuid_eq(&last_event_id, &event_id)
            || sentry__path_is_file(run_path)) {
            // Keep it for the callback on the next launch.
            if (!ctx->has_on_crashed_last_run) {
                sentry__path_remove(path);
            }
            sentry__crash_event_remove(options->run->run_path);
        } else if (sentry__path_rename(path, run_path) == 0) {
            if (ctx->has_on_crashed_last_run) {
                sentry__run_write_crash_marker(options->run, &event_id);
            }
            sentry__crash_event_remove(options->run->run_path);
        }
    }
    sentry__path_free(path);
    sentry__path_free(run_path);
}

/**
 * Ends the session that the crashed process left open, as its crash handler
 * would have.
 */
static void
end_crashed_session(const sentry_options_t *options)
{
    if (!options->run) {
        return;
    }
    sentry_session_t *session
        = sentry__session_from_path(options->run->session_path);
    if (!session) {
        return;
    }
    session->errors += 1;
    session->status = SENTRY_SESSION_STATUS_CRASHED;
    session->duration_us = sentry__usec_time() - session->started_us;
    sentry_envelope_t *envelope = sentry__envelope_new(options);
    if (envelope) {
        sentry__envelope_add_session(envelope, session);
        sentry__capture_envelope(options->transport, envelope, options);
    }
    sentry__session_free(session);
    sentry__run_clear_session(options->run);
}

bool
sentry__process_crash(const sentry_options_t *options, sentry_crash_ipc_t *ipc,
    sentry_crash_daemon_t *daemon, sentry_uuid_t *event_id)
{
    (void)daemon;
    SENTRY_DEBUG("Processing crash - START");
    bool crash_captured = false;
    *event_id = sentry_uuid_nil();

    sentry_crash_context_t *ctx = ipc->shmem;

    // Mark as processing
    sentry__atomic_store(&ctx->state, SENTRY_CRASH_STATE_PROCESSING);
    SENTRY_DEBUG("Marked state as PROCESSING");
    if (ctx->event_discarded) {
        SENTRY_DEBUG("Crash event discarded by local callback");
        goto done;
    }

    // Check crash reporting mode
    int mode = ctx->crash_reporting_mode;
    SENTRY_DEBUGF("Crash reporting mode: %d", mode);

    // Determine if we need to write a minidump
    // Mode 0 (MINIDUMP): Always write minidump
    // Mode 1 (NATIVE): No minidump
    // Mode 2 (NATIVE_WITH_MINIDUMP): Write minidump
    bool need_minidump = (mode == SENTRY_CRASH_REPORTING_MODE_MINIDUMP
        || mode == SENTRY_CRASH_REPORTING_MODE_NATIVE_WITH_MINIDUMP);

    // Determine if we use native stacktrace mode
    // Mode 0: Use minidump-only envelope (existing behavior)
    // Mode 1 & 2: Use native stacktrace envelope
    bool use_native_mode = (mode == SENTRY_CRASH_REPORTING_MODE_NATIVE
        || mode == SENTRY_CRASH_REPORTING_MODE_NATIVE_WITH_MINIDUMP);

    // Generate minidump path in run directory
    char minidump_path[SENTRY_CRASH_MAX_PATH] = { 0 };
    const char *run_dir = ctx->run_path;

    if (need_minidump) {
        int path_len = snprintf(minidump_path, sizeof(minidump_path),
            "%s/__sentry-crash.dmp", run_dir);

        if (path_len < 0 || path_len >= (int)sizeof(minidump_path)) {
            SENTRY_WARN("Minidump path truncated or invalid");
            goto done;
        }

        SENTRY_DEBUGF("Writing minidump to: %s", minidump_path);
        SENTRY_DEBUGF(
            "About to call sentry__write_minidump, ctx=%p, crashed_pid=%d",
            (void *)ctx, ctx->crashed_pid);

        // Write minidump
        int minidump_result = sentry__write_minidump(ctx, minidump_path);
        SENTRY_DEBUGF("sentry__write_minidump returned: %d", minidump_result);

        if (minidump_result != 0) {
            SENTRY_WARN("Failed to write minidump");
            minidump_path[0] = '\0'; // Clear path on failure
        } else {
            SENTRY_DEBUG("Minidump written successfully");

            // Copy minidump path back to shared memory
#ifdef _WIN32
            strncpy_s(ctx->minidump_path, sizeof(ctx->minidump_path),
                minidump_path, _TRUNCATE);
#else
            size_t mp_len = strlen(minidump_path);
            size_t copy_len = mp_len < sizeof(ctx->minidump_path) - 1
                ? mp_len
                : sizeof(ctx->minidump_path) - 1;
            memcpy(ctx->minidump_path, minidump_path, copy_len);
            ctx->minidump_path[copy_len] = '\0';
#endif
        }
    }

    // For mode 0 (MINIDUMP only), we need a successful minidump
    if (mode == SENTRY_CRASH_REPORTING_MODE_MINIDUMP
        && minidump_path[0] == '\0') {
        SENTRY_WARN("Minidump mode requires minidump, but minidump failed");
        goto done;
    }

    sentry_value_t base = sentry__crash_scope_event(&ipc->scope);
    sentry_path_t *run_folder = sentry__path_from_str(ctx->run_path);
    sentry_value_t crash_event = run_folder
        ? sentry__crash_event_read(run_folder)
        : sentry_value_new_null();
    bool handled = !sentry_value_is_null(crash_event);
    if (handled) {
        sentry_value_decref(base);
        base = crash_event;
    }
    sentry_value_t attachments = run_folder
        ? read_attachment_manifest(run_folder)
        : sentry_value_new_null();
    if (sentry_value_is_null(attachments)) {
        attachments = sentry_value_incref(ipc->scope.attachments);
    }
    ensure_device_context(base);
    sentry__event_ensure_contexts(base, (uint32_t)ctx->crashed_pid);

    // Apply the app's current upload gate (user consent, offline mode) before
    // submitting anything below, including the dumped run envelopes.
    if (options->run) {
        sentry__atomic_store(&options->run->user_consent,
            sentry__atomic_fetch(&ctx->user_consent));
        sentry__atomic_store(&options->run->offline_mode,
            sentry__atomic_fetch(&ctx->offline_mode));
    }

    // The crashing process dumps its pending logs, sessions, and transactions
    // before notifying the daemon. Queue those before writing the crash
    // envelope so an attachment-ref prewrite is not captured a second time.
    if (run_folder && options->transport && options->run) {
        sentry__process_run_envelopes(options, run_folder);
    } else {
        SENTRY_DEBUG("No run folder or transport for additional envelopes");
    }

    // mark the crash and end the session for a crashed process that skipped
    // its crash handler, e.g. on a fast-fail that WER handed to the daemon
    if (!handled) {
        sentry__write_crash_marker(options);
        end_crashed_session(options);
    }

    // Create envelope file in run directory
    char envelope_path[SENTRY_CRASH_MAX_PATH];
    int path_len = snprintf(
        envelope_path, sizeof(envelope_path), "%s", ctx->envelope_path);

    if (path_len < 0 || path_len >= (int)sizeof(envelope_path)) {
        SENTRY_WARN("Envelope path truncated or invalid");
        sentry_value_decref(base);
        sentry_value_decref(attachments);
        if (run_folder) {
            sentry__path_free(run_folder);
        }
        goto done;
    }

    SENTRY_DEBUGF("Creating envelope at: %s", envelope_path);

    // Capture screenshot if enabled (Windows only)
    // This is done in the daemon process (out-of-process) because
    // screenshot capture is NOT signal-safe (uses LoadLibrary, GDI+, etc.)
#if !defined(SENTRY_SCREENSHOT_NONE)
    if (ctx->attach_screenshot && run_folder) {
        SENTRY_DEBUG("Capturing screenshot");
        sentry_path_t *screenshot_path
            = sentry__path_join_str(run_folder, "screenshot.png");
        if (screenshot_path) {
            // Pass the crashed app's PID so we capture its windows, not the
            // daemon's
            if (sentry_screenshot_capture(
                    screenshot_path->path, (uint32_t)ctx->crashed_pid)
                == 0) {
                SENTRY_DEBUG("Screenshot captured successfully");
            } else {
                SENTRY_DEBUG("Screenshot capture failed");
            }
            sentry__path_free(screenshot_path);
        }
    }

    // Capture session replay if enabled. Like screenshot, this runs
    // out-of-process because the underlying OS APIs are not signal-safe.
    if (ctx->attach_session_replay && run_folder) {
        SENTRY_DEBUG("Capturing session replay");
        sentry_path_t *replay_path
            = sentry__path_join_str(run_folder, "session-replay.mp4");
        if (replay_path) {
            if (sentry__session_replay_capture(replay_path,
                    ctx->session_replay_duration, (uint32_t)ctx->crashed_pid)) {
                SENTRY_DEBUG("Session replay captured successfully");
            } else {
                SENTRY_DEBUG("Session replay capture failed");
            }
            sentry__path_free(replay_path);
        }
    }
#endif

    // On Linux, capture modules and threads from /proc for native mode
    // This must be done before the crashed process exits
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    if (use_native_mode) {
        if (ctx->module_count == 0) {
            SENTRY_DEBUG("Capturing modules from /proc/maps for debug_meta");
            capture_modules_from_proc_maps(ctx);
        }
        if (ctx->platform.num_threads <= 1) {
            SENTRY_DEBUG("Enumerating threads from /proc/task");
            enumerate_threads_from_proc(ctx);
        }
    }
#endif

    // On Windows, capture modules and threads from the crashed process
#if defined(SENTRY_PLATFORM_WINDOWS)
    if (use_native_mode) {
        if (ctx->module_count == 0) {
            SENTRY_DEBUG("Capturing modules from crashed process");
            capture_modules_from_process(ctx);
        }
        if (ctx->platform.num_threads <= 1) {
            SENTRY_DEBUG("Enumerating threads from crashed process");
            enumerate_threads_from_process(ctx);
        }
    }

    // wer_enabled only confirms WER module registration. Wait only when
    // wer_integration indicates the report ID and other metadata are expected,
    // to avoid waiting for the full crash-handler timeout when the WER service
    // is inactive.
    if (ctx->platform.wer_enabled && ctx->platform.wer_integration
        && !is_wer_done(ctx)) {
        SENTRY_DEBUG("Waiting for WER report ID, allowing app process to exit");
        sentry__atomic_store(&ctx->state, SENTRY_CRASH_STATE_PROCESSED);

        int elapsed_ms = 0;
        while (elapsed_ms < SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS
            && !is_wer_done(ctx)) {
            Sleep(SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS);
            elapsed_ms += SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS;
        }
    }
#endif

    // Upload large minidumps separately, and keep them out of the envelope
    bool minidump_ref = options->run && !sentry__string_empty(minidump_path)
        && attachment_is_placeholder(options, minidump_path);
    const char *embedded_minidump = minidump_ref ? "" : minidump_path;

    // Write envelope based on mode
    bool envelope_written = false;
    SENTRY_DEBUGF("Envelope decision: mode=%d, use_native_mode=%d, "
                  "need_minidump=%d, minidump_path='%s'",
        mode, use_native_mode, need_minidump,
        minidump_path[0] ? minidump_path : "(empty)");
    if (use_native_mode) {
        // Mode 1 (NATIVE) or Mode 2 (NATIVE_WITH_MINIDUMP)
        SENTRY_DEBUGF("Writing envelope with native stacktrace, passing "
                      "minidump_path=%s",
            embedded_minidump[0] ? embedded_minidump : "NULL");
        envelope_written
            = write_envelope_with_native_stacktrace(options, envelope_path, ctx,
                base, embedded_minidump, run_folder, attachments);
    } else {
        // Mode 0 (MINIDUMP only)
        SENTRY_DEBUG("Writing envelope with minidump");
        envelope_written = write_envelope_with_minidump(options, ctx,
            envelope_path, base, embedded_minidump, run_folder, attachments);
    }

    if (!envelope_written) {
        SENTRY_WARN("Failed to write envelope");
        sentry_value_decref(base);
        sentry_value_decref(attachments);
        if (run_folder) {
            sentry__path_free(run_folder);
        }
        goto done;
    }
    SENTRY_DEBUG("Envelope written successfully");

    // Read envelope and send via transport
    SENTRY_DEBUG("Reading envelope file back");

    // Check if file exists and get size
#if defined(SENTRY_PLATFORM_WINDOWS)
    wchar_t *wenvelope_path = sentry__string_to_wstr(envelope_path);
    struct _stat64 st;
    if (wenvelope_path && _wstat64(wenvelope_path, &st) == 0) {
        SENTRY_DEBUGF(
            "Envelope file exists, size=%lld bytes", (long long)st.st_size);
    } else {
        SENTRY_WARNF("Envelope file stat failed: %s", strerror(errno));
    }
    sentry_free(wenvelope_path);
#else
    struct stat st;
    if (stat(envelope_path, &st) == 0) {
        SENTRY_DEBUGF("Envelope file exists, size=%ld bytes", (long)st.st_size);
    } else {
        SENTRY_WARNF("Envelope file stat failed: %s", strerror(errno));
    }
#endif

    sentry_path_t *env_path = sentry__path_from_str(envelope_path);
    if (!env_path) {
        SENTRY_WARN("Failed to create envelope path");
        goto cleanup;
    }

    sentry_envelope_t *envelope = sentry__envelope_from_path(env_path);
    if (!envelope && embedded_minidump[0]) {
        // Report the crash with a native stacktrace, which needs no minidump
        SENTRY_WARN("Failed to read envelope file, retrying without minidump");
        if (write_envelope_with_native_stacktrace(options, envelope_path, ctx,
                base, NULL, run_folder, attachments)) {
            envelope = sentry__envelope_from_path(env_path);
        }
    }
    sentry__path_free(env_path);

    if (!envelope) {
        SENTRY_WARN("Failed to read envelope file");
        goto cleanup;
    }

    add_attachment_refs(envelope, options, attachments);
    if (minidump_ref) {
        add_minidump_ref(envelope, options, minidump_path, run_folder);
    }

    // Keep the attachment-refs in the crash envelope for the next launch.
    // Adding them materializes the envelope.
    if (!sentry__envelope_is_raw(envelope)
        && sentry__envelope_has_content_type(
            envelope, SENTRY_ATTACHMENT_REF_MIME)
        && sentry_envelope_write_to_file(envelope, envelope_path) != 0) {
        SENTRY_WARN("Failed to write envelope with attachment-refs");
    }

#if defined(SENTRY_PLATFORM_ANDROID)
    sentry_path_t *android_native_envelope_path
        = make_run_envelope_path(options->run, envelope);
#endif

    SENTRY_DEBUG("Envelope loaded, capturing");

    // Launch reporter, or fall back to transport (consent/caching in core).
    if (!sentry__launch_external_crash_reporter(options, envelope)) {
#if defined(SENTRY_PLATFORM_ANDROID)
        // Tombstone merging needs the sentry-java crash service. The
        // standalone daemon is only used in tests and is not supported in
        // apps, so it handles the envelope as on Linux.
        if (daemon && android_native_envelope_path) {
            if (!options->run
                || !sentry__run_write_envelope(options->run, envelope)) {
                SENTRY_WARN("Failed to dump crash envelope to run folder");
            } else {
                SENTRY_DEBUG(
                    "Crash envelope written for Android tombstone merging");
                sentry__atomic_store(&ctx->state, SENTRY_CRASH_STATE_DONE);
                SENTRY_DEBUG("Released crashed process for Android tombstone");
                strncpy(daemon->envelope_path,
                    android_native_envelope_path->path,
                    sizeof(daemon->envelope_path) - 1);
                daemon->envelope_path[sizeof(daemon->envelope_path) - 1] = '\0';
                daemon->event = sentry_value_incref(base);
                sentry_envelope_free(envelope);
                envelope = NULL;
            }
        }
#endif
        if (envelope) {
            if (options->transport && options->run) {
                SENTRY_DEBUG("Capturing crash envelope");
                if (!sentry__run_should_skip_upload(options->run)) {
                    *event_id = sentry__envelope_get_event_id(envelope);
                }
                sentry__capture_envelope(options->transport, envelope, options);
                crash_captured = true;
                SENTRY_DEBUG("Crash envelope captured (queued)");
            } else {
                SENTRY_WARN("No transport available for sending envelope");
                sentry_envelope_free(envelope);
            }
        }
    } else {
        crash_captured = true;
    }

#if defined(SENTRY_PLATFORM_ANDROID)
    sentry__path_free(android_native_envelope_path);
#endif

    // A crash sent via transport keeps its event until the send has finished.
    if (run_folder && sentry_uuid_is_nil(event_id)) {
        sentry__crash_event_remove(run_folder);
    }

    // Keep the original crash envelope for the callback on the next launch.
    // A crash sent via transport keeps it until the send has finished.
    if (!ctx->has_on_crashed_last_run && sentry_uuid_is_nil(event_id)) {
#if defined(SENTRY_PLATFORM_UNIX)
        unlink(envelope_path);
#elif defined(SENTRY_PLATFORM_WINDOWS)
        wchar_t *wenvelope_unlink = sentry__string_to_wstr(envelope_path);
        if (wenvelope_unlink) {
            _wunlink(wenvelope_unlink);
            sentry_free(wenvelope_unlink);
        }
#endif
    }

cleanup:
    // flush replay only after the crash itself was captured
    if (crash_captured && options->transport
        && sentry__session_replay_has_pending(options)) {
        sentry__session_replay_flush_pending(options, options->transport, base);
    }

    sentry__path_free(run_folder);
    sentry_value_decref(base);
    sentry_value_decref(attachments);

    SENTRY_DEBUG("Crash processing completed successfully");

done:
    SENTRY_DEBUG("Processing crash - END");
    SENTRY_DEBUG("Crash processing complete");
    return crash_captured;
}

#if defined(SENTRY_PLATFORM_ANDROID)
__attribute__((visibility("default"))) int
sentry_android_crash_daemon_send(
    sentry_crash_daemon_t *daemon, const char *path, uint64_t timeout)
{
    if (!path || !path[0]) {
        android_cleanup_pending_crash_daemon(daemon, false);
        return SENTRY_ANDROID_SEND_FAILED;
    }

    sentry_path_t *envelope_path = sentry__path_from_str(path);
    sentry_envelope_t *envelope
        = envelope_path ? sentry__envelope_from_path(envelope_path) : NULL;
    if (envelope_path) {
        sentry__path_free(envelope_path);
    }
    if (!envelope) {
        SENTRY_WARN("Failed to read merged Android crash envelope");
        android_cleanup_pending_crash_daemon(daemon, false);
        return SENTRY_ANDROID_SEND_FAILED;
    }

    sentry_android_send_result_t result = SENTRY_ANDROID_SEND_FAILED;
    if (daemon->options->transport && daemon->options->run) {
        SENTRY_DEBUG("Capturing merged Android crash envelope");
        // keep a failed upload in the run folder for the next launch
        sentry__http_transport_set_dump_failed(
            daemon->options->transport, true);
        sentry_uuid_t event_id = sentry__envelope_get_event_id(envelope);

        // keep a copy for the next launch until the send has finished
        sentry_path_t *raw_path = sentry__path_from_str(daemon->envelope_path);
        sentry_path_t *pending_path = sentry__path_join_str(
            daemon->options->run->run_path, "__sentry-pending.envelope");
        if (raw_path && strcmp(path, daemon->envelope_path) != 0) {
            sentry_path_t *merged_path = sentry__path_from_str(path);
            if (merged_path
                && sentry__path_rename(merged_path, raw_path) != 0) {
                sentry__path_remove(merged_path);
            }
            sentry__path_free(merged_path);
        }
        bool pending = raw_path && pending_path
            && !sentry__run_should_skip_upload(daemon->options->run)
            && sentry__path_rename(raw_path, pending_path) == 0;
        if (raw_path && !pending) {
            sentry__path_remove(raw_path);
        }

        sentry__capture_envelope(
            daemon->options->transport, envelope, daemon->options);

        // flush replay only after the crash itself was captured
        if (sentry__session_replay_has_pending(daemon->options)) {
            sentry__session_replay_flush_pending(
                daemon->options, daemon->options->transport, daemon->event);
        }

        daemon->options->shutdown_timeout = timeout;
        int rv = sentry__transport_shutdown(
            daemon->options->transport, daemon->options->shutdown_timeout);
        daemon->transport_shutdown = true;
        if (rv != 0) {
            SENTRY_WARN("transport did not shut down cleanly");
        }
        sentry__transport_dump_queue(
            daemon->options->transport, daemon->options->run);
        sentry__http_transport_set_retry_enabled(
            daemon->options->transport, false);
        sentry__http_transport_set_dump_failed(
            daemon->options->transport, false);
        sentry_uuid_t last_event_id = sentry__http_transport_get_last_event_id(
            daemon->options->transport);
        // the dump and a failed upload both write the raw envelope path
        if (raw_path && sentry__path_is_file(raw_path)) {
            result = SENTRY_ANDROID_SEND_KEPT;
        } else if (!sentry_uuid_is_nil(&event_id)
            && sentry__uuid_eq(&last_event_id, &event_id)) {
            result = SENTRY_ANDROID_SEND_SENT;
        }
        if (pending) {
            if (result == SENTRY_ANDROID_SEND_FAILED) {
                // the next launch sends the pending copy
                result = SENTRY_ANDROID_SEND_KEPT;
            } else {
                sentry__path_remove(pending_path);
            }
        }
        sentry__path_free(pending_path);
        sentry__path_free(raw_path);
    } else {
        SENTRY_WARN(
            "No transport available for sending Android crash envelope");
        sentry_envelope_free(envelope);
    }

    android_cleanup_pending_crash_daemon(daemon, false);
    return result;
}

__attribute__((visibility("default"))) void
sentry_android_crash_daemon_close(sentry_crash_daemon_t *daemon)
{
    // the next launch sends the unsent envelope
    android_cleanup_pending_crash_daemon(daemon, false);
}

static void
android_cleanup_pending_crash_daemon(
    sentry_crash_daemon_t *daemon, bool discard_envelope)
{
    if (discard_envelope && daemon->envelope_path[0]) {
        sentry_path_t *path = sentry__path_from_str(daemon->envelope_path);
        if (path) {
            sentry__path_remove(path);
            sentry__path_free(path);
        }
    }
    if (daemon->options) {
        if (daemon->options->transport && !daemon->transport_shutdown) {
            sentry__transport_shutdown(daemon->options->transport, 0);
            sentry__transport_dump_queue(
                daemon->options->transport, daemon->options->run);
        }
        sentry_options_free(daemon->options);
    }
    sentry_transport_free(daemon->transport);
    if (daemon->ipc) {
        sentry__crash_ipc_unlink(daemon->ipc);
        sentry__crash_ipc_free(daemon->ipc);
    }
    if (daemon->log_file) {
        sentry__logger_disable();
        fclose(daemon->log_file);
    }

    sentry_value_decref(daemon->event);
    sentry_free(daemon);
}
#endif

/**
 * Check if parent process is still alive
 */
static bool
is_parent_alive(sentry_process_handle_t parent)
{
#if defined(SENTRY_PLATFORM_UNIX)
    // Send signal 0 to check if process exists
    return kill(parent, 0) == 0 || errno != ESRCH;
#elif defined(SENTRY_PLATFORM_WINDOWS)
    if (!parent) {
        return false; // Process doesn't exist or can't be accessed
    }
    // Check if process has exited
    return WaitForSingleObject(parent, 0) == WAIT_TIMEOUT;
#endif
}

/**
 * Custom logger function that writes to a file
 * Used by the daemon to log its activity
 */
static void
daemon_file_logger(
    sentry_level_t level, const char *message, va_list args, void *userdata)
{
    FILE *log_file = (FILE *)userdata;
    if (!log_file) {
        return;
    }

    // Get current timestamp
    time_t now = time(NULL);
#if defined(SENTRY_PLATFORM_WINDOWS)
    struct tm *tm_info = localtime(&now);
#else
    struct tm tm_buf;
    struct tm *tm_info = localtime_r(&now, &tm_buf);
#endif
    char timestamp[SENTRY_CRASH_TIMESTAMP_SIZE];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", tm_info);

    // Get level description from Sentry's formatter
    const char *level_str = sentry__logger_describe(level);

    // Write log entry
    fprintf(log_file, "[%s] %s", timestamp, level_str);
    vfprintf(log_file, message, args);
    fprintf(log_file, "\n");
    fflush(log_file); // Flush immediately to ensure logs are written
}

static long g_crash_handling = 0;

static void
dump_crash_queue(void)
{
    if (!sentry__atomic_compare_swap(&g_crash_handling, 0, 1)) {
        return;
    }

#if defined(SENTRY_PLATFORM_UNIX)
    (void)!sentry__enter_signal_handler();
    sentry__page_allocator_enable();
#endif
    sentry__logger_disable();

    SENTRY_WITH_OPTIONS (options) {
        if (options->run && options->transport) {
            sentry__transport_dump_queue(options->transport, options->run);
            sentry__http_transport_set_retry_enabled(options->transport, false);
        }
    }

#if defined(SENTRY_PLATFORM_UNIX)
    sentry__leave_signal_handler();
#endif
}

#if defined(SENTRY_PLATFORM_ANDROID)
int
sentry__crash_daemon_main(pid_t app_pid, uint64_t app_tid, int notify_eventfd,
    int ready_eventfd, int shm_fd, int message_fd,
    sentry_crash_daemon_t *daemon)
#elif defined(SENTRY_PLATFORM_LINUX)
int
sentry__crash_daemon_main(pid_t app_pid, uint64_t app_tid, int notify_eventfd,
    int ready_eventfd, int shm_fd, int message_fd)
#elif defined(SENTRY_PLATFORM_MACOS)
int
sentry__crash_daemon_main(pid_t app_pid, uint64_t app_tid, int notify_pipe_read,
    int ready_pipe_write, int shm_fd, int message_fd)
#elif defined(SENTRY_PLATFORM_WINDOWS)
int
sentry__crash_daemon_main(pid_t app_pid, uint64_t app_tid, HANDLE event_handle,
    HANDLE ready_event_handle, HANDLE message_read_handle)
#endif
{
    // Initialize IPC first (attach to shared memory created by parent)
    // We need this to get the database path for logging
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    sentry_crash_ipc_t *ipc = sentry__crash_ipc_init_daemon(
        app_pid, app_tid, notify_eventfd, ready_eventfd, shm_fd, message_fd);
#elif defined(SENTRY_PLATFORM_MACOS)
    sentry_crash_ipc_t *ipc = sentry__crash_ipc_init_daemon(app_pid, app_tid,
        notify_pipe_read, ready_pipe_write, shm_fd, message_fd);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    sentry_crash_ipc_t *ipc = sentry__crash_ipc_init_daemon(app_pid, app_tid,
        event_handle, ready_event_handle, message_read_handle);
#endif
    if (!ipc) {
#if defined(SENTRY_PLATFORM_ANDROID)
        close(notify_eventfd);
        close(ready_eventfd);
        close(message_fd);
#endif
        return 1;
    }

#if defined(SENTRY_PLATFORM_ANDROID)
    // the crash service hosts a daemon for each app process
    bool shared_process = daemon != NULL;
#else
    bool shared_process = false;
#endif

    // Set up logging to file for daemon BEFORE redirecting streams
    char log_path[SENTRY_CRASH_MAX_PATH];
    FILE *log_file = NULL;

#if defined(SENTRY_PLATFORM_WINDOWS)
    // On Windows, convert UTF-8 path to wide characters for proper file
    // handling
    int log_path_len = snprintf(log_path, sizeof(log_path),
        "%s\\sentry-daemon.log", ipc->shmem->run_path);

    if (log_path_len > 0 && log_path_len < (int)sizeof(log_path)) {
        wchar_t *wlog_path = sentry__string_to_wstr(log_path);
        if (wlog_path) {
            log_file = _wfopen(wlog_path, L"w");
            sentry_free(wlog_path);
        }
    }
#else
    int log_path_len = snprintf(log_path, sizeof(log_path),
        "%s/sentry-daemon.log", ipc->shmem->run_path);

    if (!shared_process && log_path_len > 0
        && log_path_len < (int)sizeof(log_path)) {
        log_file = fopen(log_path, "w");
    }
#endif

    if (log_file) {
        // Disable buffering for immediate writes
        setvbuf(log_file, NULL, _IONBF, 0);

        // Set up Sentry logger to write to file
        // Use log level from parent's debug setting
        sentry_level_t log_level = ipc->shmem->debug_enabled
            ? (sentry_level_t)ipc->shmem->logger_level
            : SENTRY_LEVEL_INFO;
        sentry_logger_t file_logger = { .logger_func = daemon_file_logger,
            .logger_data = log_file,
            .logger_level = log_level };
        sentry__logger_set_global(file_logger);
        sentry__logger_enable();

        SENTRY_DEBUG("=== Daemon starting ===");
        SENTRY_DEBUGF("App PID: %lu", (unsigned long)app_pid);
        SENTRY_DEBUGF("Database path: %s", ipc->shmem->database_path);
    }

#if defined(SENTRY_PLATFORM_ANDROID)
    if (shared_process && ipc->shmem->debug_enabled) {
        pthread_once(&g_android_logcat_once, android_install_logcat_logger);
    }
#endif

#if defined(SENTRY_PLATFORM_UNIX)
    // other threads of a shared process own the standard streams
    if (!shared_process) {
        // Close standard streams to avoid interfering with parent
        close(STDIN_FILENO);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        // Open /dev/null for std streams
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
#    if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13
// dup2() accepts the closed standard streams as targets
#        pragma GCC diagnostic push
#        pragma GCC diagnostic ignored "-Wanalyzer-fd-use-without-check"
#    endif
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
#    if defined(__GNUC__) && !defined(__clang__) && __GNUC__ >= 13
#        pragma GCC diagnostic pop
#    endif
            if (devnull > STDERR_FILENO) {
                close(devnull);
            }
        }
    }
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // On Windows, redirect stdin/stdout to NUL
    // But redirect stderr to the log file so fprintf(stderr) appears in the log
    (void)freopen("NUL", "r", stdin);
    (void)freopen("NUL", "w", stdout);

    (void)freopen("NUL", "w", stderr);
#endif

    // Initialize Sentry options for daemon (reuses all SDK infrastructure)
    sentry_options_t *options = sentry_options_new();
    if (!options) {
        SENTRY_ERROR("sentry_options_new() failed");
        sentry__crash_ipc_free(ipc);
        if (log_file) {
            sentry__logger_disable();
            fclose(log_file);
        }
        return 1;
    }
#if defined(SENTRY_PLATFORM_ANDROID)
    if (daemon) {
        sentry_options_set_transport(options, daemon->transport);
        daemon->transport = NULL;
    }
#endif

    sentry_options_set_database_path(options, ipc->shmem->database_path);

    // Use debug logging and screenshot settings from parent process
    sentry_options_set_debug(options, ipc->shmem->debug_enabled);
    options->attach_screenshot = ipc->shmem->attach_screenshot;
    options->attach_session_replay = ipc->shmem->attach_session_replay;
    options->session_replay_duration = ipc->shmem->session_replay_duration;
    options->cache_keep = (sentry_cache_keep_t)ipc->shmem->cache_keep;
    options->enable_large_attachments = ipc->shmem->enable_large_attachments;
    options->http_retry = false;
    options->shutdown_timeout = ipc->shmem->shutdown_timeout;
    // Use a longer default timeout for async uploads, which run in the
    // background after the crashed app exits.
    if (!sentry__options_has_shutdown_timeout(options)
        && ipc->shmem->crash_upload_mode == SENTRY_CRASH_UPLOAD_MODE_ASYNC) {
        options->shutdown_timeout = SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS;
    }
    options->transfer_timeout = ipc->shmem->transfer_timeout;

    // Set custom logger that writes to file
    if (log_file) {
        sentry_options_set_logger(options, daemon_file_logger, log_file);
    }

    // Set DSN if configured
    if (ipc->shmem->dsn[0] != '\0') {
        SENTRY_DEBUGF("Setting DSN: %s", ipc->shmem->dsn);
        sentry_options_set_dsn(options, ipc->shmem->dsn);
    } else {
        SENTRY_DEBUG("No DSN configured");
    }

    // Set transport configuration from parent process options
    if (ipc->shmem->ca_certs[0] != '\0') {
        SENTRY_DEBUGF("Setting CA certs: %s", ipc->shmem->ca_certs);
        sentry_options_set_ca_certs(options, ipc->shmem->ca_certs);
    }

    if (ipc->shmem->has_proxy) {
        SENTRY_DEBUGF("Setting proxy: %s", ipc->shmem->proxy);
        sentry_options_set_proxy(options, ipc->shmem->proxy);
    }

    if (ipc->shmem->user_agent[0] != '\0') {
        SENTRY_DEBUGF("Setting user agent: %s", ipc->shmem->user_agent);
        sentry_free(options->user_agent);
        options->user_agent = sentry__string_clone(ipc->shmem->user_agent);
    }

    // Adopt existing run
    SENTRY_DEBUG("Adopting existing run");
    sentry_path_t *run_path = sentry__path_from_str(ipc->shmem->run_path);
    if (options->database_path && run_path) {
        options->run = sentry__run_adopt(options->database_path, run_path);
        if (options->run) {
            options->run->require_user_consent
                = ipc->shmem->require_user_consent;
        }
    }
    sentry__path_free(run_path);

    // Set external crash reporter if configured
    if (ipc->shmem->external_reporter_path[0] != '\0') {
        SENTRY_DEBUGF("Setting external reporter: %s",
            ipc->shmem->external_reporter_path);
        sentry_path_t *reporter
            = sentry__path_from_str(ipc->shmem->external_reporter_path);
        if (reporter) {
            options->external_crash_reporter = reporter;
        }
    }

    SENTRY_DEBUG("Daemon options fully initialized");

#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // Use the inherited eventfd from parent
    ipc->notify_fd = notify_eventfd;
    ipc->ready_fd = ready_eventfd;
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // On Windows, event handle is already opened by name in init_daemon
    // Don't overwrite it with the parent's handle (handles are per-process)
    (void)event_handle;
    (void)ready_event_handle;
    (void)message_read_handle;
#endif

#if defined(SENTRY_PLATFORM_WINDOWS)
    // Open handle to parent process with SYNCHRONIZE for WaitForSingleObject
    // in is_parent_alive(). Once on startup because OpenProcess fails on OOM.
    ipc->parent_handle = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)app_pid);
    if (!ipc->parent_handle) {
        SENTRY_WARNF(
            "Failed to open parent process handle: %lu", GetLastError());
    }
#else
    ipc->parent_handle = app_pid;
#endif

    if (!sentry__crash_scope_init(&ipc->scope, ipc->shmem->max_breadcrumbs)) {
        sentry__crash_ipc_free(ipc);
        sentry_options_free(options);
        if (log_file) {
            sentry__logger_disable();
            fclose(log_file);
        }
        return 1;
    }

#if defined(SENTRY_PLATFORM_ANDROID)
    // mapped ahead of the crash, which then goes without symbols on failure
    void *sym_sources
        = mmap(NULL, SENTRY_CRASH_MAX_MODULES * sizeof(*g_sym_sources),
            PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (sym_sources != MAP_FAILED) {
        g_sym_sources = sym_sources;
    } else {
        SENTRY_WARN("Failed to map the symbol cache");
    }
#endif

    // Signal to parent that daemon is ready
    SENTRY_DEBUG("Signaling ready to parent");
    sentry__crash_ipc_signal_ready(ipc);

    // Transport is already initialized by sentry_options_new(), except when
    // SENTRY_TRANSPORT=none. Mirror sentry_init() by installing the internal
    // null transport in that case, then start it.
    if (!options->transport) {
        options->transport = sentry__transport_new_null();
    }
    if (options->transport) {
        SENTRY_DEBUG("Starting transport");
        sentry__transport_startup(options->transport, options);
        // Set http_retry after transport startup to keep daemon-side retry
        // polling disabled, while letting capture cache consent-revoked
        // envelopes in retry format for the app to send on restart and
        // letting the transport do the same for failed uploads.
        options->http_retry = ipc->shmem->http_retry;
        sentry__http_transport_set_retry_enabled(
            options->transport, options->http_retry);
    } else {
        SENTRY_WARN("No transport available");
    }

    // process-wide, not per daemon
    bool crash_handler_installed = false;
    if (!shared_process) {
        sentry__options_set(options);
        crash_handler_installed
            = sentry__crash_handler_init(
                  NULL, SENTRY_HANDLER_STRATEGY_DEFAULT, dump_crash_queue)
            == 0;
        if (!crash_handler_installed) {
            SENTRY_WARN("Failed to install daemon crash handler");
        }
    }

    SENTRY_DEBUG("Entering main loop");

    // Daemon main loop
    bool crash_processed = false;
    sentry_uuid_t crash_event_id = sentry_uuid_nil();
    uint64_t crash_deadline = 0;
    while (true) {
        // Wait for crash notification (with timeout to check parent health)
        bool wait_result = sentry__crash_ipc_receive(
            ipc, SENTRY_CRASH_DAEMON_WAIT_TIMEOUT_MS);
        if (wait_result) {
            SENTRY_DEBUG("Event signaled, checking crash state");
        }

        // Check shared state even when notifications are lost
        long state = sentry__atomic_fetch(&ipc->shmem->state);
        bool parent_alive = is_parent_alive(ipc->parent_handle);
        if (!parent_alive) {
            // The parent may have published a crash just before exiting.
            state = sentry__atomic_fetch(&ipc->shmem->state);
        }
        if (state == SENTRY_CRASH_STATE_CRASHED) {
            SENTRY_DEBUG("Crash notification received, processing");
#if defined(SENTRY_PLATFORM_ANDROID)
            bool crash_captured
                = sentry__process_crash(options, ipc, daemon, &crash_event_id);
#else
            bool crash_captured
                = sentry__process_crash(options, ipc, NULL, &crash_event_id);
#endif
            crash_processed = true;

            if (crash_captured
                && ipc->shmem->crash_upload_mode
                    == SENTRY_CRASH_UPLOAD_MODE_ASYNC) {
                // Crash data is durable after processing returns;
                // remaining daemon work does not require the crashed
                // process.
                SENTRY_DEBUG("Crash captured, allowing app process to exit");
                sentry__atomic_store(
                    &ipc->shmem->state, SENTRY_CRASH_STATE_CAPTURED);
            }

            // After processing crash, exit regardless of parent state
            // (parent has likely already exited after re-raising signal)
            SENTRY_DEBUG("Crash processed, daemon exiting");
            break;
        }

        if (state == SENTRY_CRASH_STATE_CRASHING) {
            if (!crash_deadline) {
                crash_deadline = sentry__monotonic_time()
                    + SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS;
                SENTRY_DEBUG("Crash handling started, waiting for completion");
            }
            if (!parent_alive) {
                SENTRY_WARN(
                    "Parent process exited before crash handling completed");
                break;
            }
            if (sentry__monotonic_time() >= crash_deadline) {
                crash_deadline = UINT64_MAX; // Warn only once
                SENTRY_WARN("Crash handler has not completed; waiting for "
                            "crash context");
            }
        } else if (wait_result) {
            // If crash already processed, just ignore spurious notifications
            SENTRY_DEBUG("Spurious notification or already processed");
        }

        if (ipc->scope.stopped && state != SENTRY_CRASH_STATE_CRASHING) {
            break;
        }
        if (ipc->message_closed && parent_alive) {
            // retain legacy WER notifications after the app closes its stream
            ipc->notify_pending = sentry__crash_ipc_wait(
                ipc, SENTRY_CRASH_DAEMON_WAIT_TIMEOUT_MS);
        }

        // Check if parent is still alive (only if no crash processed yet)
        if (!parent_alive && !ipc->notify_pending) {
            SENTRY_DEBUG("Parent process exited without crash");
            break;
        }
    }

    SENTRY_DEBUG("Daemon exiting");

#if defined(SENTRY_PLATFORM_ANDROID)
    if (g_sym_sources) {
        munmap(
            g_sym_sources, SENTRY_CRASH_MAX_MODULES * sizeof(*g_sym_sources));
        g_sym_sources = NULL;
    }
#endif
#if defined(SENTRY_PLATFORM_UNIX) && defined(__arm__)
    sentry_free(g_vmas);
    g_vmas = NULL;
    g_vma_count = 0;
    g_vma_capacity = 0;
#endif

#if defined(SENTRY_PLATFORM_ANDROID)
    if (daemon && daemon->envelope_path[0]) {
        daemon->options = options;
        daemon->ipc = ipc;
        daemon->log_file = log_file;
        return 0;
    }
#endif

    // Cleanup
    if (options) {
        if (options->transport) {
            // Wait for the configured SDK shutdown timeout to send pending
            // envelopes (crash envelope + logs envelope, etc.).
            int rv = sentry__transport_shutdown(options->transport,
                sentry_options_get_shutdown_timeout(options));
            if (rv != 0) {
                SENTRY_WARN("transport did not shut down cleanly");
            }

            if (crash_processed) {
                sentry__transport_dump_queue(options->transport, options->run);
                // The dump already wrote any upload the worker is still stuck
                // on. Don't cache it for retry as well if it fails before exit.
                sentry__http_transport_set_retry_enabled(
                    options->transport, false);
                retain_crash_envelope(options, ipc->shmem, crash_event_id);
            }
        }
    }
    if (crash_handler_installed) {
        sentry__crash_handler_shutdown();
    }
    if (!shared_process) {
        sentry__options_set(NULL);
    }

    if (crash_processed) {
        // Mark as done
        SENTRY_DEBUG("Marking crash state as DONE");
        sentry__atomic_store(&ipc->shmem->state, SENTRY_CRASH_STATE_DONE);
    }
    if (crash_processed || !is_parent_alive(ipc->parent_handle)) {
        sentry__crash_ipc_unlink(ipc);
    }
    sentry__crash_ipc_free(ipc);

    // Close log file
    if (log_file) {
        sentry__logger_disable();
        fclose(log_file);
    }

    if (options) {
        sentry_options_free(options);
    }

    return 0;
}

// When built as standalone executable, provide main entry point
#ifdef SENTRY_CRASH_DAEMON_STANDALONE

#    if defined(SENTRY_PLATFORM_XBOX)
// Thin wrappers provided by sentry-xbox; the daemon doesn't link XGameRuntime
// directly so these indirections keep all Xbox-platform coupling on that side.
extern bool sentry__xbox_game_runtime_initialize(void);
extern void sentry__xbox_game_runtime_uninitialize(void);

extern bool sentry__xbox_ensure_network_initialized(void);

static DWORD WINAPI
sentry__xbox_network_prewarm_thread_proc(LPVOID param)
{
    (void)param;
    (void)sentry__xbox_ensure_network_initialized();
    return 0;
}
#    endif

static int
run(int argc, char **argv)
{
    // Expected arguments:
    //   Linux/macOS/Android: <app_pid> <app_tid> <notify_handle> <ready_handle>
    //                        <shm_fd> <message_fd>
    //   Windows: <app_pid> <app_tid> <notify_handle> <ready_handle>
    //            <message_handle>
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_MACOS)       \
        || defined(SENTRY_PLATFORM_ANDROID)
    if (argc < 7) {
        fprintf(stderr,
            "Usage: sentry-crash <app_pid> <app_tid> <notify_handle> "
            "<ready_handle> <shm_fd> <message_fd>\n");
        return 1;
    }
#    else
    if (argc < 6) {
        fprintf(stderr,
            "Usage: sentry-crash <app_pid> <app_tid> <notify_handle> "
            "<ready_handle> <message_handle>\n");
        return 1;
    }
#    endif

    // Parse arguments
    pid_t app_pid = (pid_t)strtoul(argv[1], NULL, 10);
    uint64_t app_tid = strtoull(argv[2], NULL, 16);

#    if defined(SENTRY_PLATFORM_ANDROID)
    int notify_eventfd = atoi(argv[3]);
    int ready_eventfd = atoi(argv[4]);
    int shm_fd_arg = atoi(argv[5]);
    int message_fd = atoi(argv[6]);
    return sentry__crash_daemon_main(app_pid, app_tid, notify_eventfd,
        ready_eventfd, shm_fd_arg, message_fd, NULL);
#    elif defined(SENTRY_PLATFORM_LINUX)
    int notify_eventfd = atoi(argv[3]);
    int ready_eventfd = atoi(argv[4]);
    int shm_fd_arg = atoi(argv[5]);
    int message_fd = atoi(argv[6]);
    return sentry__crash_daemon_main(app_pid, app_tid, notify_eventfd,
        ready_eventfd, shm_fd_arg, message_fd);
#    elif defined(SENTRY_PLATFORM_MACOS)
    int notify_pipe_read = atoi(argv[3]);
    int ready_pipe_write = atoi(argv[4]);
    int shm_fd_arg = atoi(argv[5]);
    int message_fd = atoi(argv[6]);
    return sentry__crash_daemon_main(app_pid, app_tid, notify_pipe_read,
        ready_pipe_write, shm_fd_arg, message_fd);
#    elif defined(SENTRY_PLATFORM_WINDOWS)
    unsigned long long event_handle_val = strtoull(argv[3], NULL, 10);
    unsigned long long ready_event_val = strtoull(argv[4], NULL, 10);
    unsigned long long message_handle_val = strtoull(argv[5], NULL, 10);
    HANDLE event_handle = (HANDLE)(uintptr_t)event_handle_val;
    HANDLE ready_event_handle = (HANDLE)(uintptr_t)ready_event_val;
    HANDLE message_read_handle = (HANDLE)(uintptr_t)message_handle_val;

#        if defined(SENTRY_PLATFORM_XBOX)
    // Required before any XNetworking call the transport makes at
    // crash-upload time.
    if (!sentry__xbox_game_runtime_initialize()) {
        return 1;
    }

    HANDLE network_prewarm_thread = CreateThread(
        NULL, 0, sentry__xbox_network_prewarm_thread_proc, NULL, 0, NULL);
#        endif

    int rv = sentry__crash_daemon_main(app_pid, app_tid, event_handle,
        ready_event_handle, message_read_handle);

#        if defined(SENTRY_PLATFORM_XBOX)
    if (network_prewarm_thread) {
        WaitForSingleObject(network_prewarm_thread, INFINITE);
        CloseHandle(network_prewarm_thread);
    }

    sentry__xbox_game_runtime_uninitialize();
#        endif
    return rv;
#    else
    fprintf(stderr, "Platform not supported\n");
    return 1;
#    endif
}

int
main(int argc, char **argv)
{
    return run(argc, argv) ? SENTRY_CRASH_DAEMON_EXIT_FAILURE : 0;
}

#endif // SENTRY_CRASH_DAEMON_STANDALONE
