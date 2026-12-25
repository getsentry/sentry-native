#include "sentry_crash_ipc.h"

#include "sentry_alloc.h"
#include "sentry_core.h"
#include "sentry_logger.h"
#include "sentry_path.h"
#include "sentry_random.h"
#include "sentry_sync.h"
#include "sentry_utils.h"
#include "sentry_value.h"

#include <stdio.h>
#include <string.h>

#if defined(SENTRY_PLATFORM_UNIX)
#    include <poll.h>
#    include <sys/wait.h>
#endif

static void
write_u16_le(char *buf, uint16_t value)
{
    buf[0] = (char)(value & 0xffu);
    buf[1] = (char)((value >> 8) & 0xffu);
}

static void
write_u32_le(char *buf, uint32_t value)
{
    buf[0] = (char)(value & 0xffu);
    buf[1] = (char)((value >> 8) & 0xffu);
    buf[2] = (char)((value >> 16) & 0xffu);
    buf[3] = (char)((value >> 24) & 0xffu);
}

static void
write_u64_le(char *buf, uint64_t value)
{
    for (size_t i = 0; i < 8; i++) {
        buf[i] = (char)((value >> (i * 8)) & 0xffu);
    }
}

static uint16_t
read_u16_le(const char *buf)
{
    return (uint16_t)((uint8_t)buf[0] | ((uint16_t)(uint8_t)buf[1] << 8));
}

static uint32_t
read_u32_le(const char *buf)
{
    return (uint32_t)(uint8_t)buf[0] | ((uint32_t)(uint8_t)buf[1] << 8)
        | ((uint32_t)(uint8_t)buf[2] << 16) | ((uint32_t)(uint8_t)buf[3] << 24);
}

static uint64_t
read_u64_le(const char *buf)
{
    uint64_t value = 0;
    for (size_t i = 0; i < 8; i++) {
        value |= (uint64_t)(uint8_t)buf[i] << (i * 8);
    }
    return value;
}

bool
sentry__crash_ipc_message_type_is_known(uint16_t type)
{
    return type >= SENTRY_CRASH_IPC_MESSAGE_SCOPE_SNAPSHOT
        && type <= SENTRY_CRASH_IPC_MESSAGE_SHUTDOWN;
}

sentry_crash_ipc_message_result_t
sentry__crash_ipc_message_encode(uint16_t type, uint16_t flags,
    uint64_t sequence, const char *payload, size_t payload_len, char **out_buf,
    size_t *out_len)
{
    if (!out_buf || !out_len || (payload_len && !payload)
        || !sentry__crash_ipc_message_type_is_known(type)) {
        return !sentry__crash_ipc_message_type_is_known(type)
            ? SENTRY_CRASH_IPC_MESSAGE_UNKNOWN_TYPE
            : SENTRY_CRASH_IPC_MESSAGE_INVALID;
    }

    if (payload_len > SENTRY_CRASH_IPC_MESSAGE_MAX_LEN
                - SENTRY_CRASH_IPC_MESSAGE_MIN_LEN
        || payload_len > SIZE_MAX - SENTRY_CRASH_IPC_MESSAGE_HEADER_SIZE) {
        return SENTRY_CRASH_IPC_MESSAGE_OVERSIZED;
    }

    uint32_t message_len
        = (uint32_t)(SENTRY_CRASH_IPC_MESSAGE_MIN_LEN + payload_len);
    size_t total_len
        = SENTRY_CRASH_IPC_MESSAGE_PREFIX_SIZE + (size_t)message_len;
    char *buf = sentry_malloc(total_len);
    if (!buf) {
        return SENTRY_CRASH_IPC_MESSAGE_OOM;
    }

    write_u32_le(buf, message_len);
    write_u16_le(buf + 4, type);
    write_u16_le(buf + 6, flags);
    write_u64_le(buf + 8, sequence);
    if (payload_len) {
        memcpy(
            buf + SENTRY_CRASH_IPC_MESSAGE_HEADER_SIZE, payload, payload_len);
    }

    *out_buf = buf;
    *out_len = total_len;
    return SENTRY_CRASH_IPC_MESSAGE_OK;
}

sentry_crash_ipc_message_result_t
sentry__crash_ipc_message_decode(
    const char *buf, size_t buf_len, sentry_crash_ipc_message_t *message)
{
    if (!buf || !message) {
        return SENTRY_CRASH_IPC_MESSAGE_INVALID;
    }
    if (buf_len < SENTRY_CRASH_IPC_MESSAGE_PREFIX_SIZE) {
        return SENTRY_CRASH_IPC_MESSAGE_PARTIAL;
    }

    uint32_t message_len = read_u32_le(buf);
    if (message_len > SENTRY_CRASH_IPC_MESSAGE_MAX_LEN) {
        return SENTRY_CRASH_IPC_MESSAGE_OVERSIZED;
    }
    if (message_len < SENTRY_CRASH_IPC_MESSAGE_MIN_LEN) {
        return SENTRY_CRASH_IPC_MESSAGE_INVALID;
    }
#if SIZE_MAX <= UINT32_MAX
    if (message_len > SIZE_MAX - SENTRY_CRASH_IPC_MESSAGE_PREFIX_SIZE) {
        return SENTRY_CRASH_IPC_MESSAGE_OVERSIZED;
    }
#endif

    size_t total_len
        = SENTRY_CRASH_IPC_MESSAGE_PREFIX_SIZE + (size_t)message_len;
    if (buf_len < total_len) {
        return SENTRY_CRASH_IPC_MESSAGE_PARTIAL;
    }
    if (buf_len > total_len) {
        return SENTRY_CRASH_IPC_MESSAGE_INVALID;
    }

    uint16_t type = read_u16_le(buf + 4);
    if (!sentry__crash_ipc_message_type_is_known(type)) {
        return SENTRY_CRASH_IPC_MESSAGE_UNKNOWN_TYPE;
    }

    message->type = type;
    message->flags = read_u16_le(buf + 6);
    message->sequence = read_u64_le(buf + 8);
    message->payload = buf + SENTRY_CRASH_IPC_MESSAGE_HEADER_SIZE;
    message->payload_len = message_len - SENTRY_CRASH_IPC_MESSAGE_MIN_LEN;
    return SENTRY_CRASH_IPC_MESSAGE_OK;
}

#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)

#    include <errno.h>
#    include <fcntl.h>
#    include <pthread.h>
#    include <sched.h>
#    include <stdlib.h>
#    include <sys/file.h>
#    include <sys/socket.h>
#    include <sys/stat.h>
#    include <sys/syscall.h>
#    include <unistd.h>

#    if defined(SENTRY_PLATFORM_ANDROID)
#        include <android/api-level.h>
#    endif

#    ifndef MFD_CLOEXEC
#        define MFD_CLOEXEC 0x0001U
#    endif

int
sentry__crash_ipc_create_memfd(void)
{
#    ifdef SYS_memfd_create
    return (int)syscall(SYS_memfd_create, "sentry-crash", MFD_CLOEXEC);
#    else
    errno = ENOSYS;
    return -1;
#    endif
}

static void
init_lock(sentry_crash_ipc_t *ipc)
{
    if (ipc->init_mutex) {
        sentry__mutex_lock(ipc->init_mutex);
    }
}

static void
init_unlock(sentry_crash_ipc_t *ipc)
{
    if (ipc->init_mutex) {
        sentry__mutex_unlock(ipc->init_mutex);
    }
}

#    if defined(SENTRY_PLATFORM_ANDROID)
// Bionic implements neither shm_open() nor sem_open(). Map a file in the
// database directory instead.
static int
shm_create(sentry_crash_ipc_t *ipc)
{
    return open(ipc->shm_name, O_CREAT | O_RDWR | O_EXCL | O_CLOEXEC, 0600);
}

static int
shm_reopen(sentry_crash_ipc_t *ipc)
{
    return open(ipc->shm_name, O_RDWR | O_CLOEXEC);
}

static void
shm_remove(sentry_crash_ipc_t *ipc)
{
    unlink(ipc->shm_name);
}

int
sentry__crash_ipc_create_shm_file(const char *dir)
{
    char path[SENTRY_CRASH_MAX_PATH];
    int len = snprintf(path, sizeof(path), "%s/.sentry-shm-XXXXXX", dir);
    if (len < 0 || (size_t)len >= sizeof(path)) {
        return -1;
    }
    int fd = mkstemp(path);
    if (fd < 0) {
        return -1;
    }
    unlink(path);
    // a sparse file raises SIGBUS on write when the disk is full
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0
        || posix_fallocate(fd, 0, SENTRY_CRASH_SHM_SIZE) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}
#    else
static int
shm_create(sentry_crash_ipc_t *ipc)
{
    // shm_open() memory raises SIGBUS on write when /dev/shm is full
    int fd = sentry__crash_ipc_create_memfd();
    if (fd >= 0) {
        ipc->shm_name[0] = '\0';
        return fd;
    }
    return shm_open(ipc->shm_name, O_CREAT | O_RDWR | O_EXCL, 0600);
}

static int
shm_reopen(sentry_crash_ipc_t *ipc)
{
    return shm_open(ipc->shm_name, O_RDWR, 0600);
}

static void
shm_remove(sentry_crash_ipc_t *ipc)
{
    shm_unlink(ipc->shm_name);
}
#    endif

/**
 * Creates what was not handed over (-1): the shared memory, or reuses that
 * named by `ipc->shm_name`, and the notification and message fds.
 */
static sentry_crash_ipc_t *
init_app(sentry_crash_ipc_t *ipc, int shm_fd, int notify_fd, int ready_fd,
    int message_fd)
{
    ipc->is_daemon = false;
    ipc->shm_fd = shm_fd;
    ipc->notify_fd = notify_fd;
    ipc->ready_fd = ready_fd;
    ipc->message_fd[0] = message_fd;
    ipc->message_fd[1] = -1;

    // Acquire exclusive access during initialization
    init_lock(ipc);

    // Try to create or open shared memory
    bool shm_exists = false;
    if (ipc->shm_fd < 0) {
        ipc->shm_fd = shm_create(ipc);
    }
    if (ipc->shm_fd < 0 && errno == EEXIST) {
        // Shared memory already exists - reuse it
        shm_exists = true;
        ipc->shm_fd = shm_reopen(ipc);
    }

    if (ipc->shm_fd < 0) {
        SENTRY_WARNF("failed to open shared memory: %s", strerror(errno));
        goto fail;
    }

    // Verify and resize shared memory (both new and existing)
    if (shm_exists) {
        // Check if existing shared memory has correct size
        struct stat st;
        if (fstat(ipc->shm_fd, &st) < 0) {
            SENTRY_WARNF("failed to stat shared memory: %s", strerror(errno));
            goto fail;
        }
        if (st.st_size != SENTRY_CRASH_SHM_SIZE) {
            // Existing shm has wrong size, resize it
            if (ftruncate(ipc->shm_fd, SENTRY_CRASH_SHM_SIZE) < 0) {
                SENTRY_WARNF("failed to resize existing shared memory: %s",
                    strerror(errno));
                goto fail;
            }
        }
    } else {
        // New shared memory, set size
        if (ftruncate(ipc->shm_fd, SENTRY_CRASH_SHM_SIZE) < 0) {
            SENTRY_WARNF("failed to resize shared memory: %s", strerror(errno));
            goto fail;
        }
    }

    // Map shared memory
    ipc->shmem = mmap(NULL, SENTRY_CRASH_SHM_SIZE, PROT_READ | PROT_WRITE,
        MAP_SHARED, ipc->shm_fd, 0);
    if (ipc->shmem == MAP_FAILED) {
        SENTRY_WARNF("failed to map shared memory: %s", strerror(errno));
        ipc->shmem = NULL;
        goto fail;
    }

    // Create eventfd for crash notifications
    if (ipc->notify_fd < 0) {
        ipc->notify_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (ipc->notify_fd < 0) {
            SENTRY_WARNF("failed to create eventfd: %s", strerror(errno));
            goto fail;
        }
    }

    // Create eventfd for daemon ready signal
    if (ipc->ready_fd < 0) {
        ipc->ready_fd = eventfd(0, EFD_CLOEXEC);
        if (ipc->ready_fd < 0) {
            SENTRY_WARNF("failed to create ready eventfd: %s", strerror(errno));
            goto fail;
        }
    }

    if (ipc->message_fd[0] < 0
        && socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ipc->message_fd)
            < 0) {
        SENTRY_WARNF(
            "failed to create message socketpair: %s", strerror(errno));
        goto fail;
    }

    struct timeval send_timeout
        = { SENTRY_CRASH_IPC_SEND_TIMEOUT_MS / 1000, 0 };
    setsockopt(ipc->message_fd[0], SOL_SOCKET, SO_SNDTIMEO, &send_timeout,
        sizeof(send_timeout));

    // Initialize shared memory only if newly created
    if (!shm_exists) {
        sentry__crash_context_init(ipc->shmem);
    }

    // Release exclusive access after initialization
    init_unlock(ipc);

    SENTRY_DEBUGF("initialized crash IPC (shm=%s, notify_fd=%d)", ipc->shm_name,
        ipc->notify_fd);

    return ipc;

fail:
    if (ipc->message_fd[0] >= 0) {
        close(ipc->message_fd[0]);
    }
    if (ipc->message_fd[1] >= 0) {
        close(ipc->message_fd[1]);
    }
    if (ipc->ready_fd >= 0) {
        close(ipc->ready_fd);
    }
    if (ipc->notify_fd >= 0) {
        close(ipc->notify_fd);
    }
    if (ipc->shmem) {
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
    }
    if (ipc->shm_fd >= 0) {
        close(ipc->shm_fd);
        if (!shm_exists) {
            sentry__crash_ipc_unlink(ipc);
        }
    }
    init_unlock(ipc);
    sentry_free(ipc);
    return NULL;
}

#    if defined(SENTRY_PLATFORM_ANDROID)
sentry_crash_ipc_t *
sentry__crash_ipc_init_app(
    const char *database_path, sentry_mutex_t *init_mutex)
{
    if (!database_path || !database_path[0]) {
        SENTRY_WARN("Android crash IPC requires a database path");
        return NULL;
    }

    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        return NULL;
    }
    ipc->init_mutex = init_mutex;

    uint64_t tid = (uint64_t)pthread_self();
    uint32_t id = (uint32_t)((getpid() ^ (tid & 0xFFFFFFFF)) & 0xFFFFFFFF);
    snprintf(ipc->shm_name, sizeof(ipc->shm_name), "%s/.sentry-shm-%08x",
        database_path, id);

    return init_app(ipc, -1, -1, -1, -1);
}

sentry_crash_ipc_t *
sentry__crash_ipc_init_app_with_fds(int shm_fd, int notify_fd, int ready_fd,
    int message_fd, sentry_mutex_t *init_mutex)
{
    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        close(shm_fd);
        close(notify_fd);
        close(ready_fd);
        close(message_fd);
        return NULL;
    }
    ipc->init_mutex = init_mutex;
    // the crash service attaches after the app has started
    ipc->awaiting_ready = 1;
    // below API 29, the app receives the service connection on its main thread
    ipc->attach_on_main_thread = android_get_device_api_level() < 29;

    return init_app(ipc, shm_fd, notify_fd, ready_fd, message_fd);
}

bool
sentry__crash_ipc_reattach(
    sentry_crash_ipc_t *ipc, int notify_fd, int ready_fd, int message_fd)
{
    bool reattached = false;
    if (ipc && !ipc->is_daemon
        && sentry__atomic_fetch(&ipc->shmem->state)
            == SENTRY_CRASH_STATE_READY) {
        // stop new frames, and let one in flight finish
        sentry__atomic_store(&ipc->message_failed, 1);
        while (!sentry__atomic_compare_swap(&ipc->writing, 0, 1)) {
            sched_yield();
        }
        // in place, so that the crash handler never reads a closed fd
        reattached = dup3(notify_fd, ipc->notify_fd, O_CLOEXEC) >= 0
            && dup3(ready_fd, ipc->ready_fd, O_CLOEXEC) >= 0
            && dup3(message_fd, ipc->message_fd[0], O_CLOEXEC) >= 0;
        if (reattached) {
            struct timeval send_timeout
                = { SENTRY_CRASH_IPC_SEND_TIMEOUT_MS / 1000, 0 };
            setsockopt(ipc->message_fd[0], SOL_SOCKET, SO_SNDTIMEO,
                &send_timeout, sizeof(send_timeout));
            // a new daemon starts at a snapshot with sequence 1
            ipc->sequence = 0;
            sentry_free(ipc->torn_frame);
            ipc->torn_frame = NULL;
            sentry__atomic_store(&ipc->stalled, 0);
            sentry__atomic_store(&ipc->awaiting_ready, 1);
            sentry__atomic_store(&ipc->message_failed, 0);
        }
        sentry__atomic_store(&ipc->writing, 0);
    }
    close(notify_fd);
    close(ready_fd);
    close(message_fd);
    return reattached;
}
#    else
sentry_crash_ipc_t *
sentry__crash_ipc_init_app(sentry_mutex_t *init_mutex)
{
    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        return NULL;
    }
    ipc->init_mutex = init_mutex; // Use provided mutex (managed by backend)

    // Create shared memory with unique name based on PID and thread ID
    // macOS has a 31-character limit for POSIX shared memory names (PSEMNAMLEN)
    // Format: /s-{8_hex_chars} = 11 chars total (well under 31 limit)
    // We mix PID and TID to create a unique 32-bit identifier, allowing
    // multiple sentry_init() calls from different threads in the same process.
    uint64_t tid = (uint64_t)pthread_self();
    uint32_t id = (uint32_t)((getpid() ^ (tid & 0xFFFFFFFF)) & 0xFFFFFFFF);
    snprintf(ipc->shm_name, sizeof(ipc->shm_name), "/s-%08x", id);

    return init_app(ipc, -1, -1, -1, -1);
}
#    endif

sentry_crash_ipc_t *
sentry__crash_ipc_init_daemon(pid_t app_pid, uint64_t app_tid,
    int notify_eventfd, int ready_eventfd, int shm_fd, int message_fd)
{
    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        close(shm_fd);
        return NULL;
    }
    ipc->is_daemon = true;
    ipc->message_fd[0] = -1;
    ipc->message_fd[1] = message_fd;
    fcntl(message_fd, F_SETFD, FD_CLOEXEC);

    // Shared memory is handed over open, its name is only needed to unlink it
    // Must match the format in sentry__crash_ipc_init_app
    uint32_t id = (uint32_t)((app_pid ^ (app_tid & 0xFFFFFFFF)) & 0xFFFFFFFF);
    ipc->shm_fd = shm_fd;
#    if !defined(SENTRY_PLATFORM_ANDROID)
    snprintf(ipc->shm_name, sizeof(ipc->shm_name), "/s-%08x", id);
#    endif

    // Map shared memory
    ipc->shmem = mmap(NULL, SENTRY_CRASH_SHM_SIZE, PROT_READ | PROT_WRITE,
        MAP_SHARED, ipc->shm_fd, 0);
    if (ipc->shmem == MAP_FAILED) {
        SENTRY_WARNF(
            "daemon: failed to map shared memory: %s", strerror(errno));
        close(ipc->shm_fd);
        sentry_free(ipc);
        return NULL;
    }

    // Validate shared memory
    if (ipc->shmem->magic != SENTRY_CRASH_MAGIC) {
        SENTRY_WARN("daemon: invalid shared memory magic");
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
        close(ipc->shm_fd);
        sentry_free(ipc);
        return NULL;
    }

#    if defined(SENTRY_PLATFORM_ANDROID)
    if (ipc->shmem->database_path[0]) {
        snprintf(ipc->shm_name, sizeof(ipc->shm_name), "%s/.sentry-shm-%08x",
            ipc->shmem->database_path, id);
    }
#    endif

    // Eventfds are inherited from parent after fork - assign them
    ipc->notify_fd = notify_eventfd;
    ipc->ready_fd = ready_eventfd;

    SENTRY_DEBUGF("daemon: attached to crash IPC (shm=%s, notify_fd=%d, "
                  "ready_notify_fd=%d)",
        ipc->shm_name, notify_eventfd, ready_eventfd);

    return ipc;
}

static bool
notify_fallback(sentry_crash_ipc_t *ipc)
{
    if (!ipc || ipc->notify_fd < 0) {
        return false;
    }

    // an eventfd takes writes without a reader, so check for an exited daemon
    if (ipc->daemon_pid > 0 && waitpid(ipc->daemon_pid, NULL, WNOHANG) != 0) {
        return false;
    }

    // a pipe without a reader would raise SIGPIPE, the daemon is gone
    struct pollfd pfd = { .fd = ipc->notify_fd, .events = POLLOUT };
    if (poll(&pfd, 1, 0) == 1 && (pfd.revents & (POLLERR | POLLHUP))) {
        return false;
    }

    // Write to eventfd to wake up daemon
    // This is signal-safe
    uint64_t val = 1;
    ssize_t written = write(ipc->notify_fd, &val, sizeof(val));
    return written == (ssize_t)sizeof(val);
}

bool
sentry__crash_ipc_wait(sentry_crash_ipc_t *ipc, int timeout_ms)
{
    if (!ipc || ipc->notify_fd < 0) {
        return false;
    }

    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(ipc->notify_fd, &readfds);

    struct timeval timeout;
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    int ret = select(ipc->notify_fd + 1, &readfds, NULL, NULL,
        timeout_ms >= 0 ? &timeout : NULL);

    if (ret > 0 && FD_ISSET(ipc->notify_fd, &readfds)) {
        uint64_t val;
        ssize_t result = read(ipc->notify_fd, &val, sizeof(val));
        if (result < 0) {
            SENTRY_WARN("Failed to read from notify_fd");
        }
        return true;
    }

    return false;
}

void
sentry__crash_ipc_unlink(sentry_crash_ipc_t *ipc)
{
    if (ipc && ipc->shm_name[0]) {
        shm_remove(ipc);
    }
}

void
sentry__crash_ipc_free(sentry_crash_ipc_t *ipc)
{
    if (!ipc) {
        return;
    }

    sentry_free(ipc->message_buf);
    sentry_free(ipc->torn_frame);
    sentry__crash_scope_free(&ipc->scope);

    if (ipc->shmem && ipc->shmem != MAP_FAILED) {
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
    }

    if (ipc->shm_fd >= 0) {
        close(ipc->shm_fd);
    }

    if (!ipc->is_daemon) {
        sentry__crash_ipc_unlink(ipc);
    }

    if (ipc->notify_fd >= 0) {
        close(ipc->notify_fd);
    }

    if (ipc->ready_fd >= 0) {
        close(ipc->ready_fd);
    }

    if (ipc->message_fd[0] >= 0) {
        close(ipc->message_fd[0]);
    }
    if (ipc->message_fd[1] >= 0) {
        close(ipc->message_fd[1]);
    }

    sentry_free(ipc);
}

#elif defined(SENTRY_PLATFORM_MACOS)

#    include <errno.h>
#    include <fcntl.h>
#    include <pthread.h>
#    include <stdlib.h>
#    include <sys/file.h>
#    include <sys/socket.h>
#    include <sys/stat.h>
#    include <unistd.h>

sentry_crash_ipc_t *
sentry__crash_ipc_init_app(sentry_mutex_t *init_mutex)
{
    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        return NULL;
    }
    ipc->is_daemon = false;
    ipc->init_mutex = init_mutex;
    ipc->message_fd[0] = -1;
    ipc->message_fd[1] = -1;

    // Build a file path for shared memory using the system temp directory.
    // Unlike shm_open(), regular files in $TMPDIR work inside App Sandbox.
    // $TMPDIR is per-app in sandbox (e.g. .../Containers/.../T/).
    // The PID and thread ID together are unique among live processes, so a
    // file that already exists was left behind by one that is gone.
    uint64_t tid = (uint64_t)pthread_self();
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir) {
        tmpdir = "/tmp";
    }
    snprintf(ipc->shm_path, sizeof(ipc->shm_path),
        "%s/.sentry-shm-%d-%016" PRIx64, tmpdir, (int)getpid(), tid);

    // Acquire mutex for exclusive access during initialization
    if (ipc->init_mutex) {
        sentry__mutex_lock(ipc->init_mutex);
    }

    // Use file-backed shared memory (sandbox-safe, no shm_open)
    bool shm_exists = false;
    ipc->shm_fd = open(ipc->shm_path, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (ipc->shm_fd < 0 && errno == EEXIST) {
        shm_exists = true;
        ipc->shm_fd = open(ipc->shm_path, O_RDWR, 0600);
    }

    if (ipc->shm_fd < 0) {
        SENTRY_WARNF("failed to open shared memory file: %s", strerror(errno));
        if (ipc->init_mutex) {
            sentry__mutex_unlock(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Verify and resize shared memory (both new and existing)
    if (shm_exists) {
        struct stat st;
        if (fstat(ipc->shm_fd, &st) < 0) {
            SENTRY_WARNF(
                "failed to stat shared memory file: %s", strerror(errno));
            close(ipc->shm_fd);
            if (ipc->init_mutex) {
                sentry__mutex_unlock(ipc->init_mutex);
            }
            sentry_free(ipc);
            return NULL;
        }
        if (st.st_size != SENTRY_CRASH_SHM_SIZE) {
            if (ftruncate(ipc->shm_fd, SENTRY_CRASH_SHM_SIZE) < 0) {
                SENTRY_WARNF(
                    "failed to resize shared memory file: %s", strerror(errno));
                close(ipc->shm_fd);
                if (ipc->init_mutex) {
                    sentry__mutex_unlock(ipc->init_mutex);
                }
                sentry_free(ipc);
                return NULL;
            }
        }
    } else {
        if (ftruncate(ipc->shm_fd, SENTRY_CRASH_SHM_SIZE) < 0) {
            SENTRY_WARNF(
                "failed to resize shared memory file: %s", strerror(errno));
            close(ipc->shm_fd);
            unlink(ipc->shm_path);
            if (ipc->init_mutex) {
                sentry__mutex_unlock(ipc->init_mutex);
            }
            sentry_free(ipc);
            return NULL;
        }
    }

    ipc->shmem = mmap(NULL, SENTRY_CRASH_SHM_SIZE, PROT_READ | PROT_WRITE,
        MAP_SHARED, ipc->shm_fd, 0);
    if (ipc->shmem == MAP_FAILED) {
        SENTRY_WARNF("failed to map shared memory: %s", strerror(errno));
        close(ipc->shm_fd);
        if (!shm_exists) {
            unlink(ipc->shm_path);
        }
        if (ipc->init_mutex) {
            sentry__mutex_unlock(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Create pipe for crash notifications (works across fork/posix_spawn)
    if (pipe(ipc->notify_pipe) < 0) {
        SENTRY_WARNF("failed to create notification pipe: %s", strerror(errno));
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
        close(ipc->shm_fd);
        if (!shm_exists) {
            unlink(ipc->shm_path);
        }
        if (ipc->init_mutex) {
            sentry__mutex_unlock(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Make write end non-blocking for signal-safe writes
    fcntl(ipc->notify_pipe[1], F_SETFL, O_NONBLOCK);
    // Return EPIPE instead of raising SIGPIPE when the daemon is gone
    fcntl(ipc->notify_pipe[1], F_SETNOSIGPIPE, 1);

    // Create pipe for daemon ready signal
    if (pipe(ipc->ready_pipe) < 0) {
        SENTRY_WARNF("failed to create ready pipe: %s", strerror(errno));
        close(ipc->notify_pipe[0]);
        close(ipc->notify_pipe[1]);
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
        close(ipc->shm_fd);
        if (!shm_exists) {
            unlink(ipc->shm_path);
        }
        if (ipc->init_mutex) {
            sentry__mutex_unlock(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc->message_fd) < 0) {
        SENTRY_WARNF(
            "failed to create message socketpair: %s", strerror(errno));
        close(ipc->ready_pipe[0]);
        close(ipc->ready_pipe[1]);
        close(ipc->notify_pipe[0]);
        close(ipc->notify_pipe[1]);
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
        close(ipc->shm_fd);
        if (!shm_exists) {
            unlink(ipc->shm_path);
        }
        if (ipc->init_mutex) {
            sentry__mutex_unlock(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }
    int no_sigpipe = 1;
    setsockopt(ipc->message_fd[0], SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe,
        sizeof(no_sigpipe));
    struct timeval send_timeout
        = { SENTRY_CRASH_IPC_SEND_TIMEOUT_MS / 1000, 0 };
    setsockopt(ipc->message_fd[0], SOL_SOCKET, SO_SNDTIMEO, &send_timeout,
        sizeof(send_timeout));
    fcntl(ipc->message_fd[0], F_SETFD, FD_CLOEXEC);
    fcntl(ipc->message_fd[1], F_SETFD, FD_CLOEXEC);

    // Reset even a file that already existed: whatever state it holds is a
    // stale one, and a crash would not be captured if it is not READY.
    sentry__crash_context_init(ipc->shmem);

    if (ipc->init_mutex) {
        sentry__mutex_unlock(ipc->init_mutex);
    }

    SENTRY_DEBUGF("initialized crash IPC (shm=%s, pipe=%d/%d)", ipc->shm_path,
        ipc->notify_pipe[0], ipc->notify_pipe[1]);

    return ipc;
}

sentry_crash_ipc_t *
sentry__crash_ipc_init_daemon(pid_t app_pid, uint64_t app_tid,
    int notify_pipe_read, int ready_pipe_write, int shm_fd, int message_fd)
{
    (void)app_pid;
    (void)app_tid;

    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        return NULL;
    }
    ipc->is_daemon = true;
    ipc->message_fd[0] = -1;
    ipc->message_fd[1] = message_fd;
    fcntl(message_fd, F_SETFD, FD_CLOEXEC);

    // Use the inherited shm_fd directly (no shm_open needed, sandbox-safe)
    ipc->shm_fd = shm_fd;
    // Its path is only needed to unlink the file when the daemon finishes
    if (fcntl(ipc->shm_fd, F_GETPATH, ipc->shm_path) < 0) {
        ipc->shm_path[0] = '\0';
    }
    ipc->shmem = mmap(NULL, SENTRY_CRASH_SHM_SIZE, PROT_READ | PROT_WRITE,
        MAP_SHARED, ipc->shm_fd, 0);
    if (ipc->shmem == MAP_FAILED) {
        SENTRY_WARNF(
            "daemon: failed to map shared memory: %s", strerror(errno));
        close(ipc->shm_fd);
        sentry_free(ipc);
        return NULL;
    }

    if (ipc->shmem->magic != SENTRY_CRASH_MAGIC) {
        SENTRY_WARN("daemon: invalid shared memory magic");
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
        close(ipc->shm_fd);
        sentry_free(ipc);
        return NULL;
    }

    // Pipes and shm_fd are inherited from parent via posix_spawn
    ipc->notify_pipe[0] = notify_pipe_read;
    ipc->notify_pipe[1] = -1;
    ipc->ready_pipe[0] = -1;
    ipc->ready_pipe[1] = ready_pipe_write;

    SENTRY_DEBUGF("daemon: attached to crash IPC (shm_fd=%d, notify_pipe=%d, "
                  "ready_pipe=%d)",
        shm_fd, notify_pipe_read, ready_pipe_write);

    return ipc;
}

static bool
notify_fallback(sentry_crash_ipc_t *ipc)
{
    if (!ipc) {
        return false;
    }

    // Write byte to pipe (signal-safe)
    char byte = 1;
    return write(ipc->notify_pipe[1], &byte, 1) == 1;
}

bool
sentry__crash_ipc_wait(sentry_crash_ipc_t *ipc, int timeout_ms)
{
    if (!ipc) {
        return false;
    }

    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(ipc->notify_pipe[0], &readfds);

    struct timeval timeout;
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    int result = select(ipc->notify_pipe[0] + 1, &readfds, NULL, NULL,
        timeout_ms >= 0 ? &timeout : NULL);

    if (result > 0) {
        // Read and discard the byte
        char byte;
        read(ipc->notify_pipe[0], &byte, 1);
        return true;
    }

    return false;
}

void
sentry__crash_ipc_unlink(sentry_crash_ipc_t *ipc)
{
    if (ipc && ipc->shm_path[0]) {
        unlink(ipc->shm_path);
    }
}

void
sentry__crash_ipc_free(sentry_crash_ipc_t *ipc)
{
    if (!ipc) {
        return;
    }

    sentry_free(ipc->message_buf);
    sentry_free(ipc->torn_frame);
    sentry__crash_scope_free(&ipc->scope);

    if (ipc->shmem && ipc->shmem != MAP_FAILED) {
        munmap(ipc->shmem, SENTRY_CRASH_SHM_SIZE);
    }

    if (ipc->shm_fd >= 0) {
        close(ipc->shm_fd);
    }

    // Close pipes
    if (ipc->notify_pipe[0] >= 0) {
        close(ipc->notify_pipe[0]);
    }
    if (ipc->notify_pipe[1] >= 0) {
        close(ipc->notify_pipe[1]);
    }

    // Close ready pipes
    if (ipc->ready_pipe[0] >= 0) {
        close(ipc->ready_pipe[0]);
    }
    if (ipc->ready_pipe[1] >= 0) {
        close(ipc->ready_pipe[1]);
    }

    if (ipc->message_fd[0] >= 0) {
        close(ipc->message_fd[0]);
    }
    if (ipc->message_fd[1] >= 0) {
        close(ipc->message_fd[1]);
    }

    if (!ipc->is_daemon) {
        sentry__crash_ipc_unlink(ipc);
    }

    sentry_free(ipc);
}

#elif defined(SENTRY_PLATFORM_WINDOWS)

// a named pipe, because CreatePipe handles can't be overlapped
static bool
create_message_pipe(sentry_crash_ipc_t *ipc)
{
    uint64_t id = 0;
    sentry__getrandom(&id, sizeof(id));
    wchar_t name[SENTRY_CRASH_IPC_NAME_SIZE];
    swprintf(name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"\\\\.\\pipe\\sentry-crash-%lu-%llx", GetCurrentProcessId(), id);
    HANDLE write_handle = CreateNamedPipeW(name,
        PIPE_ACCESS_OUTBOUND | FILE_FLAG_OVERLAPPED
            | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1,
        SENTRY_CRASH_IPC_PIPE_SIZE, 0, 0, NULL);
    if (write_handle == INVALID_HANDLE_VALUE) {
        return false;
    }

    SECURITY_ATTRIBUTES pipe_attrs;
    ZeroMemory(&pipe_attrs, sizeof(pipe_attrs));
    pipe_attrs.nLength = sizeof(pipe_attrs);
    pipe_attrs.bInheritHandle = TRUE;
    HANDLE read_handle = CreateFileW(
        name, GENERIC_READ, 0, &pipe_attrs, OPEN_EXISTING, 0, NULL);
    if (read_handle == INVALID_HANDLE_VALUE) {
        DWORD error = GetLastError();
        CloseHandle(write_handle);
        SetLastError(error);
        return false;
    }
    HANDLE write_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!write_event) {
        DWORD error = GetLastError();
        CloseHandle(read_handle);
        CloseHandle(write_handle);
        SetLastError(error);
        return false;
    }
    ipc->message_read_handle = read_handle;
    ipc->message_write_handle = write_handle;
    ipc->message_write.hEvent = write_event;
    return true;
}

sentry_crash_ipc_t *
sentry__crash_ipc_init_app(HANDLE init_mutex)
{
    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        return NULL;
    }
    ipc->is_daemon = false;
    ipc->init_mutex = init_mutex; // Use provided mutex (managed by backend)

    // Create named shared memory with unique name based on PID and thread ID
    uint64_t tid = sentry__current_tid();
    swprintf(ipc->shm_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrash-%lu-%llx", GetCurrentProcessId(), tid);

    // Log the shared memory name
    char *shm_name_utf8 = sentry__string_from_wstr(ipc->shm_name);
    if (shm_name_utf8) {
        SENTRY_DEBUGF("APP: Creating shared memory: %s", shm_name_utf8);
        sentry_free(shm_name_utf8);
    }

    // Acquire mutex for exclusive access during initialization
    if (ipc->init_mutex) {
        DWORD result = WaitForSingleObject(ipc->init_mutex, INFINITE);
        if (result != WAIT_OBJECT_0) {
            SENTRY_WARNF(
                "failed to acquire initialization mutex: %lu", GetLastError());
            sentry_free(ipc);
            return NULL;
        }
    }

    // Try to create or open shared memory
    bool shm_exists = false;
    ipc->shm_handle = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL,
        PAGE_READWRITE, 0, SENTRY_CRASH_SHM_SIZE, ipc->shm_name);
    if (!ipc->shm_handle) {
        SENTRY_WARNF("failed to create shared memory: %lu", GetLastError());
        if (ipc->init_mutex) {
            ReleaseMutex(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Check if shared memory already existed
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        shm_exists = true;
    }

    ipc->shmem = MapViewOfFile(
        ipc->shm_handle, FILE_MAP_ALL_ACCESS, 0, 0, SENTRY_CRASH_SHM_SIZE);
    if (!ipc->shmem) {
        SENTRY_WARNF("failed to map shared memory: %lu", GetLastError());
        CloseHandle(ipc->shm_handle);
        if (ipc->init_mutex) {
            ReleaseMutex(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Create named event for notifications (using PID and thread ID)
    swprintf(ipc->event_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrashEvent-%lu-%llx", GetCurrentProcessId(), tid);

    // Log the event name
    char *event_name_utf8 = sentry__string_from_wstr(ipc->event_name);
    if (event_name_utf8) {
        SENTRY_DEBUGF("APP: Creating event: %s", event_name_utf8);
        sentry_free(event_name_utf8);
    }

    ipc->event_handle = CreateEventW(NULL, FALSE, FALSE, ipc->event_name);
    if (!ipc->event_handle) {
        SENTRY_WARNF("failed to create event: %lu", GetLastError());
        UnmapViewOfFile(ipc->shmem);
        CloseHandle(ipc->shm_handle);
        if (ipc->init_mutex) {
            ReleaseMutex(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Create ready event for daemon to signal when it's initialized (using PID
    // and thread ID)
    swprintf(ipc->ready_event_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrashReady-%lu-%llx", GetCurrentProcessId(), tid);
    ipc->ready_event_handle = CreateEventW(
        NULL, TRUE, FALSE, ipc->ready_event_name); // Manual-reset
    if (!ipc->ready_event_handle) {
        SENTRY_WARNF("failed to create ready event: %lu", GetLastError());
        CloseHandle(ipc->event_handle);
        UnmapViewOfFile(ipc->shmem);
        CloseHandle(ipc->shm_handle);
        if (ipc->init_mutex) {
            ReleaseMutex(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    if (!create_message_pipe(ipc)) {
        SENTRY_WARNF("failed to create message pipe: %lu", GetLastError());
        CloseHandle(ipc->ready_event_handle);
        CloseHandle(ipc->event_handle);
        UnmapViewOfFile(ipc->shmem);
        CloseHandle(ipc->shm_handle);
        if (ipc->init_mutex) {
            ReleaseMutex(ipc->init_mutex);
        }
        sentry_free(ipc);
        return NULL;
    }

    // Initialize shared memory only if newly created
    if (!shm_exists) {
        sentry__crash_context_init(ipc->shmem);
    }

    // Release mutex after initialization
    if (ipc->init_mutex) {
        ReleaseMutex(ipc->init_mutex);
    }

    SENTRY_DEBUG("initialized crash IPC");

    return ipc;
}

sentry_crash_ipc_t *
sentry__crash_ipc_init_daemon(pid_t app_pid, uint64_t app_tid,
    HANDLE event_handle, HANDLE ready_event_handle, HANDLE message_read_handle)
{
    // On Windows, we open events by name, so handles from parent are not used
    // (handles are per-process and cannot be directly inherited)
    (void)event_handle;
    (void)ready_event_handle;

    sentry_crash_ipc_t *ipc = SENTRY_MAKE(sentry_crash_ipc_t);
    if (!ipc) {
        return NULL;
    }
    ipc->is_daemon = true;
    ipc->message_read_handle = message_read_handle;
    SetHandleInformation(message_read_handle, HANDLE_FLAG_INHERIT, 0);

    // Open existing shared memory (using PID and thread ID)
    swprintf(ipc->shm_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrash-%lu-%llx", (unsigned long)app_pid, app_tid);

    ipc->shm_handle
        = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, ipc->shm_name);
    if (!ipc->shm_handle) {
        SENTRY_WARNF(
            "daemon: failed to open shared memory: %lu", GetLastError());
        sentry_free(ipc);
        return NULL;
    }

    ipc->shmem = MapViewOfFile(
        ipc->shm_handle, FILE_MAP_ALL_ACCESS, 0, 0, SENTRY_CRASH_SHM_SIZE);
    if (!ipc->shmem) {
        SENTRY_WARNF(
            "daemon: failed to map shared memory: %lu", GetLastError());
        CloseHandle(ipc->shm_handle);
        sentry_free(ipc);
        return NULL;
    }

    if (ipc->shmem->magic != SENTRY_CRASH_MAGIC) {
        SENTRY_WARN("daemon: invalid shared memory magic");
        UnmapViewOfFile(ipc->shmem);
        CloseHandle(ipc->shm_handle);
        sentry_free(ipc);
        return NULL;
    }

    // Open existing event (using PID and thread ID)
    swprintf(ipc->event_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrashEvent-%lu-%llx", (unsigned long)app_pid, app_tid);

    ipc->event_handle = OpenEventW(SYNCHRONIZE, FALSE, ipc->event_name);
    if (!ipc->event_handle) {
        SENTRY_WARNF("daemon: failed to open event: %lu", GetLastError());
        UnmapViewOfFile(ipc->shmem);
        CloseHandle(ipc->shm_handle);
        sentry_free(ipc);
        return NULL;
    }

    // Open ready event to signal when daemon is initialized (using PID and
    // thread ID)
    swprintf(ipc->ready_event_name, SENTRY_CRASH_IPC_NAME_SIZE,
        L"Local\\SentryCrashReady-%lu-%llx", (unsigned long)app_pid, app_tid);
    ipc->ready_event_handle
        = OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc->ready_event_name);
    if (!ipc->ready_event_handle) {
        SENTRY_WARNF("daemon: failed to open ready event: %lu", GetLastError());
        CloseHandle(ipc->event_handle);
        UnmapViewOfFile(ipc->shmem);
        CloseHandle(ipc->shm_handle);
        sentry_free(ipc);
        return NULL;
    }

    SENTRY_DEBUG("daemon: attached to crash IPC");

    return ipc;
}

static bool
notify_fallback(sentry_crash_ipc_t *ipc)
{
    if (!ipc || !ipc->event_handle) {
        // No logging - called from signal handler/exception filter
        return false;
    }

    // SetEvent is safe to call from exception filter
    // Ignore errors silently - we're crashing anyway
    SetEvent(ipc->event_handle);
    return true;
}

bool
sentry__crash_ipc_wait(sentry_crash_ipc_t *ipc, int timeout_ms)
{
    if (!ipc || !ipc->event_handle) {
        SENTRY_WARN("crash_ipc_wait: ipc or event_handle is NULL");
        return false;
    }

    DWORD timeout = (timeout_ms >= 0) ? (DWORD)timeout_ms : INFINITE;
    DWORD result = WaitForSingleObject(ipc->event_handle, timeout);

    if (result == WAIT_OBJECT_0) {
        return true;
    } else if (result == WAIT_TIMEOUT) {
        return false;
    } else {
        SENTRY_WARNF("crash_ipc_wait: unexpected result %lu, error %lu", result,
            GetLastError());
        return false;
    }
}

void
sentry__crash_ipc_unlink(sentry_crash_ipc_t *ipc)
{
    (void)ipc;
}

void
sentry__crash_ipc_free(sentry_crash_ipc_t *ipc)
{
    if (!ipc) {
        return;
    }

    if (ipc->message_write_pending) {
        // the pending write owns the torn frame until it completes
        DWORD written = 0;
        CancelIoEx(ipc->message_write_handle, &ipc->message_write);
        GetOverlappedResult(
            ipc->message_write_handle, &ipc->message_write, &written, TRUE);
    }
    sentry_free(ipc->message_buf);
    sentry_free(ipc->torn_frame);
    sentry__crash_scope_free(&ipc->scope);

    if (ipc->shmem) {
        UnmapViewOfFile(ipc->shmem);
    }

    if (ipc->shm_handle) {
        CloseHandle(ipc->shm_handle);
    }

    if (ipc->event_handle) {
        CloseHandle(ipc->event_handle);
    }

    if (ipc->ready_event_handle) {
        CloseHandle(ipc->ready_event_handle);
    }

    if (ipc->message_read_handle) {
        CloseHandle(ipc->message_read_handle);
    }
    if (ipc->message_write_handle) {
        CloseHandle(ipc->message_write_handle);
    }
    if (ipc->message_write.hEvent) {
        CloseHandle(ipc->message_write.hEvent);
    }

    if (ipc->parent_handle) {
        CloseHandle(ipc->parent_handle);
    }
    if (ipc->daemon_handle) {
        CloseHandle(ipc->daemon_handle);
    }

    sentry_free(ipc);
}

#endif

// Cross-platform ready signaling functions
void
sentry__crash_ipc_signal_ready(sentry_crash_ipc_t *ipc)
{
    if (!ipc) {
        SENTRY_WARN("signal_ready: ipc is NULL");
        return;
    }

#if defined(SENTRY_PLATFORM_WINDOWS)
    if (!ipc->ready_event_handle) {
        SENTRY_WARN("signal_ready: ready_event_handle is NULL");
        return;
    }
    if (!SetEvent(ipc->ready_event_handle)) {
        SENTRY_WARNF("daemon: SetEvent failed: %lu", GetLastError());
    } else {
        SENTRY_DEBUG("daemon: Successfully signaled ready to parent");
    }
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // Signal via eventfd
    uint64_t val = 1;
    if (write(ipc->ready_fd, &val, sizeof(val)) < 0) {
        SENTRY_WARNF(
            "daemon: write to ready_eventfd failed: %s", strerror(errno));
    } else {
        SENTRY_DEBUG("daemon: signaled ready to parent");
    }
#elif defined(SENTRY_PLATFORM_MACOS)
    // Signal via pipe
    char byte = 1;
    if (write(ipc->ready_pipe[1], &byte, 1) < 0) {
        SENTRY_WARNF("daemon: write to ready_pipe failed: %s", strerror(errno));
    } else {
        SENTRY_DEBUG("daemon: signaled ready to parent");
    }
#endif
}

bool
sentry__crash_ipc_wait_for_ready(sentry_crash_ipc_t *ipc, int timeout_ms)
{
    if (!ipc) {
        return false;
    }

#if defined(SENTRY_PLATFORM_WINDOWS)
    if (!ipc->ready_event_handle) {
        SENTRY_WARN("No ready event handle");
        return false;
    }

    DWORD timeout = (timeout_ms >= 0) ? (DWORD)timeout_ms : INFINITE;
    // the process handle is signaled when the daemon exits
    HANDLE handles[] = { ipc->ready_event_handle, ipc->daemon_handle };
    DWORD result = WaitForMultipleObjects(
        ipc->daemon_handle ? 2 : 1, handles, FALSE, timeout);

    if (result == WAIT_OBJECT_0) {
        return true;
    } else if (result == WAIT_OBJECT_0 + 1) {
        SENTRY_WARN("crash daemon exited before signaling ready");
        return false;
    } else if (result == WAIT_TIMEOUT) {
        return false;
    } else {
        SENTRY_WARNF(
            "crash_ipc_wait_for_ready: unexpected result %lu, error %lu",
            result, GetLastError());
        return false;
    }
#elif defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // Wait on ready_eventfd with poll/select
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(ipc->ready_fd, &readfds);
    int max_fd = ipc->ready_fd;
    // the message socket hangs up when the daemon exits
    if (ipc->message_fd[0] >= 0) {
        FD_SET(ipc->message_fd[0], &readfds);
        if (ipc->message_fd[0] > max_fd) {
            max_fd = ipc->message_fd[0];
        }
    }

    struct timeval timeout;
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    int result = select(
        max_fd + 1, &readfds, NULL, NULL, timeout_ms >= 0 ? &timeout : NULL);

    if (result > 0) {
        if (!FD_ISSET(ipc->ready_fd, &readfds)) {
            SENTRY_WARN("crash daemon exited before signaling ready");
            return false;
        }
        // Read the eventfd value
        uint64_t val;
        if (read(ipc->ready_fd, &val, sizeof(val)) < 0) {
            SENTRY_WARNF("read from ready_eventfd failed: %s", strerror(errno));
            return false;
        }
        return true;
    } else if (result == 0) {
        return false; // Timeout
    } else {
        SENTRY_WARNF("select on ready_eventfd failed: %s", strerror(errno));
        return false;
    }
#elif defined(SENTRY_PLATFORM_MACOS)
    // Wait on ready_pipe with select
    fd_set readfds;
    FD_ZERO(&readfds);
    FD_SET(ipc->ready_pipe[0], &readfds);

    struct timeval timeout;
    timeout.tv_sec = timeout_ms / 1000;
    timeout.tv_usec = (timeout_ms % 1000) * 1000;

    int result = select(ipc->ready_pipe[0] + 1, &readfds, NULL, NULL,
        timeout_ms >= 0 ? &timeout : NULL);

    if (result > 0) {
        // Read and discard the byte
        char byte;
        if (read(ipc->ready_pipe[0], &byte, 1) < 0) {
            SENTRY_WARNF("read from ready_pipe failed: %s", strerror(errno));
            return false;
        }
        return true;
    } else if (result == 0) {
        return false; // Timeout
    } else {
        SENTRY_WARNF("select on ready_pipe failed: %s", strerror(errno));
        return false;
    }
#else
    return false;
#endif
}

bool
sentry__crash_scope_init(sentry_crash_scope_t *scope, size_t max_breadcrumbs)
{
    memset(scope, 0, sizeof(*scope));
    scope->event = sentry_value_new_null();
    scope->attachments = sentry_value_new_list();
    scope->breadcrumbs = sentry__ringbuffer_new(max_breadcrumbs);
    return scope->breadcrumbs && !sentry_value_is_null(scope->attachments);
}

void
sentry__crash_scope_free(sentry_crash_scope_t *scope)
{
    sentry_value_decref(scope->event);
    sentry_value_decref(scope->attachments);
    sentry__ringbuffer_free(scope->breadcrumbs);
}

bool
sentry__crash_scope_apply(
    sentry_crash_scope_t *scope, const sentry_crash_ipc_message_t *message)
{
    if (scope->stopped || message->flags
        || message->sequence != scope->sequence + 1
        || (!scope->initialized
            && message->type != SENTRY_CRASH_IPC_MESSAGE_SCOPE_SNAPSHOT)) {
        return false;
    }
    if (message->type == SENTRY_CRASH_IPC_MESSAGE_CRASH
        || message->type == SENTRY_CRASH_IPC_MESSAGE_SHUTDOWN) {
        if (message->payload_len) {
            return false;
        }
        scope->sequence = message->sequence;
        scope->stopped = true;
        return true;
    }

    sentry_value_t value
        = sentry_value_from_msgpack(message->payload, message->payload_len);
    sentry_value_type_t type = sentry_value_get_type(value);
    if (sentry_value_is_null(value)
        && (message->payload_len != 1
            || (unsigned char)message->payload[0] != 0xc0)) {
        return false;
    }
    bool valid = false;
    const char *field = NULL;
    switch (message->type) {
    case SENTRY_CRASH_IPC_MESSAGE_SCOPE_SNAPSHOT: {
        sentry_value_t event = sentry_value_get_by_key(value, "event");
        sentry_value_t attachments
            = sentry_value_get_by_key(value, "attachments");
        if (sentry_value_get_type(event) != SENTRY_VALUE_TYPE_OBJECT
            || sentry_value_get_type(attachments) != SENTRY_VALUE_TYPE_LIST) {
            break;
        }
        sentry_ringbuffer_t *breadcrumbs
            = sentry__ringbuffer_new(scope->breadcrumbs->max_size);
        if (!breadcrumbs) {
            break;
        }
        sentry_value_t list = sentry_value_get_by_key(event, "breadcrumbs");
        for (size_t i = 0; i < sentry_value_get_length(list); i++) {
            sentry__ringbuffer_append(breadcrumbs,
                sentry_value_incref(sentry_value_get_by_index(list, i)));
        }
        sentry_value_remove_by_key(event, "breadcrumbs");
        sentry__value_replace(&scope->event, sentry_value_incref(event));
        sentry__value_replace(
            &scope->attachments, sentry_value_incref(attachments));
        sentry__ringbuffer_free(scope->breadcrumbs);
        scope->breadcrumbs = breadcrumbs;
        scope->initialized = true;
        valid = true;
        break;
    }
    case SENTRY_CRASH_IPC_MESSAGE_SET_RELEASE:
        field = "release";
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_ENVIRONMENT:
        field = "environment";
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_TRANSACTION:
        field = "transaction";
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_FINGERPRINT:
        field = "fingerprint";
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_LEVEL:
        field = "level";
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_USER:
        field = "user";
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_TAG:
    case SENTRY_CRASH_IPC_MESSAGE_SET_EXTRA:
    case SENTRY_CRASH_IPC_MESSAGE_SET_CONTEXT: {
        const char *key
            = sentry_value_as_string(sentry_value_get_by_index(value, 0));
        if (type != SENTRY_VALUE_TYPE_LIST
            || sentry_value_get_length(value) != 2
            || sentry_value_get_type(sentry_value_get_by_index(value, 0))
                != SENTRY_VALUE_TYPE_STRING) {
            break;
        }
        const char *name = message->type == SENTRY_CRASH_IPC_MESSAGE_SET_TAG
            ? "tags"
            : message->type == SENTRY_CRASH_IPC_MESSAGE_SET_EXTRA ? "extra"
                                                                  : "contexts";
        sentry_value_t object = sentry_value_get_by_key(scope->event, name);
        if (sentry_value_is_null(object)) {
            object = sentry_value_new_object();
            if (sentry_value_set_by_key(scope->event, name, object) != 0) {
                break;
            }
        }
        valid
            = sentry_value_set_by_key_n(object, key,
                  sentry_value_get_length(sentry_value_get_by_index(value, 0)),
                  sentry_value_incref(sentry_value_get_by_index(value, 1)))
            == 0;
        break;
    }
    case SENTRY_CRASH_IPC_MESSAGE_REMOVE_TAG:
    case SENTRY_CRASH_IPC_MESSAGE_REMOVE_EXTRA:
    case SENTRY_CRASH_IPC_MESSAGE_REMOVE_CONTEXT: {
        if (type != SENTRY_VALUE_TYPE_STRING) {
            break;
        }
        const char *name = message->type == SENTRY_CRASH_IPC_MESSAGE_REMOVE_TAG
            ? "tags"
            : message->type == SENTRY_CRASH_IPC_MESSAGE_REMOVE_EXTRA
            ? "extra"
            : "contexts";
        sentry_value_remove_by_key_n(
            sentry_value_get_by_key(scope->event, name),
            sentry_value_as_string(value), sentry_value_get_length(value));
        valid = true;
        break;
    }
    case SENTRY_CRASH_IPC_MESSAGE_ADD_BREADCRUMB:
        if (type == SENTRY_VALUE_TYPE_OBJECT) {
            valid = !scope->breadcrumbs->max_size
                || sentry__ringbuffer_append(
                       scope->breadcrumbs, sentry_value_incref(value))
                    == 0;
        }
        break;
    case SENTRY_CRASH_IPC_MESSAGE_SET_ATTACHMENT_LIST:
        if (type == SENTRY_VALUE_TYPE_LIST) {
            sentry__value_replace(
                &scope->attachments, sentry_value_incref(value));
            valid = true;
        }
        break;
    default:
        break;
    }
    if (field) {
        sentry_value_type_t expected
            = message->type == SENTRY_CRASH_IPC_MESSAGE_SET_USER
            ? SENTRY_VALUE_TYPE_OBJECT
            : message->type == SENTRY_CRASH_IPC_MESSAGE_SET_FINGERPRINT
            ? SENTRY_VALUE_TYPE_LIST
            : SENTRY_VALUE_TYPE_STRING;
        if (type == expected || sentry_value_is_null(value)) {
            if (sentry_value_is_null(value)
                || (type == SENTRY_VALUE_TYPE_STRING
                    && !sentry_value_get_length(value))) {
                sentry_value_remove_by_key(scope->event, field);
                valid = true;
            } else {
                valid = sentry_value_set_by_key(
                            scope->event, field, sentry_value_incref(value))
                    == 0;
            }
        }
    }
    sentry_value_decref(value);
    if (valid) {
        scope->sequence = message->sequence;
    }
    return valid;
}

sentry_value_t
sentry__crash_scope_event(const sentry_crash_scope_t *scope)
{
    sentry_value_t event = scope->initialized
        ? sentry__value_clone(scope->event)
        : sentry_value_new_null();
    if (sentry_value_is_null(event)) {
        event = sentry_value_new_event();
    }
    sentry_value_set_by_key(
        event, "breadcrumbs", sentry__ringbuffer_to_list(scope->breadcrumbs));
    sentry_value_set_by_key(
        event, "level", sentry__value_new_level(SENTRY_LEVEL_FATAL));
    sentry__ensure_event_id(event, NULL);
    return event;
}

sentry_value_t
sentry__crash_event_read(const sentry_path_t *run_folder)
{
    sentry_path_t *path = sentry__path_join_str(run_folder, "__sentry-event");
    if (!path) {
        return sentry_value_new_null();
    }
    size_t len = 0;
    char *buf = sentry__path_read_to_buffer(path, &len);
    sentry__path_free(path);
    if (!buf) {
        return sentry_value_new_null();
    }
    sentry_value_t event = sentry_value_from_json(buf, len);
    sentry_free(buf);
    if (sentry_value_get_type(event) != SENTRY_VALUE_TYPE_OBJECT) {
        sentry_value_decref(event);
        return sentry_value_new_null();
    }
    return event;
}

bool
sentry__crash_event_remove(const sentry_path_t *run_folder)
{
    sentry_path_t *path = sentry__path_join_str(run_folder, "__sentry-event");
    int rv = path ? sentry__path_remove(path) : 1;
    sentry__path_free(path);
    return rv == 0;
}

// returns false on a hard error, and `sent < len` if the daemon stopped reading
#if defined(SENTRY_PLATFORM_WINDOWS)
static bool
write_message(sentry_crash_ipc_t *ipc, const char *buf, size_t len,
    bool nonblocking, size_t *sent)
{
    *sent = 0;
    if (!ipc->message_write_pending) {
        HANDLE event = ipc->message_write.hEvent;
        memset(&ipc->message_write, 0, sizeof(ipc->message_write));
        ipc->message_write.hEvent = event;
        if (!WriteFile(ipc->message_write_handle, buf, (DWORD)len, NULL,
                &ipc->message_write)
            && GetLastError() != ERROR_IO_PENDING) {
            return false;
        }
        ipc->message_write_pending = true;
    }
    // a timed out write stays pending, and the next call picks it up
    uint64_t deadline
        = sentry__monotonic_time() + SENTRY_CRASH_IPC_SEND_TIMEOUT_MS;
    DWORD written = 0;
    while (!GetOverlappedResult(
        ipc->message_write_handle, &ipc->message_write, &written, FALSE)) {
        if (GetLastError() != ERROR_IO_INCOMPLETE) {
            ipc->message_write_pending = false;
            return false;
        }
        if (nonblocking || sentry__atomic_fetch(&ipc->stopped)
            || sentry__monotonic_time() >= deadline) {
            return true;
        }
        WaitForSingleObject(ipc->message_write.hEvent, 10);
    }
    ipc->message_write_pending = false;
    *sent = written;
    return true;
}
#else
static bool
write_message(sentry_crash_ipc_t *ipc, const char *buf, size_t len,
    bool nonblocking, size_t *sent)
{
    *sent = 0;
    int fd = ipc->message_fd[0];
    int flags = 0;
#    if defined(MSG_NOSIGNAL)
    flags |= MSG_NOSIGNAL;
#    endif
    int mode = 0;
    uint64_t deadline = 0;
    if (nonblocking) {
        // set O_NONBLOCK, because MSG_DONTWAIT waits for SO_SNDTIMEO on macOS
        mode = fcntl(fd, F_GETFL);
        fcntl(fd, F_SETFL, mode | O_NONBLOCK);
    } else {
        deadline = sentry__monotonic_time() + SENTRY_CRASH_IPC_SEND_TIMEOUT_MS;
    }
    bool failed = false;
    while (*sent < len) {
        ssize_t written = send(fd, buf + *sent, len - *sent, flags);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        }
        if (written <= 0) {
            failed = true;
            break;
        }
        *sent += (size_t)written;
        // a short send past the deadline has used up SO_SNDTIMEO
        if (!nonblocking && *sent < len
            && sentry__monotonic_time() >= deadline) {
            break;
        }
    }
    if (nonblocking) {
        fcntl(fd, F_SETFL, mode);
    }
    return !failed;
}
#endif

static bool
acquire_writer(sentry_crash_ipc_t *ipc)
{
    return ipc && !sentry__atomic_fetch(&ipc->stopped)
        && !sentry__atomic_fetch(&ipc->message_failed)
        && sentry__atomic_compare_swap(&ipc->writing, 0, 1);
}

static bool
daemon_ready(sentry_crash_ipc_t *ipc)
{
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    if (sentry__atomic_fetch(&ipc->awaiting_ready)) {
        // no read, so that concurrent callers all see the signal
        struct pollfd pfd = { ipc->ready_fd, POLLIN, 0 };
        if (poll(&pfd, 1, 0) != 1 || !(pfd.revents & POLLIN)) {
            return false;
        }
        sentry__atomic_store(&ipc->awaiting_ready, 0);
    }
#else
    (void)ipc;
#endif
    return true;
}

static bool
flush_torn_frame(sentry_crash_ipc_t *ipc, bool nonblocking)
{
    if (!ipc->torn_frame) {
        return true;
    }
    size_t sent = 0;
    if (!write_message(ipc, ipc->torn_frame + ipc->torn_sent,
            ipc->torn_len - ipc->torn_sent, nonblocking, &sent)) {
        sentry__atomic_store(&ipc->message_failed, 1);
        return false;
    }
    ipc->torn_sent += sent;
    if (ipc->torn_sent < ipc->torn_len) {
        return false;
    }
    sentry_free(ipc->torn_frame);
    ipc->torn_frame = NULL;
    ipc->sequence++;
    return true;
}

bool
sentry__crash_ipc_flush(sentry_crash_ipc_t *ipc)
{
    if (!acquire_writer(ipc)) {
        return false;
    }
    bool flushed = flush_torn_frame(ipc, true);
    sentry__atomic_store(&ipc->writing, 0);
    return flushed;
}

bool
sentry__crash_ipc_send(
    sentry_crash_ipc_t *ipc, uint16_t type, sentry_value_t value)
{
    if (!acquire_writer(ipc)) {
        return false;
    }
    bool ready = daemon_ready(ipc);
    // wait on shutdown, so that a resumed daemon gets the frame and exits
    if (!flush_torn_frame(
            ipc, !ready || type != SENTRY_CRASH_IPC_MESSAGE_SHUTDOWN)) {
        sentry__atomic_store(&ipc->writing, 0);
        return false;
    }
    size_t payload_len = 0;
    char *payload = type == SENTRY_CRASH_IPC_MESSAGE_SHUTDOWN
        ? NULL
        : sentry_value_to_msgpack(value, &payload_len);
    char *buf = NULL;
    size_t len = 0;
    bool sent = (payload || type == SENTRY_CRASH_IPC_MESSAGE_SHUTDOWN)
        && sentry__crash_ipc_message_encode(
               type, 0, ipc->sequence + 1, payload, payload_len, &buf, &len)
            == SENTRY_CRASH_IPC_MESSAGE_OK;
    if (sent) {
        size_t written = 0;
        sent = write_message(ipc, buf, len, !ready, &written);
        if (!sent) {
            sentry__atomic_store(&ipc->message_failed, 1);
        } else if (written < len) {
            ipc->torn_frame = buf;
            ipc->torn_len = len;
            ipc->torn_sent = written;
            buf = NULL;
            sentry__atomic_store(&ipc->stalled, 1);
            // the daemon reads the tail once it is ready
            sent = !ready;
        } else {
            ipc->sequence++;
            if (type == SENTRY_CRASH_IPC_MESSAGE_SCOPE_SNAPSHOT) {
                sentry__atomic_store(&ipc->stalled, 0);
            }
        }
    }
    sentry_free(buf);
    sentry_free(payload);
    sentry__atomic_store(&ipc->writing, 0);
    return sent;
}

bool
sentry__crash_ipc_notify(sentry_crash_ipc_t *ipc)
{
    if (!ipc) {
        return false;
    }
#if defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    // a crashed main thread can't attach the daemon
    if (ipc->attach_on_main_thread
        && sentry__current_tid() == (uint64_t)getpid() && !daemon_ready(ipc)) {
        return false;
    }
#endif
    if (sentry__atomic_fetch(&ipc->shmem->state)
        == SENTRY_CRASH_STATE_CRASHING) {
        return notify_fallback(ipc);
    }
    sentry__atomic_store(&ipc->stopped, 1);
#if !defined(SENTRY_PLATFORM_WINDOWS)
    if (!sentry__atomic_fetch(&ipc->message_failed)
        && sentry__atomic_compare_swap(&ipc->writing, 0, 1)) {
        bool sent = false;
        // a crash frame can't follow a torn frame
        if (!sentry__atomic_fetch(&ipc->stalled)) {
            char frame[SENTRY_CRASH_IPC_MESSAGE_HEADER_SIZE] = { 0 };
            write_u32_le(frame, SENTRY_CRASH_IPC_MESSAGE_MIN_LEN);
            write_u16_le(frame + 4, SENTRY_CRASH_IPC_MESSAGE_CRASH);
            write_u64_le(frame + 8, ipc->sequence + 1);
            size_t written = 0;
            sent = write_message(ipc, frame, sizeof(frame), true, &written)
                && written == sizeof(frame);
        }
        sentry__atomic_store(&ipc->writing, 0);
        if (sent) {
            return true;
        }
    }
#endif
    // also used by WER; the daemon drains complete frames before freezing
    return notify_fallback(ipc);
}

static void
close_message_stream(sentry_crash_ipc_t *ipc)
{
    ipc->message_closed = true;
    sentry_free(ipc->message_buf);
    ipc->message_buf = NULL;
    ipc->message_len = 0;
#if defined(SENTRY_PLATFORM_WINDOWS)
    CloseHandle(ipc->message_read_handle);
    ipc->message_read_handle = NULL;
#else
    close(ipc->message_fd[1]);
    ipc->message_fd[1] = -1;
#endif
}

bool
sentry__crash_ipc_receive(sentry_crash_ipc_t *ipc, int timeout_ms)
{
    // a bounded poll also checks legacy notifications without blocking a writer
    int remaining = timeout_ms;
    do {
        ipc->notify_pending
            = ipc->notify_pending || sentry__crash_ipc_wait(ipc, 0);
        bool available = false;
        if (!ipc->message_closed) {
#if defined(SENTRY_PLATFORM_WINDOWS)
            DWORD bytes = 0;
            if (!PeekNamedPipe(
                    ipc->message_read_handle, NULL, 0, NULL, &bytes, NULL)) {
                close_message_stream(ipc);
            }
            available = bytes > 0;
#else
            struct pollfd fd = { ipc->message_fd[1], POLLIN, 0 };
            available = poll(&fd, 1, 0) > 0;
#endif
        }
        if (!available) {
            if (ipc->notify_pending) {
                if (sentry__atomic_fetch(&ipc->shmem->state)
                    == SENTRY_CRASH_STATE_CRASHING) {
                    ipc->notify_pending = false;
                } else {
                    ipc->scope.stopped = true;
                }
                return true;
            }
            if (ipc->message_closed || remaining <= 0) {
                return false;
            }
#if defined(SENTRY_PLATFORM_WINDOWS)
            int delay = remaining < 10 ? remaining : 10;
            ipc->notify_pending = sentry__crash_ipc_wait(ipc, delay);
            remaining -= delay;
#else
#    if defined(SENTRY_PLATFORM_MACOS)
            int notify_fd = ipc->notify_pipe[0];
#    else
            int notify_fd = ipc->notify_fd;
#    endif
            struct pollfd fds[] = {
                { ipc->message_fd[1], POLLIN, 0 },
                { notify_fd, POLLIN, 0 },
            };
            int rv = poll(fds, 2, remaining);
            if (!rv || (rv < 0 && errno != EINTR)) {
                return false;
            }
#endif
            continue;
        }
        if (!ipc->message_buf) {
            ipc->message_size = SENTRY_CRASH_IPC_MESSAGE_HEADER_SIZE;
            ipc->message_buf = sentry_malloc(ipc->message_size);
            if (!ipc->message_buf) {
                close_message_stream(ipc);
                continue;
            }
        }
        size_t len = ipc->message_size - ipc->message_len;
#if defined(SENTRY_PLATFORM_WINDOWS)
        DWORD bytes = 0, received = 0;
        if (!PeekNamedPipe(
                ipc->message_read_handle, NULL, 0, NULL, &bytes, NULL)
            || !ReadFile(ipc->message_read_handle,
                ipc->message_buf + ipc->message_len,
                (DWORD)(len < bytes ? len : bytes), &received, NULL)
            || !received) {
            close_message_stream(ipc);
            continue;
        }
#else
        ssize_t received = recv(ipc->message_fd[1],
            ipc->message_buf + ipc->message_len, len, MSG_DONTWAIT);
        if (received < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }
        if (received <= 0) {
            close_message_stream(ipc);
            continue;
        }
#endif
        ipc->message_len += (size_t)received;
        if (ipc->message_len < ipc->message_size) {
            continue;
        }
        sentry_crash_ipc_message_t message;
        sentry_crash_ipc_message_result_t result
            = sentry__crash_ipc_message_decode(
                ipc->message_buf, ipc->message_len, &message);
        if (result == SENTRY_CRASH_IPC_MESSAGE_PARTIAL) {
            if (!sentry__crash_ipc_message_type_is_known(
                    read_u16_le(ipc->message_buf + 4))
                || read_u16_le(ipc->message_buf + 6)
                || read_u64_le(ipc->message_buf + 8)
                    != ipc->scope.sequence + 1) {
                close_message_stream(ipc);
                continue;
            }
            ipc->message_size = (size_t)read_u32_le(ipc->message_buf)
                + SENTRY_CRASH_IPC_MESSAGE_PREFIX_SIZE;
            char *buf = sentry_malloc(ipc->message_size);
            if (!buf) {
                close_message_stream(ipc);
                continue;
            }
            memcpy(buf, ipc->message_buf, ipc->message_len);
            sentry_free(ipc->message_buf);
            ipc->message_buf = buf;
            continue;
        }
        if (result != SENTRY_CRASH_IPC_MESSAGE_OK
            || !sentry__crash_scope_apply(&ipc->scope, &message)) {
            SENTRY_WARN("daemon: invalid scope IPC frame");
            close_message_stream(ipc);
            continue;
        }
        uint16_t type = message.type;
        sentry_free(ipc->message_buf);
        ipc->message_buf = NULL;
        ipc->message_len = 0;
        if (type == SENTRY_CRASH_IPC_MESSAGE_CRASH) {
            return true;
        }
        if (type == SENTRY_CRASH_IPC_MESSAGE_SHUTDOWN) {
            return false;
        }
    } while (true);
}
