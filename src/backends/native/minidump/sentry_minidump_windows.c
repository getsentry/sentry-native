#include "sentry_boot.h"

#if defined(SENTRY_PLATFORM_WINDOWS)

#    include <dbghelp.h>
#    include <stdio.h>
#    include <windows.h>

#    include "sentry.h"
#    include "sentry_logger.h"
#    include "sentry_minidump_writer.h"
#    include "sentry_string.h"

/**
 * On Xbox, MiniDumpWriteDump is provided by xgameplatform.lib
 * (linked by the Xbox toolchain), not dbghelp.lib.
 */
#    if defined(_MSC_VER) && !defined(SENTRY_PLATFORM_XBOX)
#        pragma comment(lib, "dbghelp.lib")
#    endif

// diag: temporary diagnostics for flaky minidump-only crashes on CI
#    if defined(_MSC_VER) && defined(_M_X64) && !defined(SENTRY_PLATFORM_XBOX)
#        define SENTRY_MINIDUMP_DIAG
#        include <intrin.h>
#        include <stddef.h>
#        include <string.h>

typedef struct {
    LONG exit_status;
    PVOID teb;
    HANDLE client_id[2];
    ULONG_PTR affinity;
    LONG priority;
    LONG base_priority;
} diag_thread_info_t;

typedef LONG(NTAPI *diag_query_thread_t)(HANDLE, ULONG, PVOID, ULONG, PULONG);

typedef struct {
    LONG offset;
    DWORD length;
} diag_context_chunk_t;

typedef struct {
    diag_context_chunk_t all;
    diag_context_chunk_t legacy;
    diag_context_chunk_t xstate;
} diag_context_ex_t;

static void
diag_log_process(HANDLE process, const char *when)
{
    DWORD exit_code = 0;
    BOOL queried = GetExitCodeProcess(process, &exit_code);
    SENTRY_WARNF(
        "diag: %s: queried=%d exit_code=0x%08lx", when, queried, exit_code);
}

static void
diag_log_target(HANDLE process, const sentry_crash_context_t *ctx)
{
    int regs[4] = { 0 };
    char brand[49] = { 0 };
    for (int i = 0; i < 3; i++) {
        __cpuid(regs, (int)(0x80000002u + (unsigned)i));
        memcpy(brand + i * 16, regs, sizeof(regs));
    }
    __cpuidex(regs, 7, 0);
    unsigned edx = (unsigned)regs[3];
    DWORD context_len = 0;
    (void)InitializeContext(
        NULL, (DWORD)(CONTEXT_ALL | CONTEXT_XSTATE), NULL, &context_len);
    SENTRY_WARNF("diag: cpu=\"%s\" amx-bf16=%u amx-tile=%u amx-int8=%u "
                 "xstate=0x%llx context_len=%lu sizeof(CONTEXT)=%zu",
        brand, (edx >> 22) & 1u, (edx >> 24) & 1u, (edx >> 25) & 1u,
        (unsigned long long)GetEnabledXStateFeatures(), context_len,
        sizeof(CONTEXT));
    diag_log_process(process, "before dump");

    ULONG_PTR stack_base = 0;
    ULONG_PTR stack_limit = 0;
    HANDLE thread
        = OpenThread(THREAD_QUERY_INFORMATION, FALSE, (DWORD)ctx->crashed_tid);
    diag_query_thread_t query = (diag_query_thread_t)GetProcAddress(
        GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread");
    diag_thread_info_t info = { 0 };
    NT_TIB tib = { 0 };
    if (thread && query && query(thread, 0, &info, sizeof(info), NULL) >= 0
        && ReadProcessMemory(process, info.teb, &tib, sizeof(tib), NULL)) {
        stack_base = (ULONG_PTR)tib.StackBase;
        stack_limit = (ULONG_PTR)tib.StackLimit;
    }
    if (thread) {
        CloseHandle(thread);
    }

    EXCEPTION_POINTERS remote = { 0 };
    DWORD flags = 0;
    diag_context_ex_t ex = { 0 };
    if (ctx->platform.exception_pointers
        && ReadProcessMemory(process, ctx->platform.exception_pointers, &remote,
            sizeof(remote), NULL)) {
        (void)ReadProcessMemory(process,
            (const BYTE *)remote.ContextRecord
                + offsetof(CONTEXT, ContextFlags),
            &flags, sizeof(flags), NULL);
        (void)ReadProcessMemory(process,
            (const BYTE *)remote.ContextRecord + sizeof(CONTEXT), &ex,
            sizeof(ex), NULL);
    }
    ULONG_PTR context = (ULONG_PTR)remote.ContextRecord;
    SENTRY_WARNF("diag: tid=%lu stack=0x%llx-0x%llx pointers=%p context=0x%llx "
                 "flags=0x%08lx ex.all=%ld+%lu ex.xstate=%ld+%lu room=%lld",
        (unsigned long)ctx->crashed_tid, (unsigned long long)stack_limit,
        (unsigned long long)stack_base,
        (void *)ctx->platform.exception_pointers, (unsigned long long)context,
        flags, ex.all.offset, ex.all.length, ex.xstate.offset, ex.xstate.length,
        context ? (long long)stack_base - (long long)context : 0LL);
}

static void
diag_try(HANDLE process, HANDLE file, MINIDUMP_TYPE dump_type,
    const sentry_crash_context_t *ctx, PCONTEXT context, const char *name)
{
    EXCEPTION_RECORD record = ctx->platform.exception_record;
    record.ExceptionRecord = NULL;
    EXCEPTION_POINTERS pointers = { 0 };
    pointers.ExceptionRecord = &record;
    pointers.ContextRecord = context;
    MINIDUMP_EXCEPTION_INFORMATION info = { 0 };
    info.ThreadId = ctx->crashed_tid;
    info.ExceptionPointers = &pointers;
    info.ClientPointers = FALSE;
    LARGE_INTEGER offset = { 0 };
    SetFilePointerEx(file, offset, NULL, FILE_BEGIN);
    SetEndOfFile(file);
    BOOL success = MiniDumpWriteDump(
        process, ctx->crashed_pid, file, dump_type, &info, NULL, NULL);
    DWORD error = GetLastError();
    SENTRY_WARNF("diag: variant %s flags=0x%08lx success=%d error=0x%08lx",
        name, context->ContextFlags, success, error);
}

static void
diag_try_contexts(HANDLE process, HANDLE file, MINIDUMP_TYPE dump_type,
    const sentry_crash_context_t *ctx)
{
    diag_try(process, file, dump_type, ctx, (PCONTEXT)&ctx->platform.context,
        "shmem");

    CONTEXT copy = ctx->platform.context;
    diag_try(process, file, dump_type, ctx, &copy, "copy");

    DWORD len = 0;
    DWORD all = (DWORD)(CONTEXT_ALL | CONTEXT_XSTATE);
    (void)InitializeContext(NULL, all, NULL, &len);
    void *buf = sentry_malloc(len);
    PCONTEXT extended = NULL;
    if (buf && InitializeContext(buf, all, &extended, &len)) {
        memcpy(extended, &ctx->platform.context, sizeof(CONTEXT));
        SetXStateFeaturesMask(extended, 0);
        diag_try(process, file, dump_type, ctx, extended, "extended");
    } else {
        SENTRY_WARNF("diag: InitializeContext failed: %lu", GetLastError());
    }
    sentry_free(buf);
}
#    endif

/**
 * Windows minidump writer
 * Windows provides MiniDumpWriteDump API which does all the heavy lifting!
 */
int
sentry__write_minidump(
    const sentry_crash_context_t *ctx, const char *output_path)
{
    SENTRY_DEBUGF("writing minidump to %s", output_path);

    // Open output file - use wide character API for proper UTF-8 path support
    wchar_t *woutput_path = sentry__string_to_wstr(output_path);
    if (!woutput_path) {
        SENTRY_WARN("failed to convert minidump path to wide string");
        return -1;
    }

    HANDLE file_handle = CreateFileW(woutput_path, GENERIC_WRITE, 0, NULL,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);

    if (file_handle == INVALID_HANDLE_VALUE) {
        SENTRY_WARNF("failed to create minidump file: %lu", GetLastError());
        sentry_free(woutput_path);
        return -1;
    }
    sentry_free(woutput_path);

    MINIDUMP_TYPE dump_type;
    if (ctx->minidump_flags >= 0) {
        dump_type = (MINIDUMP_TYPE)ctx->minidump_flags;
    } else {
        switch (ctx->minidump_mode) {
        case SENTRY_MINIDUMP_MODE_STACK_ONLY:
            dump_type = MiniDumpNormal;
            break;

        case SENTRY_MINIDUMP_MODE_SMART:
            // Only indirectly-referenced memory: dbghelp walks the stack and
            // registers and captures a small window around each pointer that
            // lands in mapped memory. We deliberately omit MiniDumpWithDataSegs
            // here: it writes the entire writable data segment of *every*
            // loaded module (all DLL .data/.bss), which is uncapped and
            // dominates dump size — for large module graphs it produces dumps
            // 10-30x larger than intended. Global/static data is rarely needed
            // for crash triage; callers that want it can opt in via
            // sentry_options_set_minidump_flags() or MODE_FULL.
            dump_type = MiniDumpWithIndirectlyReferencedMemory;
            break;

        case SENTRY_MINIDUMP_MODE_FULL:
            dump_type = MiniDumpWithFullMemory | MiniDumpWithHandleData
                | MiniDumpWithThreadInfo;
            break;

        default:
            dump_type = MiniDumpNormal;
            break;
        }
    }

    // Open crashed process with permissions needed for MiniDumpWriteDump.
    // MiniDumpWithHandleData requires PROCESS_DUP_HANDLE.
    DWORD access_flags = PROCESS_QUERY_INFORMATION | PROCESS_VM_READ;
    if ((dump_type & MiniDumpWithHandleData) != 0) {
        access_flags |= PROCESS_DUP_HANDLE;
    }
    HANDLE process_handle = OpenProcess(access_flags, FALSE, ctx->crashed_pid);

    if (process_handle == NULL) {
        SENTRY_WARNF("failed to open process %lu: %lu", ctx->crashed_pid,
            GetLastError());
        CloseHandle(file_handle);
        wchar_t *wdelete_path = sentry__string_to_wstr(output_path);
        if (wdelete_path) {
            DeleteFileW(wdelete_path);
            sentry_free(wdelete_path);
        }
        return -1;
    }

    // Prepare exception information using original pointers from crashed
    // process
    EXCEPTION_POINTERS local_exception_pointers = { 0 };
    EXCEPTION_RECORD local_exception_record = ctx->platform.exception_record;
    local_exception_record.ExceptionRecord = NULL;
    CONTEXT local_context = ctx->platform.context;
    local_exception_pointers.ExceptionRecord = &local_exception_record;
    local_exception_pointers.ContextRecord = &local_context;
    void *context_buf = NULL;
#    if defined(CONTEXT_XSTATE) && _WIN32_WINNT >= _WIN32_WINNT_WIN8
    // dbghelp reads the context at the size of all enabled XSTATE features,
    // e.g. 11 KiB with AMX, regardless of its flags. Copy it into an extended
    // context of that size, without the extended state.
    DWORD context_flags = (DWORD)(CONTEXT_ALL | CONTEXT_XSTATE);
    DWORD context_len = 0;
    InitializeContext(NULL, context_flags, NULL, &context_len);
    context_buf = sentry_malloc(context_len);
    PCONTEXT extended_context = NULL;
    if (context_buf
        && InitializeContext(
            context_buf, context_flags, &extended_context, &context_len)) {
        *extended_context = ctx->platform.context;
        SetXStateFeaturesMask(extended_context, 0);
        local_exception_pointers.ContextRecord = extended_context;
    } else {
        // Only sizeof(CONTEXT) is copied, without the extended state. Clear
        // its flag but keep the architecture bit that CONTEXT_XSTATE includes.
        local_context.ContextFlags
            &= ~(DWORD)(CONTEXT_XSTATE & ~CONTEXT_CONTROL);
    }
#    endif
    MINIDUMP_EXCEPTION_INFORMATION exception_info = { 0 };
    exception_info.ThreadId = ctx->crashed_tid;
    if (ctx->platform.exception_pointers) {
        // Use original exception pointers from crashed process's address space
        exception_info.ExceptionPointers = ctx->platform.exception_pointers;
        // ClientPointers=TRUE tells Windows these pointers are in the target
        // process
        exception_info.ClientPointers = TRUE;
    } else {
        // WER copies exception data into shared memory, so ClientPointers must
        // be false when using the copied record/context.
        exception_info.ExceptionPointers = &local_exception_pointers;
        exception_info.ClientPointers = FALSE;
    }

#    ifdef SENTRY_MINIDUMP_DIAG
    diag_log_target(process_handle, ctx);
    ULONGLONG diag_start = GetTickCount64();
#    endif

    // Write minidump using Windows API
    BOOL success = MiniDumpWriteDump(process_handle, ctx->crashed_pid,
        file_handle, dump_type, &exception_info, NULL, NULL);

    DWORD error = GetLastError();

#    ifdef SENTRY_MINIDUMP_DIAG
    SENTRY_WARNF("diag: attempt client_pointers=%d dump_type=0x%x success=%d "
                 "error=0x%08lx elapsed=%llums",
        exception_info.ClientPointers, (unsigned)dump_type, success, error,
        GetTickCount64() - diag_start);
#    endif

    if (!success && exception_info.ClientPointers) {
        // dbghelp may fail to read the remote context, e.g. when the enabled
        // XSTATE features (AMX) extend it past the top of the crashed stack.
        // Retry with the copied record/context.
        SENTRY_WARNF(
            "MiniDumpWriteDump failed with client pointers: %lu", error);
        exception_info.ExceptionPointers = &local_exception_pointers;
        exception_info.ClientPointers = FALSE;
        LARGE_INTEGER offset = { 0 };
        SetFilePointerEx(file_handle, offset, NULL, FILE_BEGIN);
        SetEndOfFile(file_handle);
        success = MiniDumpWriteDump(process_handle, ctx->crashed_pid,
            file_handle, dump_type, &exception_info, NULL, NULL);
        error = GetLastError();
#    ifdef SENTRY_MINIDUMP_DIAG
        SENTRY_WARNF("diag: retry client_pointers=%d success=%d "
                     "error=0x%08lx elapsed=%llums",
            exception_info.ClientPointers, success, error,
            GetTickCount64() - diag_start);
#    endif
    }

#    ifdef SENTRY_MINIDUMP_DIAG
    if (!success) {
        diag_log_process(process_handle, "after failure");
        diag_try_contexts(process_handle, file_handle, dump_type, ctx);
    }
#    endif

    CloseHandle(process_handle);
    CloseHandle(file_handle);
    sentry_free(context_buf);

    if (!success) {
        SENTRY_WARNF("MiniDumpWriteDump failed: %lu", error);
        wchar_t *wdelete_path2 = sentry__string_to_wstr(output_path);
        if (wdelete_path2) {
            DeleteFileW(wdelete_path2);
            sentry_free(wdelete_path2);
        }
        return -1;
    }

    SENTRY_DEBUG("successfully wrote minidump");
    return 0;
}

#endif // SENTRY_PLATFORM_WINDOWS
