#include "sentry_elf.h"
#include "sentry_path.h"
#include "sentry_testsupport.h"

#ifdef SENTRY_PLATFORM_LINUX
#    include "modulefinder/sentry_modulefinder_linux.h"
#    include "sentry_string.h"
#    include <dlfcn.h>
#    include <fcntl.h>
#    include <limits.h>
#    include <link.h>
#    include <stdlib.h>
#    include <sys/auxv.h>
#    include <sys/mman.h>
#    include <unistd.h>
#endif
#if defined(SENTRY_PLATFORM_WINDOWS) && !defined(SENTRY_PLATFORM_XBOX)
#    include "sentry_string.h"
#    include <winternl.h>
#endif

SENTRY_TEST(module_finder)
{
#if defined(SENTRY_PLATFORM_NX)
    SKIP_TEST();
#endif

    // make sure that we are able to do multiple cleanup cycles
    sentry_value_decref(sentry_get_modules_list());
    sentry_clear_modulecache();

    sentry_value_t modules = sentry_get_modules_list();
    TEST_CHECK(sentry_value_get_length(modules) > 0);
    TEST_CHECK(sentry_value_is_frozen(modules));

    bool found_test = false;
    for (size_t i = 0; i < sentry_value_get_length(modules); i++) {
        sentry_value_t mod = sentry_value_get_by_index(modules, i);
        sentry_value_t name = sentry_value_get_by_key(mod, "code_file");
        const char *name_str = sentry_value_as_string(name);
        if (strstr(name_str, "sentry_test_unit")) {
            // our tests should also have at least a debug_id on all platforms
            sentry_value_t debug_id = sentry_value_get_by_key(mod, "debug_id");
            TEST_CHECK(
                sentry_value_get_type(debug_id) == SENTRY_VALUE_TYPE_STRING);

            found_test = true;
        }
    }
    sentry_value_decref(modules);

    TEST_CHECK(found_test);

    sentry_clear_modulecache();
}

SENTRY_TEST(module_addr)
{
#if !defined(SENTRY_PLATFORM_LINUX)
    SKIP_TEST();
#else
    sentry_module_t module = { 0 };
    module.num_mappings = 3;
    // |    |    |    |    |    |    |    |
    //           00000          1111111111
    module.mappings[0].offset = 0;
    module.mappings[0].size = 5;
    module.mappings[0].addr = 10;
    // here is a gap in the address space of size 10
    module.mappings[1].offset = 5;
    module.mappings[1].size = 10;
    module.mappings[1].addr = 25;

    void *ptr;

    ptr = sentry__module_get_addr(&module, 0, 5);
    TEST_CHECK(ptr == (void *)10);

    ptr = sentry__module_get_addr(&module, 0, 6);
    TEST_CHECK(ptr == NULL); // not contiguous

    ptr = sentry__module_get_addr(&module, 7, 8);
    TEST_CHECK(ptr == (void *)27);

    ptr = sentry__module_get_addr(&module, 7, 9);
    TEST_CHECK(ptr == NULL); // too big

    ptr = sentry__module_get_addr(&module, 1, UINT64_MAX);
    TEST_CHECK(ptr == NULL); // size overflows

    module.offset_in_inode = 10;
    ptr = sentry__module_get_addr(&module, UINT64_MAX - 8, 1);
    TEST_CHECK(ptr == NULL); // mapping offset underflows
#endif
}

SENTRY_TEST(elf_metadata_section)
{
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    char tmp_path[] = "/tmp/sentry-native-elf-section-XXXXXX";
    int fd = mkstemp(tmp_path);
    TEST_ASSERT(fd >= 0);
    TEST_ASSERT(write(fd, "test", 4) == 4);

    char *buf = sentry__elf_read_metadata_section(fd, 1, 3);
    TEST_ASSERT(!!buf);
    TEST_CHECK(memcmp(buf, "est", 3) == 0);
    sentry_free(buf);

    TEST_CHECK(!sentry__elf_read_metadata_section(
        fd, 0, SENTRY_ELF_MAX_METADATA_SECTION_SIZE + 1));
    TEST_CHECK(!sentry__elf_read_metadata_section(fd, UINT64_MAX, 1));

    close(fd);
    unlink(tmp_path);
#endif
}

SENTRY_TEST(procmaps_parser)
{
#if !defined(SENTRY_PLATFORM_LINUX) || __SIZEOF_POINTER__ != 8
    SKIP_TEST();
#else
    sentry_parsed_module_t mod;
    char contents[]
        = "7fdb549ce000-7fdb54bb5000 r-xp 00000000 08:01 3803938       "
          "             /lib/x86_64-linux-gnu/libc-2.27.so\n"
          "7f14753de000-7f14755de000 ---p 001e7000 08:01 3803938       "
          "             /lib/x86_64-linux-gnu/libc-2.27.so\n"
          "7fe714493000-7fe714494000 rw-p 00000000 00:00 0\n"
          "7fff8ca67000-7fff8ca88000 rw-p 00000000 00:00 0             "
          "             [vdso]";
    char *lines = contents;
    int read;

    read = sentry__procmaps_parse_module_line(lines, &mod);
    lines += read;
    TEST_CHECK(read);
    TEST_CHECK(mod.start == 0x7fdb549ce000);
    TEST_CHECK(mod.end == 0x7fdb54bb5000);
    TEST_CHECK(strncmp(mod.file.ptr, "/lib/x86_64-linux-gnu/libc-2.27.so",
                   mod.file.len)
        == 0);

    read = sentry__procmaps_parse_module_line(lines, &mod);
    lines += read;
    TEST_CHECK(read);
    TEST_CHECK(mod.start == 0x7f14753de000);
    TEST_CHECK(mod.end == 0x7f14755de000);

    read = sentry__procmaps_parse_module_line(lines, &mod);
    lines += read;
    TEST_CHECK(read);
    TEST_CHECK(mod.start == 0x7fe714493000);
    TEST_CHECK(mod.end == 0x7fe714494000);
    TEST_CHECK(mod.file.ptr == NULL);

    read = sentry__procmaps_parse_module_line(lines, &mod);
    lines += read;
    TEST_CHECK(read);
    TEST_CHECK(mod.start == 0x7fff8ca67000);
    TEST_CHECK(mod.end == 0x7fff8ca88000);
    TEST_CHECK(strncmp(mod.file.ptr, "[vdso]", mod.file.len) == 0);

    read = sentry__procmaps_parse_module_line(lines, &mod);
    TEST_CHECK(!read);
#endif
}

SENTRY_TEST(elf_find_note)
{
#if !defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    uint8_t note4[] = {
        0x05, 0x00, 0x00, 0x00, // n_namesz
        0x04, 0x00, 0x00, 0x00, // n_descsz
        0x34, 0x12, 0x00, 0x00, // n_type
        'T', 'E', 'S', 'T', '!', 0xaa, 0xbb, 0xcc, // 4-byte padding
        0xca, 0xfe, 0xba, 0xbe, // descriptor
    };
    uint8_t note8[] = {
        0x05, 0x00, 0x00, 0x00, // n_namesz
        0x04, 0x00, 0x00, 0x00, // n_descsz
        0x34, 0x12, 0x00, 0x00, // n_type
        'T', 'E', 'S', 'T', '!', 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff,
        0x11, // 8-byte padding
        0xde, 0xad, 0xbe, 0xef, // descriptor
    };
    size_t desc_size = 0;
    const uint8_t *desc = sentry__elf_find_note(
        note4, sizeof(note4), 4, 0x1234, "TEST!", 5, &desc_size);

    TEST_CHECK(desc == note4 + 20);
    TEST_CHECK(desc_size == 4);
    TEST_CHECK(memcmp(desc, "\xca\xfe\xba\xbe", desc_size) == 0);

    desc = sentry__elf_find_note(
        note8, sizeof(note8), 8, 0x1234, "TEST!", 5, &desc_size);

    TEST_CHECK(desc == note8 + 24);
    TEST_CHECK(desc_size == 4);
    TEST_CHECK(memcmp(desc, "\xde\xad\xbe\xef", desc_size) == 0);
#endif
}

#ifdef SENTRY_PLATFORM_LINUX
static void
parse_elf_and_check_code_and_build_id(const char *rel_elf_path,
    const char *expected_code_id, const char *expected_debug_id)
{
    sentry_path_t *path = sentry__path_from_str(__FILE__);
    sentry_path_t *dir = sentry__path_dir(path);
    sentry__path_free(path);

    sentry_module_t module = { 0 };
    module.num_mappings = 1;

    sentry_value_t value = sentry_value_new_object();
    sentry_path_t *elf_path = sentry__path_join_str(dir, rel_elf_path);
    size_t file_size = 0;
    char *buf = sentry__path_read_to_buffer(elf_path, &file_size);
    sentry__path_free(elf_path);
    module.mappings[0].addr = (uint64_t)(uintptr_t)buf;
    module.mappings[0].size = file_size;

    TEST_CHECK(sentry__procmaps_read_ids_from_elf(value, &module));
    sentry_free(buf);
    sentry__path_free(dir);

    if (expected_code_id) {
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(value, "code_id")),
            expected_code_id);
    } else {
        TEST_CHECK(
            sentry_value_is_null(sentry_value_get_by_key(value, "code_id")));
    }

    // The debug-id should always be non-NULL
    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(value, "debug_id")),
        expected_debug_id);

    sentry_value_decref(value);
}
#endif

SENTRY_TEST(build_id_parser)
{
    // skipping this on android because it does not have access to the fixtures
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    parse_elf_and_check_code_and_build_id("../fixtures/with-buildid.so",
        "1c304742f114215453a8a777f6cdb3a2b8505e11",
        "4247301c-14f1-5421-53a8-a777f6cdb3a2");

    parse_elf_and_check_code_and_build_id("../fixtures/without-buildid-phdr.so",
        "1c304742f114215453a8a777f6cdb3a2b8505e11",
        "4247301c-14f1-5421-53a8-a777f6cdb3a2");

    parse_elf_and_check_code_and_build_id("../fixtures/sentry_example",
        "b4c24a6cc995c17fb18a65184a65863cfc01c673",
        "6c4ac2b4-95c9-7fc1-b18a-65184a65863c");

    parse_elf_and_check_code_and_build_id("../fixtures/without-buildid.so",
        NULL, "29271919-a2ef-129d-9aac-be85a0948d9c");

    parse_elf_and_check_code_and_build_id("../fixtures/libstdc++.so", NULL,
        "7fa824da-38f1-b87c-04df-718fda64990c");
#endif
}

#ifdef SENTRY_PLATFORM_LINUX
static void
read_elf_file_and_check_code_and_build_id(const char *rel_elf_path,
    const char *expected_code_id, const char *expected_debug_id)
{
    sentry_path_t *path = sentry__path_from_str(__FILE__);
    sentry_path_t *dir = sentry__path_dir(path);
    sentry__path_free(path);

    sentry_path_t *elf_path = sentry__path_join_str(dir, rel_elf_path);
    size_t file_size = 0;
    char *buf = sentry__path_read_to_buffer(elf_path, &file_size);
    sentry__path_free(elf_path);
    sentry__path_free(dir);

    // store the ELF at an offset, like a library inside an APK
    char tmp_path[] = "/tmp/sentry-native-elf-XXXXXX";
    sentry_module_t module = { 0 };
    module.is_file = true;
    module.fd = mkstemp(tmp_path);
    module.offset_in_inode = 4096;
    TEST_ASSERT(module.fd >= 0);
    TEST_ASSERT(pwrite(module.fd, buf, file_size, 4096) == (ssize_t)file_size);
    sentry_free(buf);

    sentry_value_t value = sentry_value_new_object();
    TEST_CHECK(sentry__procmaps_read_ids_from_elf(value, &module));
    close(module.fd);
    unlink(tmp_path);

    if (expected_code_id) {
        TEST_CHECK_STRING_EQUAL(
            sentry_value_as_string(sentry_value_get_by_key(value, "code_id")),
            expected_code_id);
    } else {
        TEST_CHECK(
            sentry_value_is_null(sentry_value_get_by_key(value, "code_id")));
    }

    TEST_CHECK_STRING_EQUAL(
        sentry_value_as_string(sentry_value_get_by_key(value, "debug_id")),
        expected_debug_id);

    sentry_value_decref(value);
}
#endif

SENTRY_TEST(build_id_from_file)
{
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    read_elf_file_and_check_code_and_build_id("../fixtures/with-buildid.so",
        "1c304742f114215453a8a777f6cdb3a2b8505e11",
        "4247301c-14f1-5421-53a8-a777f6cdb3a2");

    read_elf_file_and_check_code_and_build_id(
        "../fixtures/without-buildid-phdr.so",
        "1c304742f114215453a8a777f6cdb3a2b8505e11",
        "4247301c-14f1-5421-53a8-a777f6cdb3a2");

    read_elf_file_and_check_code_and_build_id("../fixtures/without-buildid.so",
        NULL, "29271919-a2ef-129d-9aac-be85a0948d9c");
#endif
}

SENTRY_TEST(module_finder_remapped_image)
{
#if !defined(SENTRY_PLATFORM_LINUX) || !defined(MAP_FIXED_NOREPLACE)
    SKIP_TEST();
#else
    Dl_info info;
    TEST_ASSERT(dladdr((void *)&sentry_get_modules_list, &info) != 0);
    uint64_t base = (uint64_t)(uintptr_t)info.dli_fbase;

    char path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    TEST_ASSERT(len > 0);
    path[len] = '\0';

    int fd = open(path, O_RDONLY);
    TEST_ASSERT(fd >= 0);

    // map the ELF header of the executable again, further below than its
    // load spans, and reserve the gap to keep other modules out of it
    const ElfW(Phdr) *phdrs = (const ElfW(Phdr) *)getauxval(AT_PHDR);
    uint64_t span = 0;
    for (size_t i = 0; i < getauxval(AT_PHNUM); i++) {
        if (phdrs[i].p_type == PT_LOAD
            && phdrs[i].p_vaddr + phdrs[i].p_memsz > span) {
            span = phdrs[i].p_vaddr + phdrs[i].p_memsz;
        }
    }
    uint64_t page = (uint64_t)getpagesize();
    uint64_t gap = (span + page - 1) & ~(page - 1);
    void *addr = (void *)(uintptr_t)(base - gap);
    void *reserved = MAP_FAILED;
    if (gap < base) {
        reserved = mmap(addr, gap, PROT_NONE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE,
            -1, 0);
    }
    if (reserved != addr) {
        if (reserved != MAP_FAILED) {
            munmap(reserved, gap);
        }
        close(fd);
        SKIP_TEST();
    }
    void *header = mmap(addr, page, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
    close(fd);

    sentry_clear_modulecache();
    sentry_value_t modules = sentry_get_modules_list();
    munmap(addr, gap);
    TEST_CHECK(header == addr);

    char expected[32];
    sentry__addr_to_string(expected, sizeof(expected), base);

    bool found = false;
    for (size_t i = 0; i < sentry_value_get_length(modules); i++) {
        sentry_value_t mod = sentry_value_get_by_index(modules, i);
        const char *image_addr = sentry_value_as_string(
            sentry_value_get_by_key(mod, "image_addr"));
        found |= strcmp(image_addr, expected) == 0;
    }
    sentry_value_decref(modules);
    sentry_clear_modulecache();

    TEST_CHECK(found);
    TEST_MSG("Expected a module at %s", expected);
#endif
}

SENTRY_TEST(module_finder_nt_path)
{
#if !defined(SENTRY_PLATFORM_WINDOWS) || defined(SENTRY_PLATFORM_XBOX)
    SKIP_TEST();
#else
    HMODULE exe = GetModuleHandleW(NULL);
    wchar_t path[MAX_PATH];
    TEST_ASSERT(GetModuleFileNameW(exe, path, MAX_PATH) > 0);

    HANDLE file = CreateFileW(path, 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
        OPEN_EXISTING, 0, NULL);
    TEST_ASSERT(file != INVALID_HANDLE_VALUE);
    wchar_t nt_path[MAX_PATH];
    DWORD len
        = GetFinalPathNameByHandleW(file, nt_path, MAX_PATH, VOLUME_NAME_NT);
    CloseHandle(file);
    if (len == 0) {
        // e.g. Wine's unix drive has no NT device path
        SKIP_TEST();
    }
    TEST_ASSERT(len < MAX_PATH);

    UNICODE_STRING *name = NULL;
    PPEB peb = NtCurrentTeb()->ProcessEnvironmentBlock;
    LIST_ENTRY *head = &peb->Ldr->InMemoryOrderModuleList;
    for (LIST_ENTRY *it = head->Flink; it != head && !name; it = it->Flink) {
        LDR_DATA_TABLE_ENTRY *entry
            = CONTAINING_RECORD(it, LDR_DATA_TABLE_ENTRY, InMemoryOrderLinks);
        if (entry->DllBase == exe) {
            name = &entry->FullDllName;
        }
    }
    TEST_ASSERT(!!name);

    char *expected = sentry__string_from_wstr(nt_path);
    TEST_ASSERT(!!expected);

    // rename the loader entry to its NT path (e.g. hotpatch images)
    UNICODE_STRING original = *name;
    name->Buffer = nt_path;
    name->Length = (USHORT)(len * sizeof(wchar_t));
    name->MaximumLength = (USHORT)sizeof(nt_path);

    sentry_clear_modulecache();
    sentry_value_t modules = sentry_get_modules_list();
    *name = original;

    bool found = false;
    for (size_t i = 0; i < sentry_value_get_length(modules); i++) {
        sentry_value_t mod = sentry_value_get_by_index(modules, i);
        const char *code_file
            = sentry_value_as_string(sentry_value_get_by_key(mod, "code_file"));
        found |= strcmp(code_file, expected) == 0;
    }
    sentry_value_decref(modules);
    sentry_clear_modulecache();

    TEST_CHECK(found);
    TEST_MSG("Expected a module at %s", expected);
    sentry_free(expected);
#endif
}
