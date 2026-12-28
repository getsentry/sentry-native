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

#    define MAX_STOWED_EXCEPTIONS 8

/**
 * Extra memory ranges for MiniDumpWriteDump: the stowed exception pointer
 * array, and each stowed exception with its stack trace.
 */
typedef struct {
    struct {
        ULONG64 base;
        ULONG size;
    } ranges[1 + 2 * MAX_STOWED_EXCEPTIONS];
    size_t count;
    size_t next;
} memory_ranges_t;

static void
add_memory_range(memory_ranges_t *memory, ULONG_PTR base, SIZE_T size)
{
    // A zero-sized range ends the enumeration.
    if (base && size) {
        memory->ranges[memory->count].base = base;
        memory->ranges[memory->count].size = (ULONG)size;
        memory->count++;
    }
}

/**
 * Adds the memory of stowed exceptions, which MiniDumpWriteDump does not
 * capture because no stack references it.
 */
static void
add_stowed_exceptions(
    HANDLE process, const EXCEPTION_RECORD *record, memory_ranges_t *memory)
{
    if (record->ExceptionCode != STATUS_STOWED_EXCEPTION
        || record->NumberParameters < 2) {
        return;
    }

    ULONG_PTR array = record->ExceptionInformation[0];
    size_t count = MIN(record->ExceptionInformation[1], MAX_STOWED_EXCEPTIONS);
    add_memory_range(memory, array, count * sizeof(PVOID));

    for (size_t i = 0; i < count; i++) {
        PVOID address = NULL;
        STOWED_EXCEPTION_INFORMATION_V2_9600 info = { 0 };
        if (!ReadProcessMemory(process, (LPCVOID)(array + i * sizeof(PVOID)),
                &address, sizeof(address), NULL)
            || !ReadProcessMemory(process, address, &info, sizeof(info), NULL)
            || info.Header.Signature != STOWED_EXCEPTION_V2_SIGNATURE) {
            continue;
        }

        add_memory_range(memory, (ULONG_PTR)address, info.Header.Size);
        if (info.ExceptionForm == STOWED_EXCEPTION_FORM_STACK_TRACE) {
            add_memory_range(memory, (ULONG_PTR)info.StackTrace,
                (SIZE_T)info.StackTraceWords * info.StackTraceWordSize);
        }
    }
}

static BOOL CALLBACK
minidump_callback(PVOID param, const PMINIDUMP_CALLBACK_INPUT input,
    PMINIDUMP_CALLBACK_OUTPUT output)
{
    memory_ranges_t *memory = (memory_ranges_t *)param;
    switch (input->CallbackType) {
    case IncludeModuleCallback:
    case IncludeThreadCallback:
    case ModuleCallback:
    case ThreadCallback:
    case ThreadExCallback:
        return TRUE;
    case MemoryCallback:
        if (memory->next >= memory->count) {
            return FALSE;
        }
        output->MemoryBase = memory->ranges[memory->next].base;
        output->MemorySize = memory->ranges[memory->next].size;
        memory->next++;
        return TRUE;
    case ReadMemoryFailureCallback:
        // Omit unreadable memory instead of failing the dump.
        output->Status = S_OK;
        return TRUE;
    case CancelCallback:
        output->CheckCancel = FALSE;
        output->Cancel = FALSE;
        return TRUE;
    default:
        return FALSE;
    }
}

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
    // dbghelp reads the context at the size of all enabled XSTATE features
    // (11 KiB with AMX), which fits in shared memory but not in a stack copy.
    PCONTEXT local_context = (PCONTEXT)&ctx->platform.context;
#    ifdef CONTEXT_XSTATE
    // Only sizeof(CONTEXT) is copied, without the extended state. Clear its
    // flag but keep the architecture bit that CONTEXT_XSTATE includes.
    local_context->ContextFlags &= ~(DWORD)(CONTEXT_XSTATE & ~CONTEXT_CONTROL);
#    endif
    local_exception_pointers.ExceptionRecord = &local_exception_record;
    local_exception_pointers.ContextRecord = local_context;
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

    memory_ranges_t memory = { 0 };
    add_stowed_exceptions(
        process_handle, &ctx->platform.exception_record, &memory);
    MINIDUMP_CALLBACK_INFORMATION callback_info
        = { minidump_callback, &memory };
    PMINIDUMP_CALLBACK_INFORMATION callback
        = memory.count > 0 ? &callback_info : NULL;

    // Write minidump using Windows API
    BOOL success = MiniDumpWriteDump(process_handle, ctx->crashed_pid,
        file_handle, dump_type, &exception_info, NULL, callback);

    DWORD error = GetLastError();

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
        memory.next = 0;
        success = MiniDumpWriteDump(process_handle, ctx->crashed_pid,
            file_handle, dump_type, &exception_info, NULL, callback);
        error = GetLastError();
    }

    CloseHandle(process_handle);
    CloseHandle(file_handle);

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
