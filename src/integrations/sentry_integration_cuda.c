#include "sentry_integration_cuda.h"
#include "sentry_alloc.h"
#include "sentry_scope.h"

#if (defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID))      \
    || (defined(SENTRY_PLATFORM_WINDOWS) && !defined(SENTRY_PLATFORM_XBOX))

#    include "sentry_logger.h"
#    include "sentry_value.h"

#    include <ctype.h>
#    include <errno.h>
#    include <limits.h>
#    include <stdio.h>
#    include <stdlib.h>
#    include <string.h>
#    ifndef SENTRY_PLATFORM_WINDOWS
#        include <dlfcn.h>
#        include <unistd.h>
#    endif

typedef void *nvml_device_t;

typedef struct {
    int (*init)(void);
    int (*shutdown)(void);
    int (*driver_version)(char *, unsigned);
    int (*count)(unsigned *);
    int (*by_index)(unsigned, nvml_device_t *);
    int (*by_uuid)(const char *, nvml_device_t *);
    int (*name)(nvml_device_t, char *, unsigned);
    int (*uuid)(nvml_device_t, char *, unsigned);
} nvml_t;

static bool
load_nvml(nvml_t *nvml)
{
    const struct {
        const char *name;
        void *func;
    } symbols[] = {
        { "nvmlInit_v2", &nvml->init },
        { "nvmlShutdown", &nvml->shutdown },
        { "nvmlSystemGetDriverVersion", &nvml->driver_version },
        { "nvmlDeviceGetCount_v2", &nvml->count },
        { "nvmlDeviceGetHandleByIndex_v2", &nvml->by_index },
        { "nvmlDeviceGetHandleByUUID", &nvml->by_uuid },
        { "nvmlDeviceGetName", &nvml->name },
        { "nvmlDeviceGetUUID", &nvml->uuid },
    };
    // Never unloaded, the app may use it as well.
#    ifdef SENTRY_PLATFORM_WINDOWS
    HMODULE lib = LoadLibraryW(L"nvml.dll");
    if (!lib) {
        wchar_t path[MAX_PATH];
        DWORD len = ExpandEnvironmentStringsW(
            L"%ProgramFiles%\\NVIDIA Corporation\\NVSMI\\nvml.dll", path,
            MAX_PATH);
        if (len > 0 && len < MAX_PATH) {
            lib = LoadLibraryW(path);
        }
    }
    if (!lib) {
        return false;
    }
    for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
        FARPROC symbol = GetProcAddress(lib, symbols[i].name);
        if (!symbol) {
            return false;
        }
        memcpy(symbols[i].func, &symbol, sizeof(symbol));
    }
#    else
    void *lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        return false;
    }
    for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
        void *symbol = dlsym(lib, symbols[i].name);
        if (!symbol) {
            return false;
        }
        memcpy(symbols[i].func, &symbol, sizeof(symbol));
    }
#    endif
    return true;
}

static const char *
first_env(const char *const *names, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        const char *value = getenv(names[i]);
        if (value && *value && strcmp(value, "none") != 0) {
            return value;
        }
    }
    return NULL;
}

static bool
parse_index(const char *str, unsigned *index)
{
    char *end = NULL;
    errno = 0;
    long value = str ? strtol(str, &end, 10) : -1;
    if (!str || end == str || *end || errno || value < 0 || value > INT_MAX) {
        return false;
    }
    *index = (unsigned)value;
    return true;
}

// Finds the GPU of this process. Fails if that is not clear.
static bool
find_device(const nvml_t *nvml, nvml_device_t *device)
{
    static const char *const rank_names[] = { "LOCAL_RANK", "SLURM_LOCALID" };
    unsigned rank = 0;
    bool has_rank = parse_index(first_env(rank_names, 2), &rank);

    const char *visible = getenv("CUDA_VISIBLE_DEVICES");
    if (!visible) {
        unsigned count = 0;
        if (nvml->count(&count) != 0
            || (count != 1 && (!has_rank || rank >= count))) {
            return false;
        }
        return nvml->by_index(count == 1 ? 0 : rank, device) == 0;
    }

    char entry[128] = "";
    unsigned count = 0;
    for (const char *p = visible; *p;) {
        size_t len = strcspn(p, ",");
        const char *next = p[len] ? p + len + 1 : p + len;
        while (len && isspace((unsigned char)*p)) {
            p++;
            len--;
        }
        while (len && isspace((unsigned char)p[len - 1])) {
            len--;
        }
        if (len) {
            if (count == 0 || (has_rank && count == rank)) {
                snprintf(entry, sizeof(entry), "%.*s", (int)len, p);
            }
            count++;
        }
        p = next;
    }
    if (count != 1 && (!has_rank || rank >= count)) {
        return false;
    }
    if (strncmp(entry, "GPU-", 4) == 0 || strncmp(entry, "MIG-", 4) == 0) {
        return nvml->by_uuid(entry, device) == 0;
    }
    // Like sentry-python, this assumes that CUDA and NVML number GPUs alike.
    unsigned index = 0;
    return parse_index(entry, &index) && nvml->by_index(index, device) == 0;
}

static sentry_value_t
get_gpu_context(void)
{
    nvml_t nvml;
    if (!load_nvml(&nvml) || nvml.init() != 0) {
        SENTRY_DEBUG("NVML is not available");
        return sentry_value_new_null();
    }

    sentry_value_t gpu = sentry_value_new_object();
    sentry_value_set_by_key(
        gpu, "vendor_name", sentry_value_new_string("NVIDIA"));
    sentry_value_set_by_key(gpu, "api_type", sentry_value_new_string("CUDA"));

    char buf[128] = "";
    if (nvml.driver_version(buf, sizeof(buf)) == 0) {
        sentry_value_set_by_key(
            gpu, "driver_version", sentry_value_new_string(buf));
    }
    nvml_device_t device = NULL;
    if (find_device(&nvml, &device)) {
        if (nvml.name(device, buf, sizeof(buf)) == 0) {
            sentry_value_set_by_key(gpu, "name", sentry_value_new_string(buf));
        }
        if (nvml.uuid(device, buf, sizeof(buf)) == 0) {
            sentry_value_set_by_key(gpu, "uuid", sentry_value_new_string(buf));
        }
    } else {
        SENTRY_DEBUG("could not tell which GPU this process uses");
    }
    nvml.shutdown();
    return gpu;
}

static void
get_hostname(char *buf, size_t len)
{
    buf[0] = '\0';
#    ifdef SENTRY_PLATFORM_WINDOWS
    wchar_t wbuf[256];
    DWORD wlen = (DWORD)(sizeof(wbuf) / sizeof(wbuf[0]));
    if (GetComputerNameExW(ComputerNameDnsHostname, wbuf, &wlen)) {
        if (WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, buf, (int)len, NULL, NULL)
            == 0) {
            buf[0] = '\0';
        }
    }
#    else
    if (gethostname(buf, len - 1) != 0) {
        buf[0] = '\0';
    }
    buf[len - 1] = '\0';
#    endif
}

static int32_t
get_pid(void)
{
#    ifdef SENTRY_PLATFORM_WINDOWS
    return (int32_t)GetCurrentProcessId();
#    else
    return (int32_t)getpid();
#    endif
}

static void
cuda_add_tags(sentry_value_t tags, sentry_value_t contexts)
{
    char host[256] = "";
    get_hostname(host, sizeof(host));
    static const char *const node_names[]
        = { "NODE_NAME", "KUBERNETES_NODE_NAME", "SLURMD_NODENAME" };
    const char *node = first_env(node_names, 3);
    if (!node) {
        node = host;
    }
    if (*node) {
        sentry_value_set_by_key(tags, "node", sentry_value_new_string(node));
    }
    // Tells apart containers that have the same process id.
    if (*host) {
        sentry_value_set_by_key(
            tags, "server_name", sentry_value_new_string(host));
    }

    int32_t current_pid = get_pid();
    char pid[16];
    snprintf(pid, sizeof(pid), "%d", (int)current_pid);
    sentry_value_set_by_key(tags, "process.pid", sentry_value_new_string(pid));
    sentry_value_t process = sentry_value_new_object();
    sentry_value_set_by_key(
        process, "pid", sentry_value_new_int32(current_pid));
    sentry_value_set_by_key(contexts, "process", process);

    sentry_value_t gpu = get_gpu_context();
    sentry_value_t uuid = sentry_value_get_by_key(gpu, "uuid");
    if (!sentry_value_is_null(uuid)) {
        sentry_value_set_by_key(tags, "gpu.uuid", sentry_value_incref(uuid));
    }
    if (!sentry_value_is_null(gpu)) {
        sentry_value_set_by_key(contexts, "gpu", gpu);
    }
}

#else

static void
cuda_add_tags(sentry_value_t tags, sentry_value_t contexts)
{
    (void)tags;
    (void)contexts;
}

#endif

typedef struct {
    sentry_scope_t *scope;
    sentry_value_t existing;
} cuda_merge_ctx_t;

static int
merge_tag_if_missing(const char *key, sentry_value_t value, void *userdata)
{
    cuda_merge_ctx_t *ctx = (cuda_merge_ctx_t *)userdata;
    if (sentry_value_is_null(sentry_value_get_by_key(ctx->existing, key))) {
        sentry_scope_set_tag(ctx->scope, key, sentry_value_as_string(value));
    }
    return 0;
}

static int
merge_context_if_missing(const char *key, sentry_value_t value, void *userdata)
{
    cuda_merge_ctx_t *ctx = (cuda_merge_ctx_t *)userdata;
    sentry_value_t existing = sentry_value_get_by_key(ctx->existing, key);
    if (sentry_value_is_null(existing)) {
        sentry_value_incref(value);
        sentry_scope_set_context(ctx->scope, key, value);
    } else if (sentry_value_get_type(existing) == SENTRY_VALUE_TYPE_OBJECT
        && sentry_value_get_type(value) == SENTRY_VALUE_TYPE_OBJECT) {
        sentry_value_t merged = sentry__value_clone(existing);
        sentry__value_merge_objects(merged, value);
        sentry_scope_set_context(ctx->scope, key, merged);
    }
    return 0;
}

static void
register_cuda(void *UNUSED(data), sentry_scope_t *scope,
    const sentry_options_t *UNUSED(options))
{
    // read without the scope lock, because the driver may be slow
    sentry_value_t tags = sentry_value_new_object();
    sentry_value_t contexts = sentry_value_new_object();
    cuda_add_tags(tags, contexts);

    sentry_value_t existing_tags = sentry__scope_load_tags(scope);
    cuda_merge_ctx_t tag_ctx = { scope, existing_tags };
    sentry_value_foreach_key_value(tags, merge_tag_if_missing, &tag_ctx);
    sentry_value_decref(existing_tags);

    sentry_value_t existing_contexts = sentry__scope_load_contexts(scope);
    cuda_merge_ctx_t ctx_ctx = { scope, existing_contexts };
    sentry_value_foreach_key_value(
        contexts, merge_context_if_missing, &ctx_ctx);
    sentry_value_decref(existing_contexts);

    sentry_value_decref(tags);
    sentry_value_decref(contexts);
}

sentry_integration_t *
sentry_integration_cuda_new(void)
{
    sentry_integration_t *integration = SENTRY_MAKE(sentry_integration_t);
    if (!integration) {
        return NULL;
    }

    integration->name = "cuda";
    integration->register_func = register_cuda;

    return integration;
}
