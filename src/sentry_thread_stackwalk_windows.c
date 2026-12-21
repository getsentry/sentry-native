#include "sentry_thread_stackwalk.h"

#include "sentry_boot.h"

#if defined(SENTRY_PLATFORM_WINDOWS)

#    include "sentry.h"
#    include "sentry_logger.h"

#    include <string.h>
#    include <windows.h>

#    if SENTRY_HAS_THREAD_LIST
#        include <tlhelp32.h>
#    endif

#    if SENTRY_STACKWALK_FROM_COPY
#        include "sentry_stack_copy.h"

#        ifdef __clang__
#            pragma clang diagnostic push
#            pragma clang diagnostic ignored "-Wlanguage-extension-token"
#        endif

// The innermost part of the stack that is copied for each walk. Deeper stacks
// lose their outermost frames.
#        define STACK_COPY_CAPACITY (512 * 1024)
// Zeros after each copy: `RtlVirtualUnwind` reads a little past the last frame
// it unwinds, and reading zeros there ends the walk without a fault.
#        define STACK_COPY_TAIL (64 * 1024)

// Reserved on the first walk and kept until `sentry__thread_stackwalk_release`:
// only the watchdog thread walks threads.
static char *g_stack_copy_buffer = NULL;

static char *
stack_copy_buffer(void)
{
    if (!g_stack_copy_buffer) {
        // The copy, its zero tail, and one more page left inaccessible, so an
        // unwinder reading past the tail faults (and stops) instead of reading
        // unrelated memory.
        SYSTEM_INFO info;
        GetSystemInfo(&info);
        char *buffer = VirtualAlloc(NULL,
            STACK_COPY_CAPACITY + STACK_COPY_TAIL + info.dwPageSize,
            MEM_RESERVE, PAGE_NOACCESS);
        if (!buffer) {
            return NULL;
        }
        if (!VirtualAlloc(buffer, STACK_COPY_CAPACITY + STACK_COPY_TAIL,
                MEM_COMMIT, PAGE_READWRITE)) {
            VirtualFree(buffer, 0, MEM_RELEASE);
            return NULL;
        }
        g_stack_copy_buffer = buffer;
    }
    return g_stack_copy_buffer;
}

static DWORD64 *
stack_pointer(CONTEXT *ctx)
{
#        if defined(_M_ARM64)
    return &ctx->Sp;
#        else
    return &ctx->Rsp;
#        endif
}

static DWORD64 *
instruction_pointer(CONTEXT *ctx)
{
#        if defined(_M_ARM64)
    return &ctx->Pc;
#        else
    return &ctx->Rip;
#        endif
}

// Points the registers that hold addresses in the copied range into the copy.
static void
translate_registers(CONTEXT *ctx, const sentry_stack_copy_t *copy)
{
#        if defined(_M_ARM64)
    // X0-X28 and Fp (X29), not Lr: it holds a code address.
    for (size_t i = 0; i < 30; i++) {
#            if defined(NONAMELESSUNION)
        DWORD64 *reg = &ctx->DUMMYUNIONNAME.X[i];
#            else
        DWORD64 *reg = &ctx->X[i];
#            endif
        *reg = sentry__stack_copy_translate(copy, (uintptr_t)*reg);
    }
#        else
    DWORD64 *regs[] = { &ctx->Rax, &ctx->Rcx, &ctx->Rdx, &ctx->Rbx, &ctx->Rbp,
        &ctx->Rsi, &ctx->Rdi, &ctx->R8, &ctx->R9, &ctx->R10, &ctx->R11,
        &ctx->R12, &ctx->R13, &ctx->R14, &ctx->R15 };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        *regs[i] = sentry__stack_copy_translate(copy, (uintptr_t)*regs[i]);
    }
#        endif
    DWORD64 *sp = stack_pointer(ctx);
    *sp = sentry__stack_copy_translate(copy, (uintptr_t)*sp);
}

// Unwinds the copied stack with the unwind tables, as
// `sentry__unwind_stack_dbghelp` does for a live context, and stops when the
// stack pointer leaves the copy. Frame addresses are raw return addresses.
static size_t
walk_copy(CONTEXT *walk, const sentry_stack_copy_t *copy, void **ips,
    size_t max_frames)
{
    DWORD64 *ip = instruction_pointer(walk);
    DWORD64 *sp = stack_pointer(walk);
    size_t size = 0;
    if (max_frames == 0 || !*ip) {
        return 0;
    }
    ips[size++] = (void *)(uintptr_t)*ip;
#        if defined(_MSC_VER)
#            pragma warning(push)
#            pragma warning(disable : 6320) // guards against corrupt frames
#        endif
    while (size < max_frames) {
        DWORD64 control_pc = *ip;
#        if defined(_M_ARM64)
        // Use the call instruction for the lookup, keeping frame PCs raw.
        if (walk->ContextFlags & CONTEXT_UNWOUND_TO_CALL) {
            control_pc -= 4;
        }
        const DWORD64 previous_ip = *ip;
#        endif
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION entry = NULL;
        __try {
            entry = RtlLookupFunctionEntry(control_pc, &image_base, NULL);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            break;
        }
        const DWORD64 previous_sp = *sp;
        if (entry) {
            PVOID handler_data = NULL;
            DWORD64 establisher = 0;
            __try {
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, control_pc,
                    entry, walk, &handler_data, &establisher, NULL);
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                break;
            }
        } else {
            // A leaf function without unwind info.
#        if defined(_M_ARM64)
            walk->Pc = walk->Lr;
            walk->ContextFlags |= CONTEXT_UNWOUND_TO_CALL;
#        else
            if (!sentry__stack_copy_contains(
                    copy, (uintptr_t)walk->Rsp, sizeof(DWORD64))) {
                break;
            }
            walk->Rip = *(const DWORD64 *)(uintptr_t)walk->Rsp;
            walk->Rsp += sizeof(DWORD64);
#        endif
        }
        // The frame's return address was read from the copy only if the new
        // stack pointer is still within it.
        if (!sentry__stack_copy_contains(copy, (uintptr_t)*sp, 0)) {
            break;
        }
        if (!*ip || *ip < 0x1000
#        if defined(_M_AMD64)
            || *ip > 0x00007FFFFFFFFFFFULL
#        endif
        ) {
            break;
        }
#        if defined(_M_ARM64)
        if (*sp < previous_sp || (*sp == previous_sp && *ip == previous_ip)) {
#        else
        if (*sp <= previous_sp) {
#        endif
            break;
        }
        ips[size++] = (void *)(uintptr_t)*ip;
    }
#        if defined(_MSC_VER)
#            pragma warning(pop)
#        endif
    return size;
}

#        ifdef __clang__
#            pragma clang diagnostic pop
#        endif
#    endif // SENTRY_STACKWALK_FROM_COPY

#    define THREAD_ACCESS                                                      \
        (THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION \
            | SYNCHRONIZE)

// The watched thread's handle, pinned until `sentry__thread_stackwalk_release`:
// while it is open, Windows cannot give the thread's id to a new thread. Other
// threads (all-threads reports) share a one-entry cache. Only the watchdog
// thread uses these.
static uint64_t g_pinned_tid = 0;
static HANDLE g_pinned_thread = NULL;
// The watched thread had exited before it could be pinned: its id may belong
// to a new thread by now, so it is never opened again.
static bool g_pinned_gone = false;
static uint64_t g_cached_tid = 0;
static HANDLE g_cached_thread = NULL;

static HANDLE
open_thread(uint64_t tid, bool *gone)
{
    const HANDLE thread = OpenThread(THREAD_ACCESS, FALSE, (DWORD)tid);
    // No thread has this id (any more).
    *gone = !thread && GetLastError() == ERROR_INVALID_PARAMETER;
    return thread;
}

// A handle to the thread, owned by the pin or the cache: do not close it.
static HANDLE
lookup_thread(uint64_t tid, bool *gone)
{
    *gone = false;
    if (g_pinned_tid == tid && (g_pinned_thread || g_pinned_gone)) {
        *gone = g_pinned_gone;
        return g_pinned_thread;
    }
    if (g_cached_thread && g_cached_tid == tid) {
        return g_cached_thread;
    }
    if (g_cached_thread) {
        CloseHandle(g_cached_thread);
        g_cached_thread = NULL;
    }
    g_cached_thread = open_thread(tid, gone);
    g_cached_tid = tid;
    return g_cached_thread;
}

void
sentry__thread_stackwalk_pin(uint64_t tid)
{
    if (g_pinned_tid == tid && (g_pinned_thread || g_pinned_gone)) {
        return;
    }
    if (g_pinned_thread) {
        CloseHandle(g_pinned_thread);
    }
    g_pinned_thread = open_thread(tid, &g_pinned_gone);
    g_pinned_tid = tid;
}

void
sentry__thread_stackwalk_release(void)
{
    if (g_pinned_thread) {
        CloseHandle(g_pinned_thread);
        g_pinned_thread = NULL;
    }
    g_pinned_tid = 0;
    g_pinned_gone = false;
    if (g_cached_thread) {
        CloseHandle(g_cached_thread);
        g_cached_thread = NULL;
    }
#    if SENTRY_STACKWALK_FROM_COPY
    if (g_stack_copy_buffer) {
        VirtualFree(g_stack_copy_buffer, 0, MEM_RELEASE);
        g_stack_copy_buffer = NULL;
    }
#    endif
}

sentry_thread_state_t
sentry__thread_state(uint64_t tid)
{
    bool gone = false;
    const HANDLE thread = lookup_thread(tid, &gone);
    if (!thread) {
        return gone ? SENTRY_THREAD_GONE : SENTRY_THREAD_RUNNABLE;
    }
    // A thread's handle is signaled once it has exited.
    return WaitForSingleObject(thread, 0) == WAIT_OBJECT_0
        ? SENTRY_THREAD_GONE
        : SENTRY_THREAD_RUNNABLE;
}

size_t
sentry__thread_stackwalk(
    uint64_t target_tid, void **ips, size_t max, uint64_t timeout_ms)
{
    (void)timeout_ms;
#    if SENTRY_STACKWALK_FROM_COPY
    char *buffer = stack_copy_buffer();
    if (!buffer) {
        return 0;
    }
#    endif
    bool gone = false;
    const HANDLE h = lookup_thread(target_tid, &gone);
    if (!h || WaitForSingleObject(h, 0) == WAIT_OBJECT_0) {
        return 0;
    }

    // While the thread is suspended, nothing here may allocate, lock or log:
    // the thread may hold those locks.
    size_t n = 0;
    DWORD context_error = 0;
    CONTEXT ctx;
    memset(&ctx, 0, sizeof(ctx));
#    if SENTRY_STACKWALK_FROM_COPY
    sentry_stack_copy_t copy;
    memset(&copy, 0, sizeof(copy));
    bool copied = false;
#    endif
    if (SuspendThread(h) != (DWORD)-1) {
        ctx.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(h, &ctx)) { // forces the suspend to complete
#    if SENTRY_STACKWALK_FROM_COPY
            // The committed stack above the stack pointer ends at the stack
            // base. `VirtualQuery` and `memcpy` take no user-space locks.
            // Only plain readable pages are copied: a fault here could not be
            // handled safely, and the stack pointer is in the guard page
            // while a function's prologue moves it there, before the first
            // write grows the stack. Touching that page from another thread
            // would also use up the guard the thread needs to grow.
            const uintptr_t sp = (uintptr_t)*stack_pointer(&ctx);
            MEMORY_BASIC_INFORMATION region;
            if (VirtualQuery((void *)sp, &region, sizeof(region))
                && region.State == MEM_COMMIT
                && !(region.Protect & (PAGE_GUARD | PAGE_NOACCESS))
                && (region.Protect
                    & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY
                        | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE
                        | PAGE_EXECUTE_WRITECOPY))) {
                copied = sentry__stack_copy(&copy, buffer, STACK_COPY_CAPACITY,
                    sp, (uintptr_t)region.BaseAddress + region.RegionSize);
            }
#    else
            EXCEPTION_RECORD er;
            memset(&er, 0, sizeof(er));
            EXCEPTION_POINTERS ep;
            ep.ExceptionRecord = &er;
            ep.ContextRecord = &ctx;
            sentry_ucontext_t s;
            memset(&s, 0, sizeof(s));
            s.exception_ptrs = ep;
            // NOTE: the shared dbghelp unwinder drives StackWalk64 with
            // GetCurrentThread() (the watchdog's pseudo-handle), not the
            // suspended target thread. The walk is CONTEXT-driven and reads
            // the target's stack from the shared process address space, so
            // the captured IPs are correct on x86 and ARM64EC, which walk in
            // place. x64 and ARM64 walk a copy instead.
            n = sentry_unwind_stack_from_ucontext(&s, ips, max);
#    endif // SENTRY_STACKWALK_FROM_COPY
        } else {
            context_error = GetLastError();
        }
        ResumeThread(h); // ALWAYS resume
    }
    if (context_error) {
        SENTRY_DEBUGF("app-hang: GetThreadContext failed: %lu", context_error);
    }
#    if SENTRY_STACKWALK_FROM_COPY
    if (copied) {
        // Earlier, deeper copies may have left frames past this one.
        memset(buffer + copy.size, 0, STACK_COPY_TAIL);
        sentry__stack_copy_rewrite(&copy);
        translate_registers(&ctx, &copy);
        n = walk_copy(&ctx, &copy, ips, max);
    }
#    endif
    return n;
}

#    if SENTRY_HAS_THREAD_LIST
/**
 * Retrieve the thread name via GetThreadDescription (Windows 10 1607+).
 */
static void
get_thread_name(DWORD tid, char *name, size_t name_size)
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

    name[0] = '\0';
    if (!get_thread_description) {
        return;
    }
    HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    if (!thread) {
        return;
    }
    PWSTR description = NULL;
    HRESULT hr = get_thread_description(thread, &description);
    if (SUCCEEDED(hr) && description && description[0] != L'\0') {
        if (!WideCharToMultiByte(CP_UTF8, 0, description, -1, name,
                (int)name_size, NULL, NULL)) {
            name[0] = '\0';
        }
    }
    LocalFree(description);
    CloseHandle(thread);
}

size_t
sentry__thread_list(sentry_thread_info_t *out, size_t max)
{
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }

    const DWORD pid = GetCurrentProcessId();
    size_t count = 0;
    THREADENTRY32 entry;
    entry.dwSize = sizeof(entry);
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != pid) {
                continue;
            }
            out[count].tid = entry.th32ThreadID;
            get_thread_name(
                entry.th32ThreadID, out[count].name, sizeof(out[count].name));
            count++;
        } while (count < max && Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return count;
}
#    endif // SENTRY_HAS_THREAD_LIST

#endif // SENTRY_PLATFORM_WINDOWS
