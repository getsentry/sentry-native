#include "sentry_crash_context.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#if defined(SENTRY_PLATFORM_XBOX)
// WER callback types are hidden from the Games API partition
#    pragma push_macro("WINAPI_FAMILY")
#    undef WINAPI_FAMILY
#    define WINAPI_FAMILY WINAPI_FAMILY_DESKTOP_APP
#endif
#include <werapi.h>
#if defined(SENTRY_PLATFORM_XBOX)
#    pragma pop_macro("WINAPI_FAMILY")
#endif
#include <windows.h>

static BOOL
is_fatal_wer_exception(const WER_RUNTIME_EXCEPTION_INFORMATION *info)
{
    // bIsFatal is missing in older SDKs; guard access with dwSize.
    typedef struct {
        DWORD dwSize;
        HANDLE hProcess;
        HANDLE hThread;
        EXCEPTION_RECORD exceptionRecord;
        CONTEXT context;
        PCWSTR pwszReportId;
        BOOL bIsFatal;
        DWORD dwReserved;
    } WER_RUNTIME_EXCEPTION_INFORMATION_19041;

    if (!info
        || info->dwSize
            <= offsetof(WER_RUNTIME_EXCEPTION_INFORMATION_19041, bIsFatal)) {
        return FALSE;
    }

    return ((const WER_RUNTIME_EXCEPTION_INFORMATION_19041 *)info)->bIsFatal;
}

static BOOL
read_registration(
    HANDLE process, PVOID context, sentry_wer_registration_t *registration)
{
    if (!process || !context || !registration) {
        return FALSE;
    }

    if (!ReadProcessMemory(
            process, context, registration, sizeof(*registration), NULL)) {
        return FALSE;
    }

    return registration->version == 1 && registration->app_pid != 0;
}

static BOOL
open_native_crash_objects(const sentry_wer_registration_t *registration,
    HANDLE *mapping, HANDLE *event, sentry_crash_context_t **ctx)
{
    wchar_t shm_name[SENTRY_CRASH_IPC_NAME_SIZE];
    wchar_t event_name[SENTRY_CRASH_IPC_NAME_SIZE];

    swprintf(shm_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrash-%lu-%llx", (unsigned long)registration->app_pid,
        (unsigned long long)registration->app_tid);
    swprintf(event_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrashEvent-%lu-%llx",
        (unsigned long)registration->app_pid,
        (unsigned long long)registration->app_tid);

    *mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, shm_name);
    if (!*mapping) {
        return FALSE;
    }

    *ctx = MapViewOfFile(
        *mapping, FILE_MAP_ALL_ACCESS, 0, 0, SENTRY_CRASH_SHM_SIZE);
    if (!*ctx) {
        CloseHandle(*mapping);
        *mapping = NULL;
        return FALSE;
    }

    if ((*ctx)->magic != SENTRY_CRASH_MAGIC) {
        UnmapViewOfFile(*ctx);
        CloseHandle(*mapping);
        *ctx = NULL;
        *mapping = NULL;
        return FALSE;
    }

    *event = OpenEventW(EVENT_MODIFY_STATE, FALSE, event_name);
    if (!*event) {
        UnmapViewOfFile(*ctx);
        CloseHandle(*mapping);
        *ctx = NULL;
        *mapping = NULL;
        return FALSE;
    }

    return TRUE;
}

#ifndef STATUS_STOWED_EXCEPTION
#    define STATUS_STOWED_EXCEPTION ((DWORD)0xC000027BL)
#endif
#define STOWED_EXCEPTION_V2_SIGNATURE 0x53453032 // 'SE02'
#define STOWED_EXCEPTION_FORM_STACK_TRACE 1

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

static void
capture_stowed_exception(HANDLE process, const EXCEPTION_RECORD *record,
    sentry_crash_platform_windows_t *platform)
{
    // ExceptionInformation[0] holds an array of pointers to the stowed
    // exceptions, the most recent first
    PVOID address = NULL;
    STOWED_EXCEPTION_INFORMATION_V2_9600 info = { 0 };
    if (record->ExceptionCode != STATUS_STOWED_EXCEPTION
        || record->NumberParameters < 2 || record->ExceptionInformation[1] == 0
        || !ReadProcessMemory(process, (LPCVOID)record->ExceptionInformation[0],
            &address, sizeof(address), NULL)
        || !ReadProcessMemory(process, address, &info, sizeof(info), NULL)
        || info.Header.Signature != STOWED_EXCEPTION_V2_SIGNATURE
        || info.ExceptionForm != STOWED_EXCEPTION_FORM_STACK_TRACE
        || info.StackTraceWordSize != sizeof(uintptr_t)) {
        return;
    }

    uintptr_t ips[SENTRY_CRASH_MAX_BACKTRACE_FRAMES] = { 0 };
    size_t count = info.StackTraceWords;
    if (count > SENTRY_CRASH_MAX_BACKTRACE_FRAMES) {
        count = SENTRY_CRASH_MAX_BACKTRACE_FRAMES;
    }
    if (!ReadProcessMemory(
            process, info.StackTrace, ips, count * sizeof(uintptr_t), NULL)) {
        return;
    }

    for (size_t i = 0; i < count; i++) {
        platform->stowed.ips[i] = ips[i];
    }
    platform->stowed.count = (uint32_t)count;
    platform->stowed_result = info.ResultCode;
}

static BOOL
process_wer_exception(
    PVOID context, const WER_RUNTIME_EXCEPTION_INFORMATION *exception_info)
{
    if (!exception_info || !is_fatal_wer_exception(exception_info)) {
        return FALSE;
    }

    sentry_wer_registration_t registration = { 0 };
    if (!read_registration(exception_info->hProcess, context, &registration)) {
        return FALSE;
    }

    HANDLE mapping = NULL;
    HANDLE event = NULL;
    sentry_crash_context_t *ctx = NULL;
    if (!open_native_crash_objects(&registration, &mapping, &event, &ctx)) {
        return FALSE;
    }

    BOOL claimed = FALSE;
    ctx->platform.wer_report_id[0] = '\0';
    if (exception_info->pwszReportId
        && !WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS,
            exception_info->pwszReportId, -1, ctx->platform.wer_report_id,
            (int)sizeof(ctx->platform.wer_report_id), NULL, NULL)) {
        ctx->platform.wer_report_id[0] = '\0';
    }
    InterlockedExchange(&ctx->platform.wer_done, TRUE);

    // claim any fatal exception that bypassed the unhandled exception filter,
    // e.g. fast-fails, or exceptions that the WinUI dispatcher fails fast on
    if (InterlockedCompareExchange(&ctx->state, SENTRY_CRASH_STATE_PROCESSING,
            SENTRY_CRASH_STATE_READY)
        == SENTRY_CRASH_STATE_READY) {
        ctx->crashed_pid = GetProcessId(exception_info->hProcess);
        ctx->crashed_tid = GetThreadId(exception_info->hThread);
        ctx->capture.count = 0;
        ctx->platform.exception_code
            = exception_info->exceptionRecord.ExceptionCode;
        ctx->platform.exception_record = exception_info->exceptionRecord;
        ctx->platform.context = exception_info->context;
        ctx->platform.exception_pointers = NULL;
        ctx->platform.num_threads = 1;
        ctx->platform.threads[0].thread_id = ctx->crashed_tid;
        ctx->platform.threads[0].context = exception_info->context;
        capture_stowed_exception(exception_info->hProcess,
            &exception_info->exceptionRecord, &ctx->platform);

        InterlockedExchange(&ctx->state, SENTRY_CRASH_STATE_CRASHED);
        if (SetEvent(event)) {
            claimed = TRUE;
            for (uint64_t waited_ms = 0;
                waited_ms < SENTRY_CRASH_HANDLER_WAIT_TIMEOUT_MS;
                waited_ms += SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS) {
                if (InterlockedCompareExchange(&ctx->state,
                        SENTRY_CRASH_STATE_DONE, SENTRY_CRASH_STATE_DONE)
                    >= SENTRY_CRASH_STATE_CAPTURED) {
                    break;
                }
                Sleep(SENTRY_CRASH_HANDLER_POLL_INTERVAL_MS);
            }
            // Return control to WER so it can finish report generation,
            // including custom metadata registered by the crashed process.
        }
    }

    CloseHandle(event);
    UnmapViewOfFile(ctx);
    CloseHandle(mapping);
    return claimed;
}

BOOL WINAPI
DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved)
{
    (void)instance;
    (void)reason;
    (void)reserved;
    return TRUE;
}

HRESULT WINAPI
OutOfProcessExceptionEventCallback(PVOID context,
    const PWER_RUNTIME_EXCEPTION_INFORMATION exception_info,
    BOOL *ownership_claimed, PWSTR event_name, PDWORD event_name_size,
    PDWORD signature_count)
{
    (void)event_name;
    (void)event_name_size;
    (void)signature_count;

    *ownership_claimed = FALSE;
    if (process_wer_exception(context, exception_info)) {
        *ownership_claimed = TRUE;
    }
    return S_OK;
}

HRESULT WINAPI
OutOfProcessExceptionEventSignatureCallback(PVOID context,
    const PWER_RUNTIME_EXCEPTION_INFORMATION exception_info, DWORD index,
    PWSTR name, PDWORD name_size, PWSTR value, PDWORD value_size)
{
    (void)context;
    (void)exception_info;
    (void)index;
    (void)name;
    (void)name_size;
    (void)value;
    (void)value_size;
    return E_FAIL;
}

HRESULT WINAPI
OutOfProcessExceptionEventDebuggerLaunchCallback(PVOID context,
    const PWER_RUNTIME_EXCEPTION_INFORMATION exception_info,
    PBOOL is_custom_debugger, PWSTR debugger_launch,
    PDWORD debugger_launch_size, PBOOL is_debugger_autolaunch)
{
    (void)context;
    (void)exception_info;
    (void)is_custom_debugger;
    (void)debugger_launch;
    (void)debugger_launch_size;
    (void)is_debugger_autolaunch;
    return E_FAIL;
}
