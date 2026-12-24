#ifndef SENTRY_CRASH_CONTEXT_H_INCLUDED
#define SENTRY_CRASH_CONTEXT_H_INCLUDED

// _XOPEN_SOURCE must be defined before any system header inclusion for
// ucontext_t to be fully exposed on strict POSIX-conforming systems.
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#    define _XOPEN_SOURCE 700
#endif

#include "sentry.h" // For sentry_minidump_mode_t
#include "sentry_boot.h"
#include "sentry_options.h"
#include "sentry_os.h"
#include "sentry_sync.h"
#include "sentry_utils.h"
#include "sentry_value.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(SENTRY_PLATFORM_UNIX)
#    include <signal.h>
#    include <sys/types.h>
#    include <ucontext.h>
#    include <unistd.h>
#elif defined(SENTRY_PLATFORM_WINDOWS)
#    include <windows.h>
// MinGW provides pid_t in sys/types.h, MSVC doesn't
#    if defined(__MINGW32__) || defined(__MINGW64__)
#        include <sys/types.h>
#    else
// MSVC doesn't have pid_t - define it as DWORD
typedef DWORD pid_t;
#    endif
#endif

#define SENTRY_CRASH_MAGIC 0x53454E54 // "SENT"
#define SENTRY_CRASH_VERSION 2

// Limits for crash context (used in shared memory and minidump writers)
#define SENTRY_CRASH_MAX_THREADS 256
#define SENTRY_CRASH_MAX_MODULES 2048
#define SENTRY_CRASH_MAX_MAPPINGS 4096
// Max frames for pre-captured backtrace (crash handler -> daemon)
#define SENTRY_CRASH_MAX_BACKTRACE_FRAMES 128

typedef struct {
    uint32_t count;
    uint8_t frame_pointer;
    uint64_t ips[SENTRY_CRASH_MAX_BACKTRACE_FRAMES];
} sentry_crash_capture_t;

// Max path length in crash context
// Use system PATH_MAX where available (typically 4096 on Linux/macOS, 260 on
// Windows) Fall back to 4096 for safety on systems without PATH_MAX
#if defined(PATH_MAX)
#    define SENTRY_CRASH_MAX_PATH PATH_MAX
#elif defined(MAX_PATH)
#    define SENTRY_CRASH_MAX_PATH MAX_PATH
#else
#    define SENTRY_CRASH_MAX_PATH 4096
#endif

// Buffer sizes for IPC and file operations
#define SENTRY_CRASH_IPC_NAME_SIZE                                             \
    64 // Size for IPC object names (shm, semaphore, event)
#define SENTRY_CRASH_SIGNAL_STACK_SIZE 65536 // 64KB stack for signal handler
#define SENTRY_CRASH_FILE_BUFFER_SIZE (8 * 1024) // 8KB for file I/O operations

// Envelope and header buffer sizes
#define SENTRY_CRASH_ENVELOPE_HEADER_SIZE 1024 // Envelope headers
#define SENTRY_CRASH_ITEM_HEADER_SIZE 256 // Item headers (event, minidump)
#define SENTRY_CRASH_READ_BUFFER_SIZE 8192 // General read buffer

// String formatting buffer sizes
#define SENTRY_CRASH_TIMESTAMP_SIZE 32 // Timestamp strings

#define SENTRY_WER_REPORT_ID_SIZE 40 // GUID, braces, and null terminator

// Memory and stack size limits
#define SENTRY_CRASH_MAX_STACK_CAPTURE                                         \
    (512 * 1024) // 512KB default stack capture
#define SENTRY_CRASH_MAX_STACK_SIZE (1024 * 1024) // 1MB max stack size
#define SENTRY_CRASH_MAX_REGION_SIZE                                           \
    (64 * 1024 * 1024) // 64MB max memory region

// Detect sanitizer builds (ASAN/TSAN) which are much slower
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#    define SENTRY_SANITIZER_BUILD 1
#elif defined(__has_feature)
#    if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#        define SENTRY_SANITIZER_BUILD 1
#    endif
#endif

// Timeout values for IPC and crash handling (in milliseconds)
// Increased timeout for sanitizer builds which are much slower
#if defined(SENTRY_SANITIZER_BUILD)
#    define SENTRY_CRASH_DAEMON_READY_TIMEOUT_MS 30000 // 30s for TSAN/ASAN
#    define SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS 30000 // 30s for TSAN/ASAN
#else
#    define SENTRY_CRASH_DAEMON_READY_TIMEOUT_MS 10000 // 10s for daemon startup
#    define SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS                               \
        10000 // 10s max wait for daemon
#endif
#define SENTRY_CRASH_DAEMON_WAIT_TIMEOUT_MS                                    \
    5000 // 5 seconds between daemon health checks
#define SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS                                  \
    100 // 100ms poll interval in exception handler

// sentry-crash failure exit code, above the errno values that the forked
// child exits with when exec fails
#define SENTRY_CRASH_DAEMON_EXIT_FAILURE 255

// Compatibility macros for arm64e (PAC - Pointer Authentication Codes).
// On arm64e, __darwin_arm_thread_state64 uses opaque members for pointer
// registers (__fp, __lr, __sp, __pc) and requires accessor macros.
// These wrappers use Apple's macros when available, falling back to direct
// member access on plain arm64.
// Note: only GET macros are provided. For copying full register state between
// mcontext structs, use struct assignment which preserves raw PAC-signed
// values.
#if defined(SENTRY_PLATFORM_MACOS) && defined(__aarch64__)
#    if defined(__DARWIN_OPAQUE_ARM_THREAD_STATE64)
#        define SENTRY__ARM64_GET_FP(ss) __darwin_arm_thread_state64_get_fp(ss)
#        define SENTRY__ARM64_GET_LR(ss) __darwin_arm_thread_state64_get_lr(ss)
#        define SENTRY__ARM64_GET_SP(ss) __darwin_arm_thread_state64_get_sp(ss)
#        define SENTRY__ARM64_GET_PC(ss) __darwin_arm_thread_state64_get_pc(ss)
#    else
#        define SENTRY__ARM64_GET_FP(ss) ((ss).__fp)
#        define SENTRY__ARM64_GET_LR(ss) ((ss).__lr)
#        define SENTRY__ARM64_GET_SP(ss) ((ss).__sp)
#        define SENTRY__ARM64_GET_PC(ss) ((ss).__pc)
#    endif
#endif

/**
 * Strips pointer authentication bits from an address on arm64.
 */
static inline uint64_t
sentry__strip_pac(uint64_t addr)
{
#if defined(SENTRY_PLATFORM_MACOS) && defined(__aarch64__)
    return addr & 0x00007FFFFFFFFFFFULL;
#elif (defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID))     \
    && defined(__aarch64__)
    // xpaclri strips PAC bits from x30 and is a NOP without PAC
    register uint64_t x30 __asm__("x30") = addr;
    __asm__("hint #7" : "+r"(x30));
    return x30;
#else
    return addr;
#endif
}

/**
 * Crash state machine for atomic coordination between app and daemon
 */
typedef enum {
    SENTRY_CRASH_STATE_READY = 0,
    SENTRY_CRASH_STATE_CRASHING = 1, // preparing crash context
    SENTRY_CRASH_STATE_CRASHED = 2, // crash context ready
    SENTRY_CRASH_STATE_PROCESSING = 3, // out-of-process capture
    SENTRY_CRASH_STATE_PROCESSED = 4, // app may exit for WER
    SENTRY_CRASH_STATE_CAPTURED = 5, // crash data saved, app may exit
    SENTRY_CRASH_STATE_DONE = 6 // daemon finished
} sentry_crash_state_t;

/**
 * Module info for minidump (captured in signal handler)
 */
typedef struct {
    uint64_t base_address;
    uint64_t size;
    char name[SENTRY_CRASH_MAX_PATH];
    uint8_t uuid[16]; // Module UUID for symbolication
    uint32_t pdb_age; // PDB age (Windows PE only, appended to debug_id)
#if defined(SENTRY_PLATFORM_WINDOWS)
    char pdb_name[SENTRY_CRASH_MAX_PATH]; // PDB filename (Windows PE only)
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    uint64_t elf_offset; // File offset of the ELF image (non-zero in an APK)
#endif
} sentry_module_info_t;

#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)

/**
 * Linux/Android thread context
 */
typedef struct {
    pid_t tid;
    char
        name[16]; // Thread name from /proc/[pid]/task/[tid]/comm (max 16 chars)
    ucontext_t context;
} sentry_thread_context_linux_t;

/**
 * Linux/Android specific crash context
 */
typedef struct {
    int signum;
    siginfo_t siginfo;
    ucontext_t context;

    // Additional thread contexts (for multi-thread dumps)
    size_t num_threads;
    sentry_thread_context_linux_t threads[SENTRY_CRASH_MAX_THREADS];
} sentry_crash_platform_linux_t;

#elif defined(SENTRY_PLATFORM_MACOS)

#    include <mach/mach.h>

/**
 * macOS thread context
 */
typedef struct {
    thread_t thread; // Mach thread port (only valid in crashed process)
    uint64_t tid; // Thread ID (portable across processes)
    _STRUCT_MCONTEXT state;
    char stack_path[SENTRY_CRASH_MAX_PATH]; // Path to saved stack memory file
    uint64_t stack_size; // Size of captured stack
    char name[64]; // Thread name from pthread_setname_np
} sentry_thread_context_darwin_t;

/**
 * macOS specific crash context
 */
typedef struct {
    int signum;
    siginfo_t siginfo;
    // Store mcontext directly (ucontext_t.uc_mcontext is just a pointer)
    _STRUCT_MCONTEXT mcontext;

    // Mach thread state
    thread_t mach_thread;

    // Additional thread contexts
    size_t num_threads;
    sentry_thread_context_darwin_t threads[SENTRY_CRASH_MAX_THREADS];
} sentry_crash_platform_darwin_t;

#elif defined(SENTRY_PLATFORM_WINDOWS)

// Disable warning C4324: structure was padded due to alignment specifier
// The Windows CONTEXT structure has alignment requirements (especially on
// ARM64) that cause padding in our wrapper structs. This is expected and
// harmless.
#    ifdef _MSC_VER
#        pragma warning(push)
#        pragma warning(disable : 4324)
#    endif

/**
 * Windows thread context
 */
typedef struct {
    DWORD thread_id;
    char name[64];
    CONTEXT context;
} sentry_thread_context_windows_t;

/**
 * Windows specific crash context
 */
typedef struct {
    DWORD exception_code;
    EXCEPTION_RECORD exception_record;
    CONTEXT context;

    // Original exception pointers in crashed process's address space
    // (needed for out-of-process minidump writing with ClientPointers=TRUE)
    EXCEPTION_POINTERS *exception_pointers;

    // Additional thread contexts
    DWORD num_threads;
    sentry_thread_context_windows_t threads[SENTRY_CRASH_MAX_THREADS];

    bool wer_enabled;
    bool wer_integration;
    volatile long wer_done;
    char wer_report_id[SENTRY_WER_REPORT_ID_SIZE];

    // Most recent stowed exception, captured by the WER module
    HRESULT stowed_result;
    sentry_crash_capture_t stowed;
} sentry_crash_platform_windows_t;

typedef struct {
    DWORD version;
    DWORD app_pid;
    uint64_t app_tid;
} sentry_wer_registration_t;

#    ifdef _MSC_VER
#        pragma warning(pop)
#    endif

#    ifndef STATUS_STOWED_EXCEPTION
#        define STATUS_STOWED_EXCEPTION ((DWORD)0xC000027BL)
#    endif
#    define STOWED_EXCEPTION_V2_SIGNATURE 0x53453032 // 'SE02'
#    define STOWED_EXCEPTION_FORM_STACK_TRACE 1

// `STOWED_EXCEPTION_INFORMATION_V2` up to `StackTrace`:
// https://learn.microsoft.com/en-us/windows/win32/wer/stowed-exception-information-v2
typedef struct {
    struct {
        ULONG Size;
        ULONG Signature;
    } Header;
    HRESULT ResultCode;
    DWORD ExceptionForm : 2;
    DWORD ThreadId : 30;
    PVOID ExceptionAddress;
    ULONG StackTraceWordSize;
    ULONG StackTraceWords;
    PVOID StackTrace;
} STOWED_EXCEPTION_INFORMATION_V2_9600;

#endif

/**
 * Shared memory structure for crash communication.
 * This MUST be safe to write from signal handlers (no allocations, no locks).
 */
typedef struct {
    // Header with magic + version for validation
    uint32_t magic;
    uint32_t version;

    // Atomic state machine (accessed via sentry__atomic_* functions)
    volatile long state;
    volatile long sequence;

    // Process info
    pid_t crashed_pid;
    pid_t crashed_tid;

    // Configuration (set by app during init)
    sentry_minidump_mode_t minidump_mode;
#ifdef SENTRY_PLATFORM_WINDOWS
    int32_t minidump_flags;
#endif
    int crash_reporting_mode; // sentry_crash_reporting_mode_t
    int crash_upload_mode; // sentry_crash_upload_mode_t
    int thread_stackwalk_mode; // sentry_thread_stackwalk_mode_t
    uint32_t max_stack_capture_size;
    bool debug_enabled; // Debug logging enabled in parent process
    int logger_level; // sentry_level_t
    bool attach_screenshot; // Screenshot attachment enabled in parent process
    bool attach_session_replay; // Session replay attachment enabled in parent
                                // process
    uint32_t session_replay_duration; // Requested session replay duration in
                                      // ms
    int cache_keep; // sentry_cache_keep_t
    bool require_user_consent;
    bool has_on_crashed_last_run;
    bool enable_large_attachments;
    bool http_retry;
    uint64_t shutdown_timeout;
    uint64_t transfer_timeout;
    bool system_crash_reporter_enabled;
    uint32_t max_breadcrumbs;
    bool symbolize_stacktraces;

    // Set by sentry_handle_fatal_error before it raises SIGABRT.
    volatile long fatal_pending;
    int fatal_exit_code;
    char fatal_type[128];
    char fatal_value[1024];

    // Atomic user consent (sentry_user_consent_t), updated whenever user
    // consent changes so the daemon can honor it at crash time.
    volatile long user_consent;
    // Atomic offline mode (bool), updated whenever it changes, for the same
    // reason.
    volatile long offline_mode;

    // Platform-specific crash context
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    sentry_crash_platform_linux_t platform;
#elif defined(SENTRY_PLATFORM_MACOS)
    sentry_crash_platform_darwin_t platform;
#elif defined(SENTRY_PLATFORM_WINDOWS)
    sentry_crash_platform_windows_t platform;
#endif

    // Fault-context capture, callee-first; failed capture may contain the IP.
    // On Linux, libunwind captures using DWARF without frame pointers.
    // The daemon prefers captures over its own stack walk.
    sentry_crash_capture_t capture;
    bool event_discarded;

    // Sentry-specific metadata paths
    char database_path[SENTRY_CRASH_MAX_PATH]; // Shared across runs
    char run_path[SENTRY_CRASH_MAX_PATH]; // For current run
    char envelope_path[SENTRY_CRASH_MAX_PATH];
    char external_reporter_path[SENTRY_CRASH_MAX_PATH];
    char dsn[SENTRY_CRASH_MAX_PATH]; // Sentry DSN for uploading crashes

    // Transport configuration (passed from parent options to daemon)
    char ca_certs[SENTRY_CRASH_MAX_PATH]; // CA certificates file path for SSL
    char proxy[SENTRY_CRASH_MAX_PATH]; // HTTP proxy URL
    bool has_proxy; // Proxy was set, possibly to "" to disable it
    char user_agent[256]; // User-Agent header for HTTP requests

    // Minidump output path (filled by daemon)
    char minidump_path[SENTRY_CRASH_MAX_PATH];

    uint32_t module_count; // Guards modules[] (uninitialized)

    // === UNINITIALIZED MEMORY BEGIN ===

    // Module information (captured in signal handler from dyld)
    sentry_module_info_t modules[SENTRY_CRASH_MAX_MODULES];

    // NOTE: Any new members added here remain uninitialized by
    // sentry__crash_context_init().

} sentry_crash_context_t;

static inline void
sentry__crash_context_init(sentry_crash_context_t *ctx)
{
    if (!ctx) {
        return;
    }

    // Zero until the large modules[] array, and leave the rest uninitialized:
    // https://github.com/getsentry/sentry-native/issues/1852
    memset(ctx, 0, offsetof(sentry_crash_context_t, modules));

    ctx->magic = SENTRY_CRASH_MAGIC;
    ctx->version = SENTRY_CRASH_VERSION;
    sentry__atomic_store(&ctx->state, SENTRY_CRASH_STATE_READY);
    sentry__atomic_store(&ctx->sequence, 0);
}

/**
 * Returns how long the crashed app waits for the daemon. In
 * `SENTRY_CRASH_UPLOAD_MODE_SYNC`, the shutdown timeout for uploading the crash
 * comes on top of the crash handling deadline.
 */
static inline uint64_t
sentry__crash_handler_wait_timeout(const sentry_crash_context_t *ctx)
{
    uint64_t timeout = SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS;
    if (ctx->crash_upload_mode == SENTRY_CRASH_UPLOAD_MODE_ASYNC) {
        return timeout;
    }
    uint64_t shutdown_timeout = ctx->shutdown_timeout != UINT64_MAX
        ? ctx->shutdown_timeout
        : SENTRY_DEFAULT_SHUTDOWN_TIMEOUT;
    return shutdown_timeout <= UINT64_MAX - timeout ? timeout + shutdown_timeout
                                                    : UINT64_MAX;
}

// Shared memory size: calculated at compile-time based on actual struct size
// Add 8KB padding for safety and future additions
#define SENTRY_CRASH_SHM_SIZE (sizeof(sentry_crash_context_t) + (8 * 1024))

static inline sentry_value_t
sentry__crash_context_build_stacktrace(
    const sentry_crash_context_t *ctx, sentry_value_t registers)
{
    const sentry_crash_capture_t *capture = &ctx->capture;
    size_t count = capture->count;
    if (count == 0) {
        sentry_value_decref(registers);
        return sentry_value_new_null();
    }
    if (count > SENTRY_CRASH_MAX_BACKTRACE_FRAMES) {
        count = SENTRY_CRASH_MAX_BACKTRACE_FRAMES;
    }
    sentry_value_t stacktrace = sentry_value_new_object();
    sentry_value_t frames = sentry_value_new_list();
    // Sentry expects frames in reverse order (outermost caller first)
    for (size_t i = count; i > 0; i--) {
        sentry_value_t frame = sentry_value_new_object();
        sentry_value_set_by_key(frame, "instruction_addr",
            sentry__value_new_addr(capture->ips[i - 1]));
        // Trust describes the unwind source, not the emitted frame index.
        sentry_value_set_by_key(frame, "trust",
            sentry_value_new_string(i == 1   ? "context"
                    : capture->frame_pointer ? "fp"
                                             : "cfi"));
        sentry_value_append(frames, frame);
    }
    sentry_value_set_by_key(stacktrace, "frames", frames);
    sentry_value_set_by_key(stacktrace, "registers", registers);
#if defined(SENTRY_PLATFORM_MACOS)
    // the SDK's macOS unwinder already adjusts return addresses
    sentry_value_set_by_key(stacktrace, "instruction_addr_adjustment",
        sentry_value_new_string("none"));
#endif
    return stacktrace;
}

static inline sentry_value_t
sentry__crash_context_build_exception(const sentry_crash_context_t *ctx,
    const char *mechanism_type, bool handled, sentry_value_t stacktrace)
{
    // Build exception
#if defined(SENTRY_PLATFORM_UNIX)
    int signal_number = ctx->platform.signum;
    const char *signal_name = sentry__signal_to_string(signal_number);
#elif defined(SENTRY_PLATFORM_WINDOWS)
    // Exception code is used directly below as unsigned
    const char *signal_name = "EXCEPTION";
#else
#    error Unsupported platform
#endif

    // Avoid snprintf in signal handlers (not async-signal-safe)
    char value_buf[128] = "Fatal crash: ";
    size_t prefix_len = sizeof("Fatal crash: ") - 1;
    size_t len = MIN(strlen(signal_name), sizeof(value_buf) - prefix_len - 1);
    memcpy(value_buf + prefix_len, signal_name, len);
    value_buf[prefix_len + len] = '\0';
    // sentry_handle_fatal_error names the runtime's error instead
    const bool is_fatal_error
        = sentry__atomic_fetch((volatile long *)&ctx->fatal_pending);
    sentry_value_t exc = sentry_value_new_exception(
        is_fatal_error ? ctx->fatal_type : signal_name,
        is_fatal_error ? ctx->fatal_value : value_buf);

    // Add mechanism
    sentry_value_t mechanism = sentry_value_new_object();
    sentry_value_set_by_key(
        mechanism, "type", sentry_value_new_string(mechanism_type));
    // A runtime's fatal error names what went wrong; Sentry titles synthetic
    // exceptions after the crashing frame instead (here, the raise).
    sentry_value_set_by_key(
        mechanism, "synthetic", sentry_value_new_bool(!is_fatal_error));
    sentry_value_set_by_key(
        mechanism, "handled", sentry_value_new_bool(handled));
    // Add signal metadata
    sentry_value_t meta = sentry_value_new_object();
    sentry_value_t signal_info = sentry_value_new_object();
#if defined(SENTRY_PLATFORM_WINDOWS)
    // Windows exception codes are unsigned 32-bit values (e.g., 0xC0000005)
    // Use uint64 to preserve the unsigned value for the symbolicator
    sentry_value_set_by_key(signal_info, "number",
        sentry_value_new_uint64((uint64_t)ctx->platform.exception_code));
#else
    sentry_value_set_by_key(
        signal_info, "number", sentry_value_new_int32(signal_number));
#endif
    sentry_value_set_by_key(
        signal_info, "name", sentry_value_new_string(signal_name));
    sentry_value_set_by_key(meta, "signal", signal_info);
    sentry_value_set_by_key(mechanism, "meta", meta);
    sentry_value_set_by_key(exc, "mechanism", mechanism);
    // Add stacktrace to exception
    if (!sentry_value_is_null(stacktrace)) {
        sentry_value_set_by_key(exc, "stacktrace", stacktrace);
    }
    return exc;
}

#endif
