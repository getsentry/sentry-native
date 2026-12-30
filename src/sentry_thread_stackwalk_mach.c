#include "sentry_boot.h"
#include "sentry_thread_stackwalk.h"

#if defined(SENTRY_PLATFORM_MACOS)

#    include "sentry.h"
#    include "sentry_logger.h"

#    include <mach/mach.h>
#    include <mach/thread_act.h>
#    include <stdbool.h>
#    include <string.h>

#    if defined(__aarch64__)
#        include "unwinder/sentry_unwinder.h"

#        include <dlfcn.h>
#        include <mach-o/compact_unwind_encoding.h>
#        include <mach-o/getsect.h>
#        include <mach/mach_vm.h>

// Whether `count` items of `item` bytes at `offset` fit in a section of `size`.
static bool
fits(uint64_t offset, uint64_t count, uint64_t item, uint64_t size)
{
    return offset <= size && count <= (size - offset) / item;
}

// The compact unwind encoding that covers `pc`, from its image's
// `__unwind_info`, or 0 if there is none. Adjacent functions with the same
// encoding share one entry, so it tells the kind of function, not where it
// starts. Not while the thread is suspended: `dladdr` takes dyld's lock.
static compact_unwind_encoding_t
unwind_encoding(uintptr_t pc)
{
    Dl_info image;
    if (!dladdr((const void *)pc, &image) || !image.dli_fbase) {
        return 0;
    }
    unsigned long size = 0;
    const uint8_t *section
        = getsectiondata((const struct mach_header_64 *)image.dli_fbase,
            "__TEXT", "__unwind_info", &size);
    const struct unwind_info_section_header *header = (const void *)section;
    if (!section || !fits(0, 1, sizeof(*header), size)
        || header->version != UNWIND_SECTION_VERSION || header->indexCount < 2
        || !fits(header->indexSectionOffset, header->indexCount,
            sizeof(struct unwind_info_section_header_index_entry), size)) {
        return 0;
    }
    const struct unwind_info_section_header_index_entry *index
        = (const void *)(section + header->indexSectionOffset);
    const uint64_t offset = pc - (uintptr_t)image.dli_fbase;
    // The last index entry only marks the end of the last function.
    uint32_t lo = 0;
    uint32_t hi = header->indexCount - 1;
    if (offset < index[lo].functionOffset
        || offset >= index[hi].functionOffset) {
        return 0;
    }
    while (hi - lo > 1) {
        const uint32_t mid = lo + (hi - lo) / 2;
        *(index[mid].functionOffset <= offset ? &lo : &hi) = mid;
    }
    const uint32_t base = index[lo].functionOffset;
    const uint32_t page_offset = index[lo].secondLevelPagesSectionOffset;
    if (page_offset == 0 || !fits(page_offset, 1, sizeof(uint32_t), size)) {
        return 0;
    }
    const uint8_t *page = section + page_offset;
    const uint32_t kind = *(const uint32_t *)page;

    if (kind == UNWIND_SECOND_LEVEL_REGULAR) {
        const struct unwind_info_regular_second_level_page_header *regular
            = (const void *)page;
        if (!fits(page_offset, 1, sizeof(*regular), size)
            || regular->entryCount == 0
            || !fits((uint64_t)page_offset + regular->entryPageOffset,
                regular->entryCount,
                sizeof(struct unwind_info_regular_second_level_entry), size)) {
            return 0;
        }
        const struct unwind_info_regular_second_level_entry *entries
            = (const void *)(page + regular->entryPageOffset);
        uint32_t first = 0;
        uint32_t end = regular->entryCount;
        while (end - first > 1) {
            const uint32_t mid = first + (end - first) / 2;
            *(entries[mid].functionOffset <= offset ? &first : &end) = mid;
        }
        return entries[first].encoding;
    }
    if (kind != UNWIND_SECOND_LEVEL_COMPRESSED) {
        return 0;
    }
    const struct unwind_info_compressed_second_level_page_header *compressed
        = (const void *)page;
    if (!fits(page_offset, 1, sizeof(*compressed), size)
        || compressed->entryCount == 0
        || !fits((uint64_t)page_offset + compressed->entryPageOffset,
            compressed->entryCount, sizeof(uint32_t), size)) {
        return 0;
    }
    const uint32_t *entries
        = (const void *)(page + compressed->entryPageOffset);
    uint32_t first = 0;
    uint32_t end = compressed->entryCount;
    while (end - first > 1) {
        const uint32_t mid = first + (end - first) / 2;
        *(base + UNWIND_INFO_COMPRESSED_ENTRY_FUNC_OFFSET(entries[mid])
                    <= offset
                ? &first
                : &end)
            = mid;
    }
    // Encodings are numbered across the common array, then the page's own.
    uint32_t encoding
        = UNWIND_INFO_COMPRESSED_ENTRY_ENCODING_INDEX(entries[first]);
    if (encoding < header->commonEncodingsArrayCount) {
        return fits(header->commonEncodingsArraySectionOffset, encoding + 1,
                   sizeof(compact_unwind_encoding_t), size)
            ? ((const compact_unwind_encoding_t *)(section
                  + header->commonEncodingsArraySectionOffset))[encoding]
            : 0;
    }
    encoding -= header->commonEncodingsArrayCount;
    if (encoding >= compressed->encodingsCount
        || !fits((uint64_t)page_offset + compressed->encodingsPageOffset,
            encoding + 1, sizeof(compact_unwind_encoding_t), size)) {
        return 0;
    }
    return ((const compact_unwind_encoding_t *)(page
        + compressed->encodingsPageOffset))[encoding];
}

// Whether the function at `pc` keeps a frame record.
// shortcut: a function whose kind is only in DWARF (UNWIND_ARM64_MODE_DWARF,
// e.g. every function of a TSan build) counts as "no", so its stale frame
// stays; read its __eh_frame entry if real hangs show such stale frames.
static bool
keeps_frame_record(uintptr_t pc)
{
    return (unwind_encoding(pc) & UNWIND_ARM64_MODE_MASK)
        == UNWIND_ARM64_MODE_FRAME;
}
#    endif

// The port of the thread with this id, to be deallocated by the caller, or
// `MACH_PORT_NULL` if there is no such thread (it exited) or the threads
// cannot be listed (`*listed` is then false). Kernel calls only.
static thread_t
find_thread(task_t task, uint64_t target_tid, bool *listed)
{
    thread_act_array_t threads = NULL;
    mach_msg_type_number_t count = 0;
    *listed = task_threads(task, &threads, &count) == KERN_SUCCESS;
    if (!*listed) {
        return MACH_PORT_NULL;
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
    return target;
}

// The port of the thread looked up last. A hang samples the same thread over
// and over: checking this port takes one kernel call, a scan one per thread.
// Thread ids are never reused on macOS. Only the watchdog thread uses it.
static uint64_t g_cached_tid = 0;
static thread_t g_cached_port = MACH_PORT_NULL;

// As `find_thread`, but the port stays owned by the cache: do not deallocate.
static thread_t
lookup_thread(task_t task, uint64_t tid, bool *listed)
{
    if (g_cached_port != MACH_PORT_NULL && g_cached_tid == tid) {
        thread_identifier_info_data_t id_info;
        mach_msg_type_number_t id_count = THREAD_IDENTIFIER_INFO_COUNT;
        if (thread_info(g_cached_port, THREAD_IDENTIFIER_INFO,
                (thread_info_t)&id_info, &id_count)
                == KERN_SUCCESS
            && id_info.thread_id == tid) {
            *listed = true;
            return g_cached_port;
        }
        // Most likely exited: the scan below tells for sure.
    }
    sentry__thread_stackwalk_release();
    const thread_t port = find_thread(task, tid, listed);
    if (port != MACH_PORT_NULL) {
        g_cached_tid = tid;
        g_cached_port = port;
    }
    return port;
}

void
sentry__thread_stackwalk_release(void)
{
    if (g_cached_port != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), g_cached_port);
        g_cached_port = MACH_PORT_NULL;
    }
}

sentry_thread_state_t
sentry__thread_state(uint64_t tid)
{
    bool listed = false;
    if (lookup_thread(mach_task_self(), tid, &listed) == MACH_PORT_NULL) {
        return listed ? SENTRY_THREAD_GONE : SENTRY_THREAD_RUNNABLE;
    }
    return SENTRY_THREAD_RUNNABLE;
}

size_t
sentry__thread_stackwalk(
    uint64_t target_tid, void **ips, size_t max, uint64_t timeout_ms)
{
    // Suspending does not wait for the thread, so there is no timeout.
    (void)timeout_ms;
    const task_t task = mach_task_self();
    bool listed = false;
    const thread_t target = lookup_thread(task, target_tid, &listed);
    if (target == MACH_PORT_NULL) {
        return 0;
    }

    size_t n = 0;
    kern_return_t kr = KERN_SUCCESS;
#    if defined(__aarch64__)
    uintptr_t lr = 0;
    uintptr_t saved_lr = 0;
#    endif
    const kern_return_t suspended = thread_suspend(target);
    if (suspended == KERN_SUCCESS) {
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
#    if defined(__aarch64__)
            // The link register and the return address saved in the frame
            // record at fp, read the way the unwinder reads them.
            lr = STRIP_PAC((uintptr_t)arm_thread_state64_get_lr(mctx.__ss));
            uintptr_t record[2];
            mach_vm_size_t size = 0;
            if (mach_vm_read_overwrite(task,
                    STRIP_PAC((uintptr_t)arm_thread_state64_get_fp(mctx.__ss)),
                    sizeof(record), (mach_vm_address_t)record, &size)
                    == KERN_SUCCESS
                && size == sizeof(record)) {
                saved_lr = STRIP_PAC(record[1]);
            }
#    endif
        }
        thread_resume(target); // ALWAYS resume
    }
#    if defined(__aarch64__)
    // The unwinder reports the link register as the caller of the sampled
    // function. That holds while the function has no frame record of its own.
    // Once it has one and has made a call, the register is stale: it points
    // back into the function itself, and the walk from fp already reported the
    // real caller. A different saved value tells the unwinder walked from fp;
    // without a readable record, the register is all there is.
    // shortcut: also drops a real caller when sampled in a prologue or
    // epilogue, before fp is set or after it is restored; decode those
    // instructions if real flamegraphs show missing callers.
    if (n >= 2 && lr && saved_lr && lr != saved_lr
        && (uintptr_t)ips[1] + 1 == lr
        && keeps_frame_record((uintptr_t)ips[0])) {
        memmove(&ips[1], &ips[2], (n - 2) * sizeof(*ips));
        n--;
    }
#    endif
    if (suspended != KERN_SUCCESS) {
        SENTRY_DEBUGF("app-hang: thread_suspend failed: %d", suspended);
    } else if (kr != KERN_SUCCESS) {
        SENTRY_DEBUGF("app-hang: thread_get_state failed: %d", kr);
    }
    // The macOS unwinder (`fp_walk_from_uctx` in
    // `sentry_unwinder_libunwind_mac.c`) subtracts 1 from every return address
    // (all frames but the first). Report the raw addresses instead, as on other
    // platforms: Sentry adjusts them when symbolicating, and flamegraphs
    // expect them raw. `app_hang_stackwalk_raw_return_addresses` checks this.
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
