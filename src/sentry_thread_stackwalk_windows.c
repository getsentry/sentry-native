#include "sentry_thread_stackwalk.h"

#include "sentry_boot.h"

#if defined(SENTRY_PLATFORM_WINDOWS)

#    include "sentry.h"
#    include "sentry_logger.h"

#    include <string.h>
#    include <windows.h>
#    if SENTRY_STACKWALK_FROM_COPY && defined(_M_IX86)
#        include <dbghelp.h>
#    endif

#    if SENTRY_HAS_THREAD_LIST
#        include <tlhelp32.h>
#    endif

#    if SENTRY_STACKWALK_FROM_COPY
#        include "sentry_stack_copy.h"
#        if defined(_M_IX86)
#            include "sentry_windows_dbghelp.h"
#        endif

#        ifdef __clang__
#            pragma clang diagnostic push
#            pragma clang diagnostic ignored "-Wlanguage-extension-token"
#        endif

// The innermost part of the stack that is copied for each walk. Deeper stacks
// lose their outermost frames.
#        define STACK_COPY_CAPACITY (512 * 1024)
// Zeros after each copy: the unwinders read a little past the last frame they
// unwind, and reading zeros there ends the walk without a fault.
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

static uintptr_t
context_stack_pointer(const CONTEXT *ctx)
{
#        if defined(_M_ARM64)
    return (uintptr_t)ctx->Sp;
#        elif defined(_M_IX86)
    return (uintptr_t)ctx->Esp;
#        else
    return (uintptr_t)ctx->Rsp;
#        endif
}

#        if !defined(_M_IX86)
static DWORD64 *
stack_pointer(CONTEXT *ctx)
{
#            if defined(_M_ARM64)
    return &ctx->Sp;
#            else
    return &ctx->Rsp;
#            endif
}

static DWORD64 *
instruction_pointer(CONTEXT *ctx)
{
#            if defined(_M_ARM64)
    return &ctx->Pc;
#            else
    return &ctx->Rip;
#            endif
}
#        endif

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
#        elif defined(_M_ARM64EC)
    // ARM64EC overlays an ARM64 register view on the x64 context. Translate
    // every available ARM64 register, including those not visible as x64
    // registers, but not Lr or Pc since they hold code addresses.
    ARM64EC_NT_CONTEXT *ec = (ARM64EC_NT_CONTEXT *)ctx;
    DWORD64 *regs[] = { &ec->X0, &ec->X1, &ec->X2, &ec->X3, &ec->X4, &ec->X5,
        &ec->X6, &ec->X7, &ec->X8, &ec->X9, &ec->X10, &ec->X11, &ec->X12,
        &ec->X15, &ec->X19, &ec->X20, &ec->X21, &ec->X22, &ec->X25, &ec->X26,
        &ec->X27, &ec->Fp };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        *regs[i] = sentry__stack_copy_translate(copy, (uintptr_t)*regs[i]);
    }
#        elif defined(_M_IX86)
    DWORD *regs[] = { &ctx->Eax, &ctx->Ebx, &ctx->Ecx, &ctx->Edx, &ctx->Esi,
        &ctx->Edi, &ctx->Ebp, &ctx->Esp };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        *regs[i]
            = (DWORD)sentry__stack_copy_translate(copy, (uintptr_t)*regs[i]);
    }
#        else
    DWORD64 *regs[] = { &ctx->Rax, &ctx->Rcx, &ctx->Rdx, &ctx->Rbx, &ctx->Rbp,
        &ctx->Rsi, &ctx->Rdi, &ctx->R8, &ctx->R9, &ctx->R10, &ctx->R11,
        &ctx->R12, &ctx->R13, &ctx->R14, &ctx->R15 };
    for (size_t i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
        *regs[i] = sentry__stack_copy_translate(copy, (uintptr_t)*regs[i]);
    }
#        endif
#        if !defined(_M_IX86)
    DWORD64 *sp = stack_pointer(ctx);
    *sp = sentry__stack_copy_translate(copy, (uintptr_t)*sp);
#        endif
}

#        if defined(_M_IX86)
// `StackWalk64` has no user data parameter, and only the watchdog thread walks
// threads, so the copy being read is kept here for the memory callback.
static const sentry_stack_copy_t *g_read_copy = NULL;

// The last regions `VirtualQuery` described. A walk reads the same few
// regions many times, alternating between them, so most reads skip the query.
#            define REGION_CACHE_SIZE 8
typedef struct {
    uintptr_t start;
    uintptr_t end;
    bool is_module;
} memory_region_t;
static memory_region_t g_regions[REGION_CACHE_SIZE];
static size_t g_regions_next = 0;

static void
forget_regions(void)
{
    memset(g_regions, 0, sizeof(g_regions));
    g_regions_next = 0;
}

// Whether `[addr, addr + size)` lies in memory mapped from a loaded module:
// its code, read-only data and headers. A thread's stack never does.
static bool
is_module_memory(uintptr_t addr, size_t size)
{
    const memory_region_t *found = NULL;
    for (size_t i = 0; i < REGION_CACHE_SIZE && !found; i++) {
        if (addr >= g_regions[i].start && addr < g_regions[i].end) {
            found = &g_regions[i];
        }
    }
    if (!found) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery((LPCVOID)addr, &info, sizeof(info))) {
            return false;
        }
        memory_region_t *slot = &g_regions[g_regions_next];
        g_regions_next = (g_regions_next + 1) % REGION_CACHE_SIZE;
        slot->start = (uintptr_t)info.BaseAddress;
        slot->end = slot->start + info.RegionSize;
        slot->is_module = info.Type == MEM_IMAGE;
        found = slot;
    }
    return found->is_module && size <= found->end - addr;
}

static BOOL WINAPI
read_copy_memory(HANDLE process, DWORD64 address, PVOID buffer, DWORD size,
    LPDWORD bytes_read)
{
    (void)process;
    if (bytes_read) {
        *bytes_read = 0;
    }
    const sentry_stack_copy_t *copy = g_read_copy;
    if (!copy || address > (DWORD64)UINTPTR_MAX) {
        return FALSE;
    }
    const uintptr_t addr = (uintptr_t)address;
    if (!sentry__stack_copy_contains(copy, addr, (size_t)size)) {
        // Without unwind tables, `StackWalk64` also reads module code to see
        // how a function uses the stack. A module unloaded meanwhile faults
        // the copy, which then fails the read.
        if (!is_module_memory(addr, size)) {
            return FALSE;
        }
        __try {
            memcpy(buffer, (const void *)addr, size);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return FALSE;
        }
        if (bytes_read) {
            *bytes_read = size;
        }
        return TRUE;
    }
    memcpy(buffer, (const void *)addr, size);
    if (bytes_read) {
        *bytes_read = size;
    }
    return TRUE;
}

// Unwinds the copied stack with DbgHelp after the thread is resumed. The read
// callback keeps the walk inside the copy instead of following saved pointers
// back onto the live stack; only module memory is read in place.
static size_t
walk_copy(CONTEXT *ctx, const sentry_stack_copy_t *copy, void **ips,
    size_t max_frames)
{
    if (max_frames == 0) {
        return 0;
    }
    sentry__init_dbghelp();

    CONTEXT walk = *ctx;
    STACKFRAME64 frame;
    memset(&frame, 0, sizeof(frame));
    frame.AddrPC.Offset = walk.Eip;
    frame.AddrFrame.Offset = walk.Ebp;
    frame.AddrStack.Offset = walk.Esp;
    frame.AddrPC.Mode = AddrModeFlat;
    frame.AddrFrame.Mode = AddrModeFlat;
    frame.AddrStack.Mode = AddrModeFlat;

    size_t size = 0;
    g_read_copy = copy;
    // Modules may have been loaded or unloaded since the last walk.
    forget_regions();
    while (size < max_frames
        && StackWalk64(IMAGE_FILE_MACHINE_I386, GetCurrentProcess(),
            GetCurrentThread(), &frame, &walk, read_copy_memory,
            SymFunctionTableAccess64, SymGetModuleBase64, NULL)) {
        ips[size++] = (void *)(uintptr_t)frame.AddrPC.Offset;
    }
    g_read_copy = NULL;
    return size;
}
#        else
// Unwinds the copied stack with the unwind tables, as
// `sentry__unwind_stack_dbghelp` does for a live context, and stops when the
// stack pointer leaves the copy. Frame addresses are raw return addresses.
static size_t
walk_copy(CONTEXT *walk, const sentry_stack_copy_t *copy, void **ips,
    size_t max_frames)
{
#            if defined(_M_ARM64EC)
    // RtlVirtualUnwind faults on the extended state this copy lacks
    walk->ContextFlags &= ~(CONTEXT_XSTATE & ~CONTEXT_AMD64);
#            endif
    DWORD64 *ip = instruction_pointer(walk);
    DWORD64 *sp = stack_pointer(walk);
    size_t size = 0;
    if (max_frames == 0 || !*ip) {
        return 0;
    }
    ips[size++] = (void *)(uintptr_t)*ip;
#            if defined(_MSC_VER)
#                pragma warning(push)
#                pragma warning(disable : 6320) // guards against corrupt frames
#            endif
    while (size < max_frames) {
        DWORD64 control_pc = *ip;
#            if defined(_M_ARM64)
        // Use the call instruction for the lookup, keeping frame PCs raw.
        if (walk->ContextFlags & CONTEXT_UNWOUND_TO_CALL) {
            control_pc -= 4;
        }
#            endif
#            if defined(_M_ARM64) || defined(_M_ARM64EC)
        const DWORD64 previous_ip = *ip;
#            endif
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
#            if defined(_M_ARM64EC)
        } else if (RtlIsEcCode(walk->Rip)) {
            // ARM64EC leaf functions return through LR as on ARM64
            walk->Rip = ((ARM64EC_NT_CONTEXT *)walk)->Lr;
            walk->ContextFlags |= CONTEXT_UNWOUND_TO_CALL;
#            endif
        } else {
            // A leaf function without unwind info.
#            if defined(_M_ARM64)
            walk->Pc = walk->Lr;
            walk->ContextFlags |= CONTEXT_UNWOUND_TO_CALL;
#            else
            if (!sentry__stack_copy_contains(
                    copy, (uintptr_t)walk->Rsp, sizeof(DWORD64))) {
                break;
            }
            walk->Rip = *(const DWORD64 *)(uintptr_t)walk->Rsp;
            walk->Rsp += sizeof(DWORD64);
#            endif
        }
        // The frame's return address was read from the copy only if the new
        // stack pointer is still within it.
        if (!sentry__stack_copy_contains(copy, (uintptr_t)*sp, 0)) {
            break;
        }
        if (!*ip || *ip < 0x1000
#            if defined(_M_AMD64)
            || *ip > 0x00007FFFFFFFFFFFULL
#            endif
        ) {
            break;
        }
#            if defined(_M_ARM64) || defined(_M_ARM64EC)
        if (*sp < previous_sp || (*sp == previous_sp && *ip == previous_ip)) {
#            else
        if (*sp <= previous_sp) {
#            endif
            break;
        }
        ips[size++] = (void *)(uintptr_t)*ip;
    }
#            if defined(_MSC_VER)
#                pragma warning(pop)
#            endif
    return size;
}
#        endif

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
            const uintptr_t sp = context_stack_pointer(&ctx);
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
            // the captured IPs are correct on the Windows builds that walk in
            // place. The stack-copy builds walk a copy instead.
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
