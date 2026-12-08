// Define _DARWIN_C_SOURCE for pthread_threadid_np on macOS
// Must be defined before including any system headers
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#    define _DARWIN_C_SOURCE
#endif

#include "sentry_crash_handler.h"

#include "sentry_alloc.h"
#include "sentry_core.h"
#include "sentry_crash_reserve.h"
#include "sentry_logger.h"
#include "sentry_os.h"
#include "sentry_sync.h"

#include <string.h>
#include <time.h>

#if defined(SENTRY_PLATFORM_UNIX)
#    include "sentry_unix_pageallocator.h"
#    include <errno.h>
#    include <fcntl.h>
#    include <limits.h>
#    include <pthread.h>
#    include <signal.h>
#    include <sys/stat.h>
#    include <sys/types.h>
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
#        include <sys/uio.h>
#    endif
#    if defined(SENTRY_PLATFORM_ANDROID)
#        include <sys/prctl.h>
#    endif
#    include <unistd.h>
#elif defined(SENTRY_PLATFORM_WINDOWS)
#    include <tlhelp32.h>
#    include <windows.h>
#    include <winnt.h>
#endif

static void (*g_crash_callback)(void) = NULL;

#if (defined(SENTRY_PLATFORM_WINDOWS)                                          \
    && !((defined(_MSC_VER) || defined(__clang__))                             \
        && (defined(_M_AMD64) || defined(_M_ARM64))))                          \
    || ((defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID))   \
        && !defined(__arm__))
static inline bool
capture_valid_ip(uint64_t ip)
{
    if (ip < 0x1000) {
        return false;
    }
#    if defined(__x86_64__) || defined(_M_AMD64)
    if (ip > 0x00007FFFFFFFFFFFULL) {
        return false;
    }
#    endif
    return true;
}
#endif

// signal_safe_memcpy and signal_safe_memzero are only used on Unix
// (for signal handler context copying)
#if defined(SENTRY_PLATFORM_UNIX)
/**
 * Signal-safe memory copy that bypasses TSAN/ASAN interception.
 * Uses volatile to prevent compiler optimization and sanitizer hooks.
 * This is critical for signal/exception handlers where intercepted memcpy is
 * not safe.
 */
static void
signal_safe_memcpy(void *dest, const void *src, size_t n)
{
    volatile unsigned char *d = (volatile unsigned char *)dest;
    const volatile unsigned char *s = (const volatile unsigned char *)src;
    for (size_t i = 0; i < n; i++) {
        d[i] = s[i];
    }
}

// signal_safe_memzero is only used on macOS (for thread state zeroing)
#    if defined(SENTRY_PLATFORM_MACOS)
/**
 * Signal-safe memory zero that bypasses TSAN/ASAN interception.
 */
static void
signal_safe_memzero(void *dest, size_t n)
{
    volatile unsigned char *d = (volatile unsigned char *)dest;
    for (size_t i = 0; i < n; i++) {
        d[i] = 0;
    }
}
#    endif // SENTRY_PLATFORM_MACOS

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
#        include <dirent.h>
#        include <stdlib.h>
#        include <sys/syscall.h>
#        ifdef SENTRY_WITH_UNWINDER_LIBUNWIND
#            define UNW_LOCAL_ONLY
#            include <libunwind.h>
#        endif
#    endif

#    if defined(SENTRY_PLATFORM_MACOS)
#        include <mach-o/dyld.h>
#        include <mach-o/loader.h>
#        include <mach/mach.h>
#        include <mach/mach_vm.h>
#    endif

// Signals to handle
static const int g_crash_signals[] = {
    SIGABRT,
    SIGBUS,
    SIGFPE,
    SIGILL,
    SIGSEGV,
    SIGSYS,
    SIGTRAP,
};
static const size_t g_crash_signal_count
    = sizeof(g_crash_signals) / sizeof(g_crash_signals[0]);

// Global state (signal-safe)
static sentry_crash_ipc_t *g_crash_ipc = NULL;
static sentry_handler_strategy_t g_handler_strategy
    = SENTRY_HANDLER_STRATEGY_DEFAULT;
static struct sigaction g_previous_handlers[16];
static stack_t g_signal_stack = { 0 };
static volatile long g_handlers_installed = 0;
static volatile long g_preloaded = 0;

static void
reset_signal_handlers(void)
{
    for (size_t i = 0; i < g_crash_signal_count; i++) {
        sigaction(g_crash_signals[i], &g_previous_handlers[i], NULL);
    }
}

static void
reraise_signal(int signum)
{
    signal(signum, SIG_DFL);
    raise(signum);
}

static bool
invoke_previous_signal_handler(int signum, siginfo_t *info, void *context)
{
    for (size_t i = 0; i < g_crash_signal_count; i++) {
        if (g_crash_signals[i] != signum) {
            continue;
        }

        struct sigaction *handler = &g_previous_handlers[i];
        if (handler->sa_handler == SIG_DFL) {
            return false;
        }
        if (handler->sa_handler == SIG_IGN) {
            return true;
        }

        if (handler->sa_flags & SA_SIGINFO) {
            handler->sa_sigaction(signum, info, context);
        } else {
            handler->sa_handler(signum);
        }

        return true;
    }
    return false;
}

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
static void crash_signal_handler(int signum, siginfo_t *info, void *context);

/**
 * Whether the previous handler handled a trap. Handlers that decline it reset
 * it to SIG_DFL, like debuggerd, or to their own predecessor, like Breakpad,
 * while debuggers resume a handled trap without changing the instruction or
 * stack pointer.
 */
static bool
is_trap_handled(void)
{
    for (size_t i = 0; i < g_crash_signal_count; i++) {
        if (g_crash_signals[i] == SIGTRAP) {
            const struct sigaction *previous = &g_previous_handlers[i];
            if (previous->sa_handler == SIG_DFL
                || previous->sa_handler == SIG_IGN) {
                return false;
            }
            break;
        }
    }
    struct sigaction current;
    return sigaction(SIGTRAP, NULL, &current) == 0
        && (current.sa_flags & SA_SIGINFO)
        && current.sa_sigaction == crash_signal_handler;
}
#    endif

/**
 * Get current thread ID (signal-safe)
 */
static pid_t
get_tid(void)
{
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    return (pid_t)syscall(SYS_gettid);
#    elif defined(SENTRY_PLATFORM_MACOS)
    // Use pthread_threadid_np for a unique thread ID that matches
    // what we store in the crash context. Note: mach_thread_self()
    // would leak a Mach port reference in signal handler context.
    uint64_t tid = 0;
    pthread_threadid_np(pthread_self(), &tid);
    return (pid_t)tid;
#    else
    return getpid();
#    endif
}

// safe_strxxx are only used on macOS (for stack path and module names)
#    if defined(SENTRY_PLATFORM_MACOS)
/**
 * Safe string length (signal-safe)
 */
static size_t
safe_strlen(const char *s)
{
    size_t len = 0;
    while (s && s[len] != '\0') {
        len++;
    }
    return len;
}

/**
 * Safe string copy (signal-safe)
 */
static void
safe_strncpy(char *dest, const char *src, size_t n)
{
    if (!dest || !src || n == 0) {
        return;
    }

    size_t i;
    for (i = 0; i < n - 1 && src[i] != '\0'; i++) {
        dest[i] = src[i];
    }
    dest[i] = '\0';
}

/**
 * Safe unsigned int to string (signal-safe)
 * Returns number of characters written (not including null terminator)
 */
static size_t
safe_uint_to_str(char *buf, size_t buf_size, unsigned int value)
{
    if (!buf || buf_size == 0) {
        return 0;
    }

    // Handle zero case
    if (value == 0) {
        if (buf_size >= 2) {
            buf[0] = '0';
            buf[1] = '\0';
            return 1;
        }
        buf[0] = '\0';
        return 0;
    }

    // Build string in reverse
    char tmp[16];
    size_t len = 0;
    while (value > 0 && len < sizeof(tmp)) {
        tmp[len++] = '0' + (value % 10);
        value /= 10;
    }

    // Check if we have enough space
    if (len >= buf_size) {
        buf[0] = '\0';
        return 0;
    }

    // Reverse into output buffer
    for (size_t i = 0; i < len; i++) {
        buf[i] = tmp[len - 1 - i];
    }
    buf[len] = '\0';
    return len;
}

/**
 * Build stack path signal-safely: "{run_path}/__sentry-stack{index}"
 * Returns total length or 0 on error/truncation
 */
static size_t
safe_build_stack_path(
    char *dest, size_t dest_size, const char *run_path, unsigned int index)
{
    if (!dest || dest_size == 0) {
        return 0;
    }

    // Copy run path
    size_t pos = 0;
    size_t run_len = safe_strlen(run_path);
    if (run_len >= dest_size) {
        dest[0] = '\0';
        return 0; // Would truncate
    }
    safe_strncpy(dest, run_path, dest_size);
    pos = run_len;

    // Append "/__sentry-stack"
    const char *suffix = "/__sentry-stack";
    size_t suffix_len = 15; // strlen("/__sentry-stack")
    if (pos + suffix_len >= dest_size) {
        dest[0] = '\0';
        return 0; // Would truncate
    }
    for (size_t i = 0; i < suffix_len; i++) {
        dest[pos++] = suffix[i];
    }

    // Append index number
    char num_buf[16];
    size_t num_len = safe_uint_to_str(num_buf, sizeof(num_buf), index);
    if (pos + num_len >= dest_size) {
        dest[0] = '\0';
        return 0; // Would truncate
    }
    for (size_t i = 0; i < num_len; i++) {
        dest[pos++] = num_buf[i];
    }

    dest[pos] = '\0';
    return pos;
}
#    endif

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
// libunwindstack uses C++ allocation; keep the handler's FP walk bounded
static void
capture_frame_pointer_stack(
    sentry_crash_capture_t *capture, const ucontext_t *uctx)
{
#        if defined(SYS_process_vm_readv) && !defined(__arm__)
    uintptr_t sp = sentry__ucontext_get_sp(uctx);
    uintptr_t fp = 0;
#            if defined(__x86_64__)
    fp = (uintptr_t)uctx->uc_mcontext.gregs[REG_RBP];
#            elif defined(__i386__)
    fp = (uintptr_t)uctx->uc_mcontext.gregs[REG_EBP];
#            elif defined(__aarch64__)
    fp = (uintptr_t)uctx->uc_mcontext.regs[29];
#            elif defined(__riscv) && __riscv_xlen == 64
    fp = (uintptr_t)uctx->uc_mcontext.__gregs[REG_S0];
#            endif
    capture->frame_pointer = true;
    while (fp && fp >= sp && fp - sp <= SENTRY_CRASH_MAX_STACK_CAPTURE
        && fp % sizeof(uintptr_t) == 0
        && capture->count < SENTRY_CRASH_MAX_BACKTRACE_FRAMES) {
        uintptr_t pair[2];
        struct iovec local = { pair, sizeof(pair) };
        uintptr_t record = fp;
#            if defined(__riscv) && __riscv_xlen == 64
        record -= sizeof(pair);
        if (record < sp) {
            break;
        }
#            endif
        struct iovec remote = { (void *)record, sizeof(pair) };
        if (syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0)
            != (ssize_t)sizeof(pair)) {
            break;
        }
        uintptr_t next = pair[0];
        uintptr_t ret = sentry__strip_pac(pair[1]);
        if (!ret) {
            break;
        }
        if (!capture_valid_ip(ret)
            || (next
                && (next <= fp || next < sp
                    || next - sp > SENTRY_CRASH_MAX_STACK_CAPTURE))) {
            break;
        }
        capture->ips[capture->count++] = (uint64_t)ret;
        if (!next) {
            break;
        }
        fp = next;
    }
#        else
    (void)capture;
    (void)uctx;
#        endif
}
#    endif

#    if defined(SENTRY_WITH_UNWINDER_LIBUNWIND)                                \
        || defined(SENTRY_WITH_UNWINDER_LIBUNWIND_MAC)
static void
capture_stack(sentry_crash_capture_t *capture, ucontext_t *uctx)
{
#        if defined(SENTRY_WITH_UNWINDER_LIBUNWIND)
    // the libunwind path stops at IP zero; recover callers via FP
    if (capture->ips[0] == 0) {
        capture_frame_pointer_stack(capture, uctx);
        return;
    }
#        endif
    sentry_ucontext_t context = { 0 };
    context.user_context = uctx;
    void *ips[SENTRY_CRASH_MAX_BACKTRACE_FRAMES];
    size_t count = sentry_unwind_stack_from_ucontext(
        &context, ips, SENTRY_CRASH_MAX_BACKTRACE_FRAMES);
#        if defined(SENTRY_WITH_UNWINDER_LIBUNWIND_MAC)
    capture->frame_pointer = true;
#        endif
    for (size_t i = capture->count; i < count; i++) {
        capture->ips[i] = (uint64_t)(uintptr_t)ips[i];
    }
    if (count > capture->count) {
        capture->count = (uint32_t)count;
    }
}
#    endif

/**
 * Signal handler (signal-safe)
 */
static void
crash_signal_handler(int signum, siginfo_t *info, void *context)
{
    if (g_crash_callback) {
        g_crash_callback();
    }
    ucontext_t *uctx = (ucontext_t *)context;
    bool chain_at_start
        = g_handler_strategy == SENTRY_HANDLER_STRATEGY_CHAIN_AT_START;

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    if (chain_at_start && signum != SIGABRT && uctx) {
        uintptr_t ip = sentry__ucontext_get_ip(uctx);
        uintptr_t sp = sentry__ucontext_get_sp(uctx);
        uintptr_t addr = (uintptr_t)info->si_addr;
        uintptr_t page = (uintptr_t)getpagesize();

        if (signum == SIGSEGV && addr >= sp - page && addr < sp + page) {
            // Capture stack overflows first, because the previous handler may
            // never return from them.
            chain_at_start = false;
        } else {
            invoke_previous_signal_handler(signum, info, context);

            // If the previous handler changed the instruction or stack
            // pointer, it converted the signal into a runtime-level exception
            // and transferred execution away from the faulting instruction. In
            // that case this was not a native crash for Sentry to capture.
            // Debuggers resume a handled SIGTRAP without changing either.
            if ((signum == SIGTRAP && is_trap_handled())
                || ip != sentry__ucontext_get_ip(uctx)
                || sp != sentry__ucontext_get_sp(uctx)) {
                return;
            }
        }
    }
#    endif

    sentry__enter_crash_handler();
    sentry_crash_ipc_t *ipc = g_crash_ipc;
    if (!uctx || !ipc || !ipc->shmem) {
        // No context or IPC available, forward to the previous handler
        // Re-enable previous signal handlers to prevent loops
        reset_signal_handlers();
        bool preloaded = sentry__atomic_fetch(&g_preloaded);
        if (preloaded) {
            // Consume the preload so that a later init reinstalls the handlers
            sentry__atomic_store(&g_handlers_installed, 0);
            sentry__atomic_store(&g_preloaded, 0);
        }
        bool handled = false;
        if (!chain_at_start) {
            handled = invoke_previous_signal_handler(signum, info, context);
        }
        sentry__exit_crash_handler();
        if (preloaded && handled) {
            // Resume wherever the previous handler left off
            return;
        }
        // The previous handler returned, fall back to default termination
        reraise_signal(signum);
        return;
    }

    // Only handle crash once - check if already processing
    static volatile long handling_crash = 0;
    if (!sentry__atomic_compare_swap(&handling_crash, 0, 1)) {
        // Already handling a crash, just exit immediately
        sentry__exit_crash_handler();
        _exit(1);
    }

    sentry__crash_reserve_release();

    sentry_crash_context_t *ctx = ipc->shmem;

#    if defined(SENTRY_PLATFORM_ANDROID)
    // Let the daemon ptrace and read this process. Non-debuggable apps are not
    // dumpable, and Yama requires a declared ptracer (EINVAL without Yama).
    // Not restored, since the process terminates after the crash.
    prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
    prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0);
#    endif

    // Fill crash context
    ctx->crashed_pid = getpid();
    ctx->crashed_tid = get_tid();
    ctx->capture.count = 0;
    ctx->capture.frame_pointer = false;
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    uintptr_t fault_ip = sentry__ucontext_get_ip(uctx);
#    elif defined(SENTRY_PLATFORM_MACOS) && defined(__x86_64__)
    uintptr_t fault_ip = uctx->uc_mcontext->__ss.__rip;
#    elif defined(SENTRY_PLATFORM_MACOS) && defined(__aarch64__)
    uintptr_t fault_ip
        = SENTRY__ARM64_GET_PC(uctx->uc_mcontext->__ss) & 0x00007FFFFFFFFFFFULL;
#    else
    uintptr_t fault_ip = 0;
#    endif
    ctx->capture.ips[ctx->capture.count++] = (uint64_t)fault_ip;

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    ctx->platform.signum = signum;
    // Use signal-safe memcpy to avoid TSAN-intercepted memcpy in signal handler
    signal_safe_memcpy(
        &ctx->platform.siginfo, info, sizeof(ctx->platform.siginfo));
    signal_safe_memcpy(
        &ctx->platform.context, uctx, sizeof(ctx->platform.context));

    // Store the crashing thread context
    // Note: We DON'T enumerate threads here using opendir/readdir because
    // they allocate memory (not signal-safe). The daemon's minidump writer
    // will enumerate threads out-of-process by calling enumerate_threads().
    ctx->platform.num_threads = 1;
    ctx->platform.threads[0].tid = ctx->crashed_tid;
    signal_safe_memcpy(&ctx->platform.threads[0].context, uctx,
        sizeof(ctx->platform.threads[0].context));

#    elif defined(SENTRY_PLATFORM_MACOS)
    ctx->platform.signum = signum;
    // Use signal-safe memcpy to avoid TSAN-intercepted memcpy in signal handler
    signal_safe_memcpy(
        &ctx->platform.siginfo, info, sizeof(ctx->platform.siginfo));
    // Copy mcontext data (ucontext_t.uc_mcontext is just a pointer)
    signal_safe_memcpy(&ctx->platform.mcontext, uctx->uc_mcontext,
        sizeof(ctx->platform.mcontext));
#    endif

    if (sentry__atomic_compare_swap(&ctx->state, SENTRY_CRASH_STATE_READY,
            SENTRY_CRASH_STATE_CRASHING)) {
        sentry__crash_ipc_notify(ipc);
    }

#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // Capture backtrace using libunwind (DWARF-based, works without frame
    // pointers). This runs in the signal handler, which is safe because
    // libunwind's core unwinding API (unw_init_local2, unw_step, unw_get_reg)
    // is async-signal-safe. The daemon will prefer this over FP-based walking.
#        ifdef SENTRY_WITH_UNWINDER_LIBUNWIND
    capture_stack(&ctx->capture, uctx);
#        else
    capture_frame_pointer_stack(&ctx->capture, uctx);
#        endif

#    elif defined(SENTRY_PLATFORM_MACOS)
#        if defined(SENTRY_WITH_UNWINDER_LIBUNWIND_MAC)
    capture_stack(&ctx->capture, uctx);
#        endif

    // Capture all threads (signal-safe on macOS)
    ctx->platform.num_threads = 0;
    task_t task = mach_task_self();
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t thread_count = 0;

    // Get the crashing thread port without incrementing the reference count.
    // mach_thread_self() would leak the port since mach_port_deallocate is
    // not async-signal-safe.
    thread_t crashing_thread = pthread_mach_thread_np(pthread_self());

    kern_return_t kr = task_threads(task, &threads, &thread_count);
    if (kr == KERN_SUCCESS) {
        // Limit to available space
        if (thread_count > SENTRY_CRASH_MAX_THREADS) {
            thread_count = SENTRY_CRASH_MAX_THREADS;
        }

        for (mach_msg_type_number_t i = 0; i < thread_count; i++) {
            ctx->platform.threads[i].thread = threads[i];

            // Get thread ID (portable across processes)
            thread_identifier_info_data_t identifier_info;
            mach_msg_type_number_t identifier_info_count
                = THREAD_IDENTIFIER_INFO_COUNT;
            if (thread_info(threads[i], THREAD_IDENTIFIER_INFO,
                    (thread_info_t)&identifier_info, &identifier_info_count)
                == KERN_SUCCESS) {
                ctx->platform.threads[i].tid = identifier_info.thread_id;
            } else {
                ctx->platform.threads[i].tid = 0;
            }

            // Get thread name from THREAD_EXTENDED_INFO
            ctx->platform.threads[i].name[0] = '\0';
            {
                thread_extended_info_data_t extended_info;
                mach_msg_type_number_t ext_count = THREAD_EXTENDED_INFO_COUNT;
                if (thread_info(threads[i], THREAD_EXTENDED_INFO,
                        (thread_info_t)&extended_info, &ext_count)
                    == KERN_SUCCESS) {
                    extended_info.pth_name[sizeof(extended_info.pth_name) - 1]
                        = '\0';
                    signal_safe_memcpy(ctx->platform.threads[i].name,
                        extended_info.pth_name,
                        sizeof(ctx->platform.threads[i].name));
                    ctx->platform.threads[i]
                        .name[sizeof(ctx->platform.threads[i].name) - 1]
                        = '\0';
                }
            }

            // For the crashing thread, use the context from the signal handler
            // For other threads, use thread_get_state()
            bool is_crashing_thread = (threads[i] == crashing_thread);

            if (is_crashing_thread) {
                // Use register state from signal handler context
#        if defined(__x86_64__)
                ctx->platform.threads[i].state.__ss.__rax
                    = uctx->uc_mcontext->__ss.__rax;
                ctx->platform.threads[i].state.__ss.__rbx
                    = uctx->uc_mcontext->__ss.__rbx;
                ctx->platform.threads[i].state.__ss.__rcx
                    = uctx->uc_mcontext->__ss.__rcx;
                ctx->platform.threads[i].state.__ss.__rdx
                    = uctx->uc_mcontext->__ss.__rdx;
                ctx->platform.threads[i].state.__ss.__rdi
                    = uctx->uc_mcontext->__ss.__rdi;
                ctx->platform.threads[i].state.__ss.__rsi
                    = uctx->uc_mcontext->__ss.__rsi;
                ctx->platform.threads[i].state.__ss.__rbp
                    = uctx->uc_mcontext->__ss.__rbp;
                ctx->platform.threads[i].state.__ss.__rsp
                    = uctx->uc_mcontext->__ss.__rsp;
                ctx->platform.threads[i].state.__ss.__r8
                    = uctx->uc_mcontext->__ss.__r8;
                ctx->platform.threads[i].state.__ss.__r9
                    = uctx->uc_mcontext->__ss.__r9;
                ctx->platform.threads[i].state.__ss.__r10
                    = uctx->uc_mcontext->__ss.__r10;
                ctx->platform.threads[i].state.__ss.__r11
                    = uctx->uc_mcontext->__ss.__r11;
                ctx->platform.threads[i].state.__ss.__r12
                    = uctx->uc_mcontext->__ss.__r12;
                ctx->platform.threads[i].state.__ss.__r13
                    = uctx->uc_mcontext->__ss.__r13;
                ctx->platform.threads[i].state.__ss.__r14
                    = uctx->uc_mcontext->__ss.__r14;
                ctx->platform.threads[i].state.__ss.__r15
                    = uctx->uc_mcontext->__ss.__r15;
                ctx->platform.threads[i].state.__ss.__rip
                    = uctx->uc_mcontext->__ss.__rip;
                ctx->platform.threads[i].state.__ss.__rflags
                    = uctx->uc_mcontext->__ss.__rflags;
                ctx->platform.threads[i].state.__ss.__cs
                    = uctx->uc_mcontext->__ss.__cs;
                ctx->platform.threads[i].state.__ss.__fs
                    = uctx->uc_mcontext->__ss.__fs;
                ctx->platform.threads[i].state.__ss.__gs
                    = uctx->uc_mcontext->__ss.__gs;
#        elif defined(__aarch64__)
                // Copy entire thread state struct. This preserves raw
                // register values including PAC-signed pointers on arm64e.
                ctx->platform.threads[i].state.__ss = uctx->uc_mcontext->__ss;
#        endif
            } else {
                // Capture thread state from thread_get_state for other threads
                // Note: thread_get_state writes to thread_state_t, which is
                // __ss (not the full mcontext), so we must pass &state.__ss.
                // Use the explicit 64-bit flavor; MACHINE_THREAD_STATE is the
                // unified flavor whose 8-byte header would shift every
                // register.
#        if defined(__aarch64__)
                const thread_state_flavor_t state_flavor = ARM_THREAD_STATE64;
                mach_msg_type_number_t state_count = ARM_THREAD_STATE64_COUNT;
#        elif defined(__x86_64__)
                const thread_state_flavor_t state_flavor = x86_THREAD_STATE64;
                mach_msg_type_number_t state_count = x86_THREAD_STATE64_COUNT;
#        else
                const thread_state_flavor_t state_flavor = MACHINE_THREAD_STATE;
                mach_msg_type_number_t state_count = MACHINE_THREAD_STATE_COUNT;
#        endif
                kern_return_t state_kr
                    = thread_get_state(threads[i], state_flavor,
                        (thread_state_t)&ctx->platform.threads[i].state.__ss,
                        &state_count);
                if (state_kr != KERN_SUCCESS) {
                    // Failed to get state, but continue with other threads
                    signal_safe_memzero(&ctx->platform.threads[i].state,
                        sizeof(ctx->platform.threads[i].state));
                    ctx->platform.threads[i].stack_path[0] = '\0';
                    ctx->platform.threads[i].stack_size = 0;
                    continue;
                }
            }

            // Capture stack memory for this thread. In single-thread
            // stackwalk mode the daemon never walks the other threads, so
            // their stack copies would go unused.
            if (!is_crashing_thread
                && ctx->thread_stackwalk_mode
                    == SENTRY_THREAD_STACKWALK_MODE_SINGLE) {
                ctx->platform.threads[i].stack_path[0] = '\0';
                ctx->platform.threads[i].stack_size = 0;
                continue;
            }

            uint64_t sp;
#        if defined(__x86_64__)
            sp = ctx->platform.threads[i].state.__ss.__rsp;
#        elif defined(__aarch64__)
            sp = SENTRY__ARM64_GET_SP(ctx->platform.threads[i].state.__ss);
#        else
            sp = 0;
#        endif

            if (sp > 0) {
                // Query stack bounds using vm_region (signal-safe)
                mach_vm_address_t address = sp;
                mach_vm_size_t region_size = 0;
                vm_region_basic_info_data_64_t info;
                mach_msg_type_number_t info_count
                    = VM_REGION_BASIC_INFO_COUNT_64;
                mach_port_t object_name;

                kern_return_t kr = mach_vm_region(task, &address, &region_size,
                    VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info,
                    &info_count, &object_name);

                size_t actual_stack_size = 0;
                if (kr == KERN_SUCCESS) {
                    // Stack region found - capture from SP to end of region
                    uint64_t region_end = address + region_size;
                    if (sp >= address && sp < region_end) {
                        actual_stack_size = region_end - sp;
                    }
                }

                // Fallback: if vm_region failed or returned unreasonable size,
                // use a safe maximum (512KB is typical stack size)
                if (actual_stack_size == 0
                    || actual_stack_size > SENTRY_CRASH_MAX_STACK_CAPTURE) {
                    actual_stack_size = SENTRY_CRASH_MAX_STACK_CAPTURE;
                }

                if (actual_stack_size > 0) {
                    // Create stack file path in run directory
                    // (signal-safe)
                    char stack_path[SENTRY_CRASH_MAX_PATH];
                    size_t len = safe_build_stack_path(
                        stack_path, sizeof(stack_path), ctx->run_path, i);

                    // Check for failure/truncation
                    if (len == 0) {
                        continue; // Skip this thread if path too long
                    }

                    // Open and write stack memory (signal-safe)
                    int stack_fd
                        = open(stack_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
                    if (stack_fd >= 0) {
                        // Write stack memory from SP upwards
                        ssize_t written
                            = write(stack_fd, (void *)sp, actual_stack_size);
                        close(stack_fd);

                        if (written > 0) {
                            // Successfully saved stack (even if partial)
                            safe_strncpy(ctx->platform.threads[i].stack_path,
                                stack_path,
                                sizeof(ctx->platform.threads[i].stack_path));
                            ctx->platform.threads[i].stack_size
                                = (size_t)written;
                        } else {
                            ctx->platform.threads[i].stack_path[0] = '\0';
                            ctx->platform.threads[i].stack_size = 0;
                        }
                    } else {
                        ctx->platform.threads[i].stack_path[0] = '\0';
                        ctx->platform.threads[i].stack_size = 0;
                    }
                } else {
                    ctx->platform.threads[i].stack_path[0] = '\0';
                    ctx->platform.threads[i].stack_size = 0;
                }
            } else {
                ctx->platform.threads[i].stack_path[0] = '\0';
                ctx->platform.threads[i].stack_size = 0;
            }
        }
        ctx->platform.num_threads = thread_count;

        // Don't deallocate threads array here - will be done by daemon
        // The thread ports remain valid across processes
    } else {
        // task_threads failed - this might happen from signal handler
        // Fall back to just capturing the crashing thread
        ctx->platform.num_threads = 0;
    }

    // Capture module information from dyld (signal-safe on macOS)
    ctx->module_count = 0;
    uint32_t image_count = _dyld_image_count();
    if (image_count > SENTRY_CRASH_MAX_MODULES) {
        image_count = SENTRY_CRASH_MAX_MODULES;
    }

    for (uint32_t i = 0;
        i < image_count && ctx->module_count < SENTRY_CRASH_MAX_MODULES; i++) {
        const struct mach_header *header = _dyld_get_image_header(i);
        const char *name = _dyld_get_image_name(i);
        intptr_t slide = _dyld_get_image_vmaddr_slide(i);

        if (!header || !name) {
            continue;
        }

        sentry_module_info_t *module = &ctx->modules[ctx->module_count++];
        // _dyld_get_image_header() returns the actual loaded address (slide
        // already applied) We use the header address directly as the base
        // address for symbolication
        (void)
            slide; // Slide is informational only - not needed for base_address
        module->base_address = (uint64_t)header;

        // Calculate module size and extract UUID (signal-safe)
        uint64_t size = 0;
        signal_safe_memzero(module->uuid, sizeof(module->uuid));
        module->pdb_age = 0; // Not used on macOS, only for Windows PE modules

        if (header->magic == MH_MAGIC_64 || header->magic == MH_CIGAM_64) {
            const struct mach_header_64 *header64
                = (const struct mach_header_64 *)header;
            const uint8_t *cmds = (const uint8_t *)(header64 + 1);
            bool has_size = false;
            bool has_uuid = false;

            for (uint32_t j = 0;
                j < header64->ncmds && j < 256 && (!has_size || !has_uuid);
                j++) {
                const struct load_command *cmd
                    = (const struct load_command *)cmds;

                if (cmd->cmd == LC_SEGMENT_64) {
                    const struct segment_command_64 *seg
                        = (const struct segment_command_64 *)cmd;
                    // image_size on macOS is the __TEXT segment's vmsize:
                    // https://github.com/getsentry/sentry-native/blob/82dec4b8518de32586c4a761a3a9df4aed9d7b8d/src/modulefinder/sentry_modulefinder_apple.c#L65-L69
                    if (memcmp(seg->segname, "__TEXT", 7) == 0) {
                        size = seg->vmsize;
                        has_size = true;
                    }
                } else if (cmd->cmd == LC_UUID) {
                    // Extract UUID for symbolication
                    const struct uuid_command *uuid_cmd
                        = (const struct uuid_command *)cmd;
                    signal_safe_memcpy(module->uuid, uuid_cmd->uuid, 16);
                    has_uuid = true;
                }

                cmds += cmd->cmdsize;
                if (cmd->cmdsize == 0)
                    break; // Prevent infinite loop
            }
        }
        module->size = size;

        // Copy module name (signal-safe)
        safe_strncpy(module->name, name, sizeof(module->name));
    }

    // Save module header pages to a single file for the daemon.
    // The first 4096 bytes of each module contain the Mach-O header and load
    // commands. System dylibs in the shared cache can't be read from disk,
    // but we can read them from this process's address space.
    // File format: module[0] header (4096 bytes) || module[1] header || ...
    {
        char hdr_path[SENTRY_CRASH_MAX_PATH];
        size_t pos = safe_strlen(ctx->run_path);
        if (pos + 22 < sizeof(hdr_path)) { // "/__sentry-modheaders\0"
            safe_strncpy(hdr_path, ctx->run_path, sizeof(hdr_path));
            const char *suffix = "/__sentry-modheaders";
            for (size_t si = 0; suffix[si] != '\0'; si++) {
                hdr_path[pos++] = suffix[si];
            }
            hdr_path[pos] = '\0';

            int hdr_fd = open(hdr_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (hdr_fd >= 0) {
                // Zero page used as fallback when write fails, ensuring
                // each module's slot stays aligned at 4096-byte boundaries.
                static const char zero_page[4096] = { 0 };
                for (uint32_t mi = 0; mi < ctx->module_count; mi++) {
                    const void *base = (const void *)(uintptr_t)ctx->modules[mi]
                                           .base_address;
                    ssize_t written = write(hdr_fd, base, 4096);
                    if (written < 0) {
                        // Write failed (EFAULT etc.) - write zeros to
                        // maintain alignment for subsequent modules.
                        write(hdr_fd, zero_page, 4096);
                    } else if (written < 4096) {
                        // Short write - pad with zeros to maintain
                        // alignment.
                        write(hdr_fd, zero_page, (size_t)(4096 - written));
                    }
                }
                close(hdr_fd);
            }
        }
    }
#    endif

    // Enable signal-safe page allocator before calling exception handler
    // This allows malloc/free to work safely in signal handler context
#    ifdef SENTRY_PLATFORM_UNIX
    sentry__page_allocator_enable();
    (void)!sentry__enter_signal_handler();
#    endif

    // Call Sentry's exception handler to invoke on_crash/before_send hooks
    // Note: With page allocator enabled, this is now signal-safe
    sentry_ucontext_t sentry_uctx;
    sentry_uctx.signum = signum;
    sentry_uctx.siginfo = info;
    sentry_uctx.user_context = uctx;
    sentry_handle_exception(&sentry_uctx);

    // Try to notify daemon
    if (sentry__atomic_compare_swap(&ctx->state, SENTRY_CRASH_STATE_CRASHING,
            SENTRY_CRASH_STATE_CRASHED)) {

        // Successfully claimed crash slot, notify daemon
        bool notified = sentry__crash_ipc_notify(ipc);

        // Wait for daemon to finish processing (keep process alive for
        // minidump), unless no daemon was there to notify
        bool processing_started = false;
        int elapsed_ms = 0;
        while (notified && elapsed_ms < SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS) {
            long state = sentry__atomic_fetch(&ctx->state);
            if (state == SENTRY_CRASH_STATE_PROCESSING && !processing_started) {
                // Daemon started processing (no logging - signal-safe)
                processing_started = true;
            } else if (state >= SENTRY_CRASH_STATE_CAPTURED) {
                // Daemon captured crash data (no logging - signal-safe)
                goto daemon_handling;
            }

            // Sleep using poll interval (signal-safe)
            struct timespec ts = { .tv_sec = 0,
                .tv_nsec = SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS * 1000000LL };
            nanosleep(&ts, NULL);
            elapsed_ms += SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS;
        }

        // Timeout (no logging - signal-safe)
    }

daemon_handling:
    // Re-raise signal to let system handle it
    SENTRY_DEBUG("Wait complete, allowing process to terminate");

    // Dump daemon log for debugging (uses stdio, safe after page allocator
    // enabled)
    if (ctx && ctx->debug_enabled && ctx->run_path[0] != '\0') {
        // Static to save signal stack space (guarded by handling_crash)
        static char log_path[SENTRY_CRASH_MAX_PATH];
        const char suffix[] = "/sentry-daemon.log";
        int len = 0;
        // Manually build path string (signal-safe)
        for (const char *p = ctx->run_path;
            *p && len < (int)(sizeof(log_path) - sizeof(suffix)); p++) {
            log_path[len++] = *p;
        }
        for (const char *p = suffix; *p && len < (int)sizeof(log_path) - 1;
            p++) {
            log_path[len++] = *p;
        }
        log_path[len] = '\0';

        // Try to open and dump log file
        int fd = open(log_path, O_RDONLY);
        if (fd >= 0) {
            // Use sizeof()-1 for string literals (signal-safe)
            ssize_t rv
                = write(STDERR_FILENO, "\n========== Daemon Log ==========\n",
                    sizeof("\n========== Daemon Log ==========\n") - 1);
            (void)rv; // Ignore write errors in signal handler

            char buf[1024];
            ssize_t n;
            while ((n = read(fd, buf, sizeof(buf))) > 0) {
                rv = write(STDERR_FILENO, buf, n);
                (void)rv;
            }

            rv = write(STDERR_FILENO, "================================\n\n",
                sizeof("================================\n\n") - 1);
            (void)rv;
            close(fd);
        }
    }

    // Re-enable previous signal handlers before re-raising to prevent loops
    sentry__exit_crash_handler();
    sentry__leave_signal_handler();
    reset_signal_handlers();

    if (!chain_at_start) {
        invoke_previous_signal_handler(signum, info, context);
    }

#    if defined(SENTRY_PLATFORM_MACOS)
    if (!ctx->system_crash_reporter_enabled) {
        // By convention, use the 128 + signal exit code without re-raising
        // and invoking the macOS system crash reporter
        _exit(128 + signum);
    }
#    endif

    // The previous handler returned, fall back to default termination
    reraise_signal(signum);
}

static int
set_crash_signal_handler(int signum, struct sigaction *previous)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = crash_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (g_crash_callback) {
        sa.sa_flags |= SA_NODEFER;
    }
#    if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // With CHAIN_AT_START, runtimes such as CoreCLR dispatch managed
    // exceptions on the current stack. SIGSEGV keeps the alternate stack to
    // handle stack overflows, and SIGABRT is captured first.
    if (g_handler_strategy == SENTRY_HANDLER_STRATEGY_CHAIN_AT_START
        && signum != SIGSEGV && signum != SIGABRT) {
        sa.sa_flags &= ~SA_ONSTACK;
    }
#    endif
    return sigaction(signum, &sa, previous);
}

static int
install_signal_handlers(sentry_crash_ipc_t *ipc, bool preload,
    sentry_handler_strategy_t strategy, void (*callback)(void))
{
    if (!preload && !ipc && !callback) {
        return -1;
    }

    if (sentry__atomic_fetch(&g_handlers_installed)) {
        if (!preload) {
            g_crash_ipc = ipc;
            g_handler_strategy = strategy;
            g_crash_callback = callback;
        }
        return 0;
    }

    g_crash_ipc = ipc;
    g_handler_strategy = strategy;
    g_crash_callback = callback;

    // Set up signal stack
    if (sentry__setup_sigaltstack(
            &g_signal_stack, SENTRY_CRASH_SIGNAL_STACK_SIZE, "init")
        < 0) {
        return -1;
    }

    // Install signal handlers
    size_t installed_count = 0;
    for (size_t i = 0; i < g_crash_signal_count; i++) {
        int sig = g_crash_signals[i];
        if (set_crash_signal_handler(sig, &g_previous_handlers[i]) < 0) {
            SENTRY_WARNF("failed to install handler for signal %d: %s", sig,
                strerror(errno));
            // Rollback all previously installed handlers
            for (size_t j = 0; j < installed_count; j++) {
                sigaction(g_crash_signals[j], &g_previous_handlers[j], NULL);
            }
            // Clean up signal stack
            sentry__teardown_sigaltstack(&g_signal_stack);
            return -1;
        }
        installed_count++;
    }

    g_crash_ipc = ipc;
    sentry__atomic_store(&g_handlers_installed, 1);
    if (preload) {
        sentry__atomic_store(&g_preloaded, 1);
    }

    // Prime libunwind's internal cache by performing a short unwind.
    // This forces dl_iterate_phdr to be called now (while safe) rather than
    // in the signal handler where it could deadlock if the crash occurs
    // during dlopen/dlclose.
#    if (defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID))   \
        && defined(SENTRY_WITH_UNWINDER_LIBUNWIND)
    {
        unw_context_t uc;
        unw_cursor_t cursor;
#        ifdef __GNUC__
#            pragma GCC diagnostic push
#            pragma GCC diagnostic ignored "-Wpedantic"
#        endif
        if (unw_getcontext(&uc) == 0) {
#        ifdef __GNUC__
#            pragma GCC diagnostic pop
#        endif
            if (unw_init_local(&cursor, &uc) == 0) {
                // Walk a few frames to ensure .eh_frame info is cached
                for (int i = 0; i < 5 && unw_step(&cursor) > 0; i++) {
                    // intentionally empty - just priming the cache
                }
            }
        }
        SENTRY_DEBUG("libunwind cache primed");
    }
#    endif

    SENTRY_DEBUG("crash handler initialized");
    return 0;
}

int
sentry__crash_handler_init(sentry_crash_ipc_t *ipc,
    sentry_handler_strategy_t strategy, void (*callback)(void))
{
    return install_signal_handlers(ipc, false, strategy, callback);
}

int
sentry__crash_handler_preload(void)
{
    return install_signal_handlers(
        NULL, true, SENTRY_HANDLER_STRATEGY_DEFAULT, NULL);
}

int
sentry__crash_handler_reinstall(void)
{
    if (!g_crash_ipc && !g_crash_callback) {
        return -1;
    }

    for (size_t i = 0; i < g_crash_signal_count; i++) {
        struct sigaction previous;
        int sig = g_crash_signals[i];
        if (set_crash_signal_handler(sig, &previous) < 0) {
            SENTRY_WARNF("failed to reinstall handler for signal %d: %s", sig,
                strerror(errno));
            return -1;
        }
        if (!(previous.sa_flags & SA_SIGINFO)
            || previous.sa_sigaction != crash_signal_handler) {
            g_previous_handlers[i] = previous;
        }
    }
    return 0;
}

void
sentry__crash_handler_shutdown(void)
{
    if (sentry__atomic_fetch(&g_preloaded)) {
        g_crash_ipc = NULL;
        g_crash_callback = NULL;
        SENTRY_DEBUG("crash handler deactivated, keeping preloaded handlers");
        return;
    }

    if (!sentry__atomic_fetch(&g_handlers_installed)) {
        return;
    }

    // Restore previous signal handlers
    reset_signal_handlers();

    // Clean up signal stack
    sentry__teardown_sigaltstack(&g_signal_stack);

    g_crash_ipc = NULL;
    g_crash_callback = NULL;
    sentry__atomic_store(&g_handlers_installed, 0);
    sentry__atomic_store(&g_preloaded, 0);

    SENTRY_DEBUG("crash handler shutdown");
}

#elif defined(SENTRY_PLATFORM_WINDOWS)

// Global state for Windows exception handling
static sentry_crash_ipc_t *g_crash_ipc = NULL;
static LPTOP_LEVEL_EXCEPTION_FILTER g_previous_filter = NULL;

static LONG WINAPI crash_exception_filter(EXCEPTION_POINTERS *exception_info);

static void
capture_windows_stack(sentry_crash_capture_t *capture, const CONTEXT *original)
{
    capture->count = 0;
    capture->frame_pointer = false;
#    if (defined(_MSC_VER) || defined(__clang__))                              \
        && (defined(_M_AMD64) || defined(_M_ARM64))
    sentry_ucontext_t uctx = { 0 };
    uctx.exception_ptrs.ContextRecord = (CONTEXT *)original;
    void *ips[SENTRY_CRASH_MAX_BACKTRACE_FRAMES];
    capture->count = (uint32_t)sentry_unwind_stack_from_ucontext(
        &uctx, ips, SENTRY_CRASH_MAX_BACKTRACE_FRAMES);
    for (size_t i = 0; i < capture->count; i++) {
        capture->ips[i] = (uint64_t)(uintptr_t)ips[i];
    }
#    elif defined(_M_AMD64) || defined(_M_IX86) || defined(_M_ARM64)
#        if defined(_M_AMD64)
    uintptr_t ip = original->Rip;
    uintptr_t fp = original->Rbp;
    uintptr_t sp = original->Rsp;
#        elif defined(_M_IX86)
    uintptr_t ip = original->Eip;
    uintptr_t fp = original->Ebp;
    uintptr_t sp = original->Esp;
#        else
    uintptr_t ip = original->Pc;
    uintptr_t fp = original->Fp;
    uintptr_t sp = original->Sp;
#        endif
    capture->ips[capture->count++] = ip;
    capture->frame_pointer = true;
    while (fp && fp >= sp && fp - sp <= SENTRY_CRASH_MAX_STACK_CAPTURE
        && fp % sizeof(uintptr_t) == 0
        && capture->count < SENTRY_CRASH_MAX_BACKTRACE_FRAMES) {
        uintptr_t pair[2];
        SIZE_T read = 0;
        if (!ReadProcessMemory(
                GetCurrentProcess(), (void *)fp, pair, sizeof(pair), &read)
            || read != sizeof(pair)) {
            break;
        }
        if (!pair[1]) {
            break;
        }
        if (!capture_valid_ip(pair[1])
            || (pair[0]
                && (pair[0] <= fp || pair[0] < sp
                    || pair[0] - sp > SENTRY_CRASH_MAX_STACK_CAPTURE))) {
            break;
        }
        capture->ips[capture->count++] = pair[1];
        if (!pair[0]) {
            break;
        }
        fp = pair[0];
    }
#    elif defined(_M_ARM)
    capture->ips[capture->count++] = original->Pc;
#    else
    (void)original;
#    endif
}

static void
crash_sigabrt_handler(EXCEPTION_POINTERS *exception_pointers)
{
    crash_exception_filter(exception_pointers);
}

/**
 * Windows exception filter (crash handler)
 */
static LONG WINAPI
crash_exception_filter(EXCEPTION_POINTERS *exception_info)
{
    if (g_crash_callback) {
        DWORD code = exception_info->ExceptionRecord->ExceptionCode;
        if (code == EXCEPTION_BREAKPOINT || code == EXCEPTION_SINGLE_STEP) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        g_crash_callback();
        SetUnhandledExceptionFilter(g_previous_filter);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // Legacy CoreCLR (.NET 8.0 and earlier): call CoreCLR's filter first for
    // CLR exceptions, so it raises AppDomain.UnhandledException before the
    // capture
    if (exception_info->ExceptionRecord->ExceptionCode == 0xE0434352
        && g_previous_filter) {
        LONG result = g_previous_filter(exception_info);
        if (result != EXCEPTION_CONTINUE_SEARCH || !g_crash_ipc) {
            return result;
        }
    }

    sentry__enter_crash_handler();
    // Only handle crash once
    static volatile long handling_crash = 0;
    if (!sentry__atomic_compare_swap(&handling_crash, 0, 1)) {
        // Already handling a crash (no logging - exception filter context)
        sentry__exit_crash_handler();
        return EXCEPTION_CONTINUE_SEARCH;
    }

    sentry_crash_ipc_t *ipc = g_crash_ipc;
    if (!ipc || !ipc->shmem) {
        // No IPC or shared memory (no logging - exception filter context)
        sentry__exit_crash_handler();
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // the daemon may share the application's memory budget
    sentry__crash_reserve_release();

    sentry_crash_context_t *ctx = ipc->shmem;

    // Claim the crash before filling the context, which the WER module may
    // already have claimed for a fast-fail on another thread
    if (!sentry__atomic_compare_swap(&ctx->state, SENTRY_CRASH_STATE_READY,
            SENTRY_CRASH_STATE_CRASHING)) {
        sentry__exit_crash_handler();
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // Fill crash context
    ctx->crashed_pid = GetCurrentProcessId();
    ctx->crashed_tid = GetCurrentThreadId();

    // Store exception information
    ctx->platform.exception_code
        = exception_info->ExceptionRecord->ExceptionCode;
    ctx->platform.exception_record = *exception_info->ExceptionRecord;
    ctx->platform.context = *exception_info->ContextRecord;
    // Store original exception pointers for out-of-process minidump writing
    ctx->platform.exception_pointers = exception_info;

    // Store only the crashing thread's context
    // Note: We intentionally do NOT suspend other threads to capture their
    // contexts here. Suspending threads in an exception filter is dangerous:
    // - If a suspended thread holds the heap lock, we may deadlock on
    // allocation
    // - If a suspended thread holds the loader lock, any DLL call may deadlock
    // Instead, we rely on MiniDumpWriteDump (called by the daemon process)
    // which safely captures all thread contexts from outside the crashed
    // process using the debugger API with ClientPointers=TRUE.
    ctx->platform.num_threads = 1;
    ctx->platform.threads[0].thread_id = GetCurrentThreadId();
    ctx->platform.threads[0].context = *exception_info->ContextRecord;

    sentry__crash_ipc_notify(ipc);

    capture_windows_stack(&ctx->capture, exception_info->ContextRecord);

    // Call Sentry's exception handler
    sentry_ucontext_t sentry_uctx = { 0 };
    sentry_uctx.exception_ptrs = *exception_info;
    sentry_handle_exception(&sentry_uctx);

    bool swap_result = sentry__atomic_compare_swap(
        &ctx->state, SENTRY_CRASH_STATE_CRASHING, SENTRY_CRASH_STATE_CRASHED);

    if (swap_result) {
        // Successfully claimed crash slot, notify daemon
        sentry__crash_ipc_notify(ipc);

        // Wait for daemon to finish processing (keep process alive for
        // minidump)
        int elapsed_ms = 0;
        while (elapsed_ms < SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS) {
            long state = sentry__atomic_fetch(&ctx->state);
            if (state >= SENTRY_CRASH_STATE_PROCESSED) {
                // Daemon already processed crash data (no logging - exception
                // filter context)
                break;
            }
            Sleep(SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS);
            elapsed_ms += SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS;
        }

        // Timeout or completion (no logging - exception filter context)
    }

    // Continue to default handler (which will terminate the process)
    sentry__exit_crash_handler();
    return EXCEPTION_CONTINUE_SEARCH;
}

int
sentry__crash_handler_init(sentry_crash_ipc_t *ipc,
    sentry_handler_strategy_t strategy, void (*callback)(void))
{
    if (!ipc && !callback) {
        return -1;
    }
    (void)strategy;

    g_crash_ipc = ipc;
    g_crash_callback = callback;

    sentry__crash_handler_reinstall();

    SENTRY_DEBUG("crash handler initialized (Windows SEH)");
    return 0;
}

int
sentry__crash_handler_reinstall(void)
{
    if (!g_crash_ipc && !g_crash_callback) {
        return -1;
    }

    // Install exception filter
    LPTOP_LEVEL_EXCEPTION_FILTER previous
        = SetUnhandledExceptionFilter(crash_exception_filter);
    if (previous != crash_exception_filter) {
        g_previous_filter = previous;
    }
    sentry__win32_install_sigabrt_handler(crash_sigabrt_handler);
    return 0;
}

void
sentry__crash_handler_shutdown(void)
{
    // Restore previous exception filter (including NULL)
    if (g_crash_ipc || g_crash_callback) {
        SetUnhandledExceptionFilter(g_previous_filter);
        g_previous_filter = NULL;
    }

    sentry__win32_restore_sigabrt_handler();

    g_crash_ipc = NULL;
    g_crash_callback = NULL;

    SENTRY_DEBUG("crash handler shutdown");
}

#endif // SENTRY_PLATFORM_WINDOWS
