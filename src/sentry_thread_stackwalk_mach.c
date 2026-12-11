#include "sentry_boot.h"
#include "sentry_thread_stackwalk.h"

#if defined(SENTRY_PLATFORM_MACOS)

#    include "sentry.h"
#    include "sentry_logger.h"

#    include <mach/mach.h>
#    include <mach/thread_act.h>
#    include <string.h>

sentry_thread_state_t
sentry__thread_state(uint64_t tid)
{
    (void)tid;
    return SENTRY_THREAD_RUNNABLE;
}

size_t
sentry__thread_stackwalk(
    uint64_t target_tid, void **ips, size_t max, uint64_t timeout_ms)
{
    (void)timeout_ms;
    task_t task = mach_task_self();
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(task, &threads, &count) != KERN_SUCCESS) {
        return 0;
    }

    thread_t target = MACH_PORT_NULL;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_identifier_info_data_t id_info;
        mach_msg_type_number_t id_count = THREAD_IDENTIFIER_INFO_COUNT;
        if (thread_info(threads[i], THREAD_IDENTIFIER_INFO,
                (thread_info_t)&id_info, &id_count)
                == KERN_SUCCESS
            && id_info.thread_id == target_tid) {
            if (target != MACH_PORT_NULL) {
                mach_port_deallocate(task, target);
            }
            target = threads[i];
        } else {
            mach_port_deallocate(task, threads[i]);
        }
    }
    vm_deallocate(task, (vm_address_t)threads, count * sizeof(thread_t));

    if (target == MACH_PORT_NULL) {
        return 0;
    }

    size_t n = 0;
    kern_return_t kr = KERN_SUCCESS;
    if (thread_suspend(target) == KERN_SUCCESS) {
        // Capture register state into a ucontext and unwind via the existing
        // local unwinder. IPs only; no symbolication while suspended. The
        // unwinder uses kernel calls only, and nothing here may log or
        // allocate: the suspended thread may hold those locks.
        _STRUCT_MCONTEXT mctx;
        memset(&mctx, 0, sizeof(mctx));
#    if defined(__aarch64__)
        mach_msg_type_number_t sc = ARM_THREAD_STATE64_COUNT;
        kr = thread_get_state(
            target, ARM_THREAD_STATE64, (thread_state_t)&mctx.__ss, &sc);
#    elif defined(__x86_64__)
        mach_msg_type_number_t sc = x86_THREAD_STATE64_COUNT;
        kr = thread_get_state(
            target, x86_THREAD_STATE64, (thread_state_t)&mctx.__ss, &sc);
#    else
        kr = KERN_FAILURE;
#    endif
        if (kr == KERN_SUCCESS) {
            ucontext_t uc;
            memset(&uc, 0, sizeof(uc));
            uc.uc_mcontext = &mctx;
            sentry_ucontext_t s;
            memset(&s, 0, sizeof(s));
            s.user_context = &uc;
            n = sentry_unwind_stack_from_ucontext(&s, ips, max);
        }
        thread_resume(target); // ALWAYS resume
    }
    mach_port_deallocate(task, target);
    if (kr != KERN_SUCCESS) {
        SENTRY_DEBUGF("app-hang: thread_get_state failed: %d", kr);
    }
    // The macOS unwinder subtracts 1 from every return address (all frames but
    // the first). Report the raw addresses instead, as on other platforms:
    // Sentry adjusts them when symbolicating, and flamegraphs expect them raw.
    for (size_t i = 1; i < n; i++) {
        ips[i] = (void *)((uintptr_t)ips[i] + 1);
    }
    return n;
}

size_t
sentry__thread_list(sentry_thread_info_t *out, size_t max)
{
    task_t task = mach_task_self();
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    if (task_threads(task, &threads, &count) != KERN_SUCCESS) {
        return 0;
    }

    size_t n = 0;
    for (mach_msg_type_number_t i = 0; i < count; i++) {
        thread_identifier_info_data_t id_info;
        mach_msg_type_number_t id_count = THREAD_IDENTIFIER_INFO_COUNT;
        if (n < max
            && thread_info(threads[i], THREAD_IDENTIFIER_INFO,
                   (thread_info_t)&id_info, &id_count)
                == KERN_SUCCESS) {
            out[n].tid = id_info.thread_id;
            out[n].name[0] = '\0';
            thread_extended_info_data_t ext_info;
            mach_msg_type_number_t ext_count = THREAD_EXTENDED_INFO_COUNT;
            if (thread_info(threads[i], THREAD_EXTENDED_INFO,
                    (thread_info_t)&ext_info, &ext_count)
                == KERN_SUCCESS) {
                strncpy(
                    out[n].name, ext_info.pth_name, sizeof(out[n].name) - 1);
                out[n].name[sizeof(out[n].name) - 1] = '\0';
            }
            n++;
        }
        mach_port_deallocate(task, threads[i]);
    }
    vm_deallocate(task, (vm_address_t)threads, count * sizeof(thread_t));
    return n;
}

#endif
