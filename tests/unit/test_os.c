#include "sentry_os.h"
#include "sentry_path.h"
#include "sentry_testsupport.h"

#if defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID)
#    include <dirent.h>

struct distro {
    char *name;
    char *version;
};

const struct distro test_dists[] = {
    { .name = "almalinux", .version = "8.7" },
    { .name = "amzn", .version = "2" },
    { .name = "alpine", .version = "3.9.6" },
    { .name = "fedora", .version = "28" },
    { .name = "sles_sap", .version = "12.2" },
    { .name = "opensuse-leap", .version = "15.4" },
    { .name = "clear-linux-os", .version = "38250" },
    { .name = "almalinux", .version = "9.1" },
    { .name = "alpine", .version = "3.8.5" },
    { .name = "xenenterprise", .version = "8.2.0" },
    { .name = "sles", .version = "12.3" },
    { .name = "manjaro-arm", .version = "" },
    { .name = "fedora", .version = "29" },
    { .name = "slackware", .version = "14.2" },
    { .name = "debian", .version = "8" },
    { .name = "cumulus-linux", .version = "3.7.2" },
    { .name = "ubuntu", .version = "18.04" },
    { .name = "debian", .version = "9" },
    { .name = "ubuntu", .version = "16.04" },
    { .name = "debian", .version = "7" },
    { .name = "sles", .version = "12.3" },
    { .name = "debian", .version = "10" },
    { .name = "elementary", .version = "5.0" },
    { .name = "raspbian", .version = "8" },
    { .name = "ubuntu", .version = "20.04" },
    { .name = "ol", .version = "8.7" },
    { .name = "alpine", .version = "3.17.2" },
    { .name = "amzn", .version = "2018.03" },
    { .name = "scientific", .version = "7.5" },
    { .name = "alpine", .version = "3.10.9" },
    { .name = "debian", .version = "11" },
    { .name = "ol", .version = "7.9" },
    { .name = "alpine", .version = "3.11.13" },
    { .name = "ol", .version = "9.1" },
    { .name = "alpine", .version = "3.16.4" },
    { .name = "fedora", .version = "34" },
    { .name = "fedora", .version = "33" },
    { .name = "sled", .version = "15" },
    { .name = "XCP-ng", .version = "7.4.0" },
    { .name = "linuxmint", .version = "18.2" },
    { .name = "fedora", .version = "32" },
    { .name = "fedora", .version = "35" },
    { .name = "sles", .version = "11.4" },
    { .name = "clearos", .version = "7" },
    { .name = "xenenterprise", .version = "7.5.0" },
    { .name = "sles_sap", .version = "12.1.0.1" },
    { .name = "centos", .version = "8" },
    { .name = "kali", .version = "2018.4" },
    { .name = "centos", .version = "7" },
    { .name = "sles_sap", .version = "12.0.1" },
    { .name = "arch", .version = "TEMPLATE_VERSION_ID" },
    { .name = "ios_xr", .version = "6.0.0.14I" },
    { .name = "rocky", .version = "8.7" },
    { .name = "nexus", .version = "7.0(BUILDER)" },
    { .name = "ubuntu", .version = "14.04" },
    { .name = "xenenterprise", .version = "" },
    { .name = "rancheros", .version = "v1.4.2" },
    { .name = "raspbian", .version = "1.0" },
    { .name = "rocky", .version = "9.1" },
    { .name = "antergos", .version = "" },
    { .name = "linuxmint", .version = "19" },
    { .name = "alpine", .version = "3.13.12" },
    { .name = "nixos", .version = "18.09.1436.a7fd4310c0c" },
    { .name = "alpine", .version = "3.14.9" },
    { .name = "arcolinux", .version = "" },
    { .name = "elementary", .version = "6" },
    { .name = "ubuntu", .version = "22.04" },
    { .name = "manjaro", .version = "" },
    { .name = "amzn", .version = "2022" },
    { .name = "alpine", .version = "3.15.7" },
    { .name = "alpine", .version = "3.12.12" },
    { .name = "gentoo", .version = "" },
    { .name = "archarm", .version = "" },
    { .name = "raspbian", .version = "10" },
    { .name = "sles", .version = "15" },
    { .name = "rhel", .version = "8.0" },
    { .name = "fedora", .version = "30" },
    { .name = "fedora", .version = "37" },
    { .name = "mageia", .version = "6" },
    { .name = "rhel", .version = "9.1" },
    { .name = "sles", .version = "15.1" },
    { .name = "rhel", .version = "7.5" },
    { .name = "fedora", .version = "38" },
    { .name = "centos", .version = "8" },
    { .name = "fedora", .version = "36" },
    { .name = "endeavouros", .version = "" },
    { .name = "virtuozzo", .version = "7" },
    { .name = "opensuse", .version = "42.3" },
    { .name = "fedora", .version = "31" },
    { .name = "pop", .version = "22.04" },
    { .name = "sled", .version = "12.3" },
    { .name = "\"", .version = "" },
};

const size_t num_test_dists = sizeof(test_dists) / sizeof(struct distro);

int
value_strcmp_by_key(sentry_value_t value, const char *key, const char *str)
{
    return strcmp(
        sentry_value_as_string(sentry_value_get_by_key(value, key)), str);
}

int
assert_equals_snap(sentry_value_t os_dist)
{
    for (size_t i = 0; i < num_test_dists; i++) {
        const struct distro *expected = &test_dists[i];
        if (value_strcmp_by_key(os_dist, "name", expected->name) == 0
            && value_strcmp_by_key(os_dist, "version", expected->version)
                == 0) {
            return 1;
        }
    }
    return 0;
}

extern sentry_value_t get_linux_os_release(const char *os_rel_path);
extern void set_os_distribution(
    sentry_value_t os, sentry_value_t os_dist, const char *release);

static sentry_value_t
make_linux_os(void)
{
    sentry_value_t os = sentry_value_new_object();
    sentry_value_set_by_key(os, "name", sentry_value_new_string("Linux"));
    sentry_value_set_by_key(os, "version", sentry_value_new_string("6.1.0"));
    sentry_value_set_by_key(os, "build", sentry_value_new_string("test"));
    return os;
}

static const char *
os_string(sentry_value_t os, const char *key)
{
    return sentry_value_as_string(sentry_value_get_by_key(os, key));
}
#endif // defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID)

SENTRY_TEST(os_releases_snapshot)
{
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    const char *rel_test_data_path = "../fixtures/os_releases";
    sentry_path_t *path = sentry__path_from_str(__FILE__);
    sentry_path_t *dir = sentry__path_dir(path);
    sentry__path_free(path);

    sentry_path_t *test_data_path
        = sentry__path_join_str(dir, rel_test_data_path);
    sentry__path_free(dir);
    TEST_ASSERT(sentry__path_is_dir(test_data_path));

    DIR *test_data_dir = opendir(test_data_path->path);
    TEST_ASSERT(test_data_dir != NULL);

    struct dirent *entry;

    int successful_snap_asserts = 0;
    while ((entry = readdir(test_data_dir)) != NULL) {
        if (entry->d_type != DT_REG || strcmp("LICENSE", entry->d_name) == 0
            || strcmp("README.md", entry->d_name) == 0
            || strcmp("distribution_names.txt", entry->d_name) == 0) {
            continue;
        }

        sentry_path_t *test_file_path
            = sentry__path_join_str(test_data_path, entry->d_name);
        sentry_value_t os_dist = get_linux_os_release(test_file_path->path);
        sentry__path_free(test_file_path);
        TEST_ASSERT(!sentry_value_is_null(os_dist));
        int snap_result = assert_equals_snap(os_dist);
        if (!snap_result) {
            TEST_CHECK(snap_result);
            TEST_MSG("%s: %s not found",
                sentry_value_as_string(
                    sentry_value_get_by_key(os_dist, "name")),
                sentry_value_as_string(
                    sentry_value_get_by_key(os_dist, "version")));
        } else {
            successful_snap_asserts++;
        }
        sentry_value_decref(os_dist);
    }

    TEST_CHECK_INT_EQUAL(successful_snap_asserts, num_test_dists);

    closedir(test_data_dir);
    sentry__path_free(test_data_path);
#endif // !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
}

SENTRY_TEST(os_release_non_existent_files)
{
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    sentry_value_t os_release = get_linux_os_release("invalid_path");
    TEST_ASSERT(sentry_value_is_null(os_release));
#endif // !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
}

SENTRY_TEST(os_release_named_distributions)
{
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    sentry_value_t os = make_linux_os();
    sentry_value_t os_dist = sentry_value_new_object();
    sentry_value_set_by_key(
        os_dist, "name", sentry_value_new_string("steamos"));
    sentry_value_set_by_key(
        os_dist, "display_name", sentry_value_new_string("SteamOS"));
    sentry_value_set_by_key(os_dist, "version", sentry_value_new_string("3.7"));
    sentry_value_set_by_key(
        os_dist, "build", sentry_value_new_string("20250101.1"));
    set_os_distribution(os, os_dist, "6.1.0-test");
    TEST_CHECK_STRING_EQUAL(os_string(os, "name"), "SteamOS");
    TEST_CHECK_STRING_EQUAL(os_string(os, "version"), "3.7");
    TEST_CHECK_STRING_EQUAL(os_string(os, "build"), "20250101.1");
    TEST_CHECK_STRING_EQUAL(os_string(os, "kernel_version"), "6.1.0-test");
    TEST_CHECK(
        sentry_value_is_null(sentry_value_get_by_key(os, "distribution_name")));
    sentry_value_decref(os_dist);
    sentry_value_decref(os);

    // falls back to ID and the kernel version, and drops the kernel build
    os = make_linux_os();
    os_dist = sentry_value_new_object();
    sentry_value_set_by_key(
        os_dist, "name", sentry_value_new_string("bazzite"));
    set_os_distribution(os, os_dist, "6.1.0-test");
    TEST_CHECK_STRING_EQUAL(os_string(os, "name"), "bazzite");
    TEST_CHECK_STRING_EQUAL(os_string(os, "version"), "6.1.0");
    TEST_CHECK(sentry_value_is_null(sentry_value_get_by_key(os, "build")));
    TEST_CHECK_STRING_EQUAL(os_string(os, "kernel_version"), "6.1.0-test");
    sentry_value_decref(os_dist);
    sentry_value_decref(os);

    os = make_linux_os();
    os_dist = sentry_value_new_object();
    sentry_value_set_by_key(os_dist, "name", sentry_value_new_string("ubuntu"));
    sentry_value_set_by_key(
        os_dist, "display_name", sentry_value_new_string("Ubuntu"));
    sentry_value_set_by_key(
        os_dist, "version", sentry_value_new_string("24.04"));
    set_os_distribution(os, os_dist, "6.1.0-test");
    TEST_CHECK_STRING_EQUAL(os_string(os, "name"), "Linux");
    TEST_CHECK_STRING_EQUAL(os_string(os, "version"), "6.1.0");
    TEST_CHECK_STRING_EQUAL(os_string(os, "build"), "test");
    TEST_CHECK_STRING_EQUAL(os_string(os, "distribution_name"), "ubuntu");
    TEST_CHECK_STRING_EQUAL(os_string(os, "distribution_version"), "24.04");
    TEST_CHECK(
        sentry_value_is_null(sentry_value_get_by_key(os, "kernel_version")));
    sentry_value_decref(os_dist);
    sentry_value_decref(os);
#endif // !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
}

#ifdef SENTRY_PLATFORM_WINDOWS
extern BOOL(WINAPI *g_kernel32_SetThreadStackGuarantee)(PULONG);
extern void(WINAPI *g_kernel32_GetCurrentThreadStackLimits)(
    PULONG_PTR, PULONG_PTR);
static size_t g_kernel32_SetThreadStackGuaranteeCalled = 0;

static BOOL WINAPI
no_previous_guarantee(PULONG guarantee)
{
    if (*guarantee != 0) {
        TEST_CHECK_INT_EQUAL(*guarantee, SENTRY_HANDLER_STACK_SIZE * 1024);
    }

    g_kernel32_SetThreadStackGuaranteeCalled++;

    *guarantee = 0;
    return 1;
}

static BOOL WINAPI
guarantee_already_set(PULONG guarantee)
{
    if (*guarantee != 0) {
        TEST_CHECK_INT_EQUAL(*guarantee, SENTRY_HANDLER_STACK_SIZE * 1024);
    }

    g_kernel32_SetThreadStackGuaranteeCalled++;

    *guarantee = 32;
    return 1;
}

static BOOL WINAPI
guarantee_fails_in_query(PULONG guarantee)
{
    if (*guarantee != 0) {
        TEST_CHECK_INT_EQUAL(*guarantee, SENTRY_HANDLER_STACK_SIZE * 1024);
    }

    g_kernel32_SetThreadStackGuaranteeCalled++;

    if (*guarantee == 0) {
        *guarantee = 0;
        return 0;
    }

    return 1;
}

static BOOL WINAPI
guarantee_fails_in_setter(PULONG guarantee)
{
    if (*guarantee != 0) {
        TEST_CHECK_INT_EQUAL(*guarantee, SENTRY_HANDLER_STACK_SIZE * 1024);
    }

    g_kernel32_SetThreadStackGuaranteeCalled++;

    if (*guarantee == 0) {
        *guarantee = 0;
        return 1;
    } else {
        *guarantee = 0;
        return 0;
    }
}

static void WINAPI
stack_reserve_half_the_factor(PULONG_PTR low, PULONG_PTR high)
{
    *high = SENTRY_HANDLER_STACK_SIZE
        * (SENTRY_THREAD_STACK_GUARANTEE_FACTOR / 2) * 1024;
    *low = 0;
}

static void WINAPI
stack_reserve_exact_factor(PULONG_PTR low, PULONG_PTR high)
{
    *high = SENTRY_HANDLER_STACK_SIZE * SENTRY_THREAD_STACK_GUARANTEE_FACTOR
        * 1024;
    *low = 0;
}

static void WINAPI
stack_reserve_twice_the_factor(PULONG_PTR low, PULONG_PTR high)
{
    *high = SENTRY_HANDLER_STACK_SIZE * SENTRY_THREAD_STACK_GUARANTEE_FACTOR * 2
        * 1024;
    *low = 0;
}

static void WINAPI
stack_reserve_exact_factor_minus_one(PULONG_PTR low, PULONG_PTR high)
{
    *high = ((SENTRY_HANDLER_STACK_SIZE * SENTRY_THREAD_STACK_GUARANTEE_FACTOR)
                - 1)
        * 1024;
    *low = 0;
}
#endif

SENTRY_TEST(stack_guarantee)
{
#if !defined(SENTRY_PLATFORM_WINDOWS)
    SKIP_TEST();
#else
    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = no_previous_guarantee;
    uint32_t stack_guarantee_in_bytes = SENTRY_HANDLER_STACK_SIZE * 1024;
    TEST_CHECK_INT_EQUAL(
        sentry_set_thread_stack_guarantee(stack_guarantee_in_bytes), 1);
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 2);

    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = guarantee_already_set;
    TEST_CHECK_INT_EQUAL(
        sentry_set_thread_stack_guarantee(stack_guarantee_in_bytes), 0);
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 1);

    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = guarantee_fails_in_query;
    TEST_CHECK_INT_EQUAL(
        sentry_set_thread_stack_guarantee(stack_guarantee_in_bytes), 0);
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 1);

    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = guarantee_fails_in_setter;
    TEST_CHECK_INT_EQUAL(
        sentry_set_thread_stack_guarantee(stack_guarantee_in_bytes), 0);
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 2);

    // reset the globals
    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = NULL;
#endif
}

SENTRY_TEST(stack_guarantee_auto_init)
{
#if !defined(SENTRY_PLATFORM_WINDOWS)
    SKIP_TEST();
#else
    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = no_previous_guarantee;
    g_kernel32_GetCurrentThreadStackLimits = stack_reserve_half_the_factor;

    sentry__set_default_thread_stack_guarantee();
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 0);

    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = no_previous_guarantee;
    g_kernel32_GetCurrentThreadStackLimits
        = stack_reserve_exact_factor_minus_one;

    sentry__set_default_thread_stack_guarantee();
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 0);

    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = no_previous_guarantee;
    g_kernel32_GetCurrentThreadStackLimits = stack_reserve_exact_factor;

    sentry__set_default_thread_stack_guarantee();
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 2);

    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = no_previous_guarantee;
    g_kernel32_GetCurrentThreadStackLimits = stack_reserve_twice_the_factor;

    sentry__set_default_thread_stack_guarantee();
    TEST_CHECK_INT_EQUAL(g_kernel32_SetThreadStackGuaranteeCalled, 2);

    // reset globals
    g_kernel32_SetThreadStackGuaranteeCalled = 0;
    g_kernel32_SetThreadStackGuarantee = NULL;
    g_kernel32_GetCurrentThreadStackLimits = NULL;
#endif
}

SENTRY_TEST(sigaltstack)
{
#if !defined(SENTRY_PLATFORM_UNIX) || defined(SENTRY_PLATFORM_PS)
    SKIP_TEST();
#else
    const size_t size = 64 * 1024;
    stack_t old_stack;
    TEST_ASSERT_INT_EQUAL(sigaltstack(NULL, &old_stack), 0);
    stack_t disabled = { 0 };
    disabled.ss_size = size;
    disabled.ss_flags = SS_DISABLE;
    TEST_ASSERT_INT_EQUAL(sigaltstack(&disabled, NULL), 0);

    stack_t stack;
    TEST_ASSERT_INT_EQUAL(sentry__setup_sigaltstack(&stack, size, "test"), 0);
    TEST_CHECK(!!stack.ss_sp);

    stack_t current;
    TEST_ASSERT_INT_EQUAL(sigaltstack(NULL, &current), 0);
    TEST_CHECK(current.ss_sp == stack.ss_sp);
    TEST_CHECK_INT_EQUAL(current.ss_size, size);
    TEST_CHECK_INT_EQUAL(current.ss_flags, 0);

    stack_t other;
    TEST_ASSERT_INT_EQUAL(
        sentry__setup_sigaltstack(&other, size * 2, "test"), 0);
    TEST_CHECK(!other.ss_sp);
    sentry__teardown_sigaltstack(&other);
    TEST_ASSERT_INT_EQUAL(sigaltstack(NULL, &current), 0);
    TEST_CHECK(current.ss_sp == stack.ss_sp);
    TEST_CHECK_INT_EQUAL(current.ss_size, size);
    TEST_CHECK_INT_EQUAL(current.ss_flags, 0);

    sentry__teardown_sigaltstack(&stack);
    TEST_CHECK(!stack.ss_sp);
    TEST_ASSERT_INT_EQUAL(sigaltstack(NULL, &current), 0);
    TEST_CHECK_INT_EQUAL(current.ss_flags, SS_DISABLE);
    if (!(old_stack.ss_flags & SS_DISABLE)) {
        TEST_ASSERT_INT_EQUAL(sigaltstack(&old_stack, NULL), 0);
    }
#endif
}

#if defined(SENTRY_PLATFORM_LINUX)
extern bool parse_proc_kib(const char *text, const char *key, uint64_t *value);
extern bool parse_statm_resident(const char *statm, uint64_t *resident);
#endif

SENTRY_TEST(memory_proc_parsing)
{
#if !defined(SENTRY_PLATFORM_LINUX)
    SKIP_TEST();
#else
    const char *meminfo = "MemTotal:       32562356 kB\n"
                          "MemFree:         1234567 kB\n"
                          "MemAvailable:   20123456 kB\n"
                          "Buffers:          123456 kB\n";
    uint64_t value = 0;
    TEST_CHECK(parse_proc_kib(meminfo, "MemTotal:", &value));
    TEST_CHECK_UINT64_EQUAL(value, 32562356ULL * 1024);
    TEST_CHECK(parse_proc_kib(meminfo, "MemAvailable:", &value));
    TEST_CHECK_UINT64_EQUAL(value, 20123456ULL * 1024);
    TEST_CHECK(parse_proc_kib("MemAvailable: 0 kB\n", "MemAvailable:", &value));
    TEST_CHECK_UINT64_EQUAL(value, 0);
    TEST_CHECK(!parse_proc_kib(
        "MemTotal: 1024 kB\nMemFree: 512 kB\n", "MemAvailable:", &value));
    TEST_CHECK(!parse_proc_kib("", "MemTotal:", &value));

    TEST_CHECK(parse_statm_resident("1234567 1834 1024 52 0 4321 0\n", &value));
    TEST_CHECK_UINT64_EQUAL(value, 1834);
    TEST_CHECK(parse_statm_resident("0 0 0 0 0 0 0\n", &value));
    TEST_CHECK_UINT64_EQUAL(value, 0);
    TEST_CHECK(!parse_statm_resident("", &value));
#endif
}

#if !defined(SENTRY_PLATFORM_ANDROID)                                          \
    && (defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_MACOS)       \
        || defined(SENTRY_PLATFORM_WINDOWS))
#    define HAS_MEMORY_CONTEXT

static void
check_memory_context(sentry_envelope_t *envelope, void *data)
{
    uint64_t *called = data;
    *called += 1;

    sentry_value_t event = sentry_envelope_get_event(envelope);
    bool is_transaction = sentry_value_is_null(event);
    if (is_transaction) {
        event = sentry_envelope_get_transaction(envelope);
    }
    sentry_value_t contexts = sentry_value_get_by_key(event, "contexts");
    sentry_value_t device = sentry_value_get_by_key(contexts, "device");
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(device, "model")), "x");

    uint64_t memory_size = sentry_value_as_uint64(
        sentry_value_get_by_key(device, "memory_size"));
    uint64_t free_memory = sentry_value_as_uint64(
        sentry_value_get_by_key(device, "free_memory"));
    uint64_t app_memory = sentry_value_as_uint64(sentry_value_get_by_key(
        sentry_value_get_by_key(contexts, "app"), "app_memory"));
    if (is_transaction) {
        TEST_CHECK_UINT64_EQUAL(memory_size, 0);
        TEST_CHECK_UINT64_EQUAL(free_memory, 1);
        TEST_CHECK_UINT64_EQUAL(app_memory, 0);
    } else if (*called == 2) {
        TEST_CHECK_UINT64_EQUAL(free_memory, 2);
        TEST_CHECK(memory_size > 0);
        TEST_CHECK(app_memory > 0);
    } else {
        TEST_CHECK(free_memory > 1);
        TEST_CHECK(memory_size >= free_memory);
        TEST_CHECK(app_memory > 0);
    }

    sentry_envelope_free(envelope);
}
#endif

SENTRY_TEST(memory_context)
{
#ifndef HAS_MEMORY_CONTEXT
    SKIP_TEST();
#else
    uint64_t called = 0;
    SENTRY_TEST_OPTIONS_NEW(options);
    sentry_options_set_dsn(options, "https://foo@sentry.invalid/42");
    sentry_transport_t *transport = sentry_transport_new(check_memory_context);
    sentry_transport_set_state(transport, &called);
    sentry_options_set_transport(options, transport);
    sentry_options_set_traces_sample_rate(options, 1.0);
    sentry_init(options);

    sentry_value_t device = sentry_value_new_object();
    sentry_value_set_by_key(device, "model", sentry_value_new_string("x"));
    sentry_value_set_by_key(device, "free_memory", sentry_value_new_uint64(1));
    sentry_set_context("device", device);

    sentry_capture_event(sentry_value_new_event());

    sentry_value_t event = sentry_value_new_event();
    sentry_value_t contexts = sentry_value_new_object();
    device = sentry_value_new_object();
    sentry_value_set_by_key(device, "free_memory", sentry_value_new_uint64(2));
    sentry_value_set_by_key(contexts, "device", device);
    sentry_value_set_by_key(event, "contexts", contexts);
    sentry_capture_event(event);

    sentry_transaction_context_t *tx_ctx
        = sentry_transaction_context_new("tx", "op");
    sentry_transaction_t *tx
        = sentry_transaction_start(tx_ctx, sentry_value_new_null());
    sentry_transaction_finish(tx);

    sentry_close();
    TEST_CHECK_INT_EQUAL(called, 3);
#endif
}
