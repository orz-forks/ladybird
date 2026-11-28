/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/ByteBuffer.h>
#include <AK/Endian.h>
#include <AK/LexicalPath.h>
#include <LibCore/Directory.h>
#include <LibCore/File.h>
#include <LibSandbox/Sandbox.h>
#include <LibSandbox/Seccomp.h>
#include <LibTest/TestCase.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <link.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/landlock.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

// Makes the kernel answer the Landlock version probe with the given errno (0 makes the probe return an ABI of 0), then
// asks for a sandbox in a child process. Whatever else the kernel can do, a helper must still get one, and it must keep
// the helper from its files at once.
static bool can_restrict_filesystem_when_version_probe_returns(u32 error)
{
    char file_template[] = "/tmp/lb-landlock-XXXXXX";
    auto file_fd = mkstemp(file_template);
    VERIFY(file_fd >= 0);
    close(file_fd);

    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        sock_filter filter[] = {
            BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
            BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_landlock_create_ruleset, 0, 1),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (error & SECCOMP_RET_DATA)),
            BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        };
        sock_fprog program {
            .len = sizeof(filter) / sizeof(filter[0]),
            .filter = filter,
        };
        if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0 || prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) < 0)
            _exit(2);

        if (Sandbox::restrict_filesystem().is_error())
            _exit(1);
        auto fd = open(file_template, O_RDONLY | O_CLOEXEC);
        _exit(fd < 0 && errno == EACCES ? 0 : 3);
    }

    int status = 0;
    VERIFY(waitpid(child, &status, 0) == child);
    (void)unlink(file_template);
    VERIFY(WIFEXITED(status));
    VERIFY(WEXITSTATUS(status) == 0 || WEXITSTATUS(status) == 1 || WEXITSTATUS(status) == 3);
    return WEXITSTATUS(status) == 0;
}

TEST_CASE(a_kernel_without_landlock_still_gets_a_sandbox)
{
    EXPECT(can_restrict_filesystem_when_version_probe_returns(ENOSYS));
}

TEST_CASE(a_kernel_with_landlock_disabled_still_gets_a_sandbox)
{
    EXPECT(can_restrict_filesystem_when_version_probe_returns(EOPNOTSUPP));
}

TEST_CASE(a_landlock_abi_of_zero_still_gets_a_sandbox)
{
    EXPECT(can_restrict_filesystem_when_version_probe_returns(0));
}

TEST_CASE(a_container_that_blocks_landlock_still_gets_a_sandbox)
{
    EXPECT(can_restrict_filesystem_when_version_probe_returns(EPERM));
}

TEST_CASE(a_process_with_a_second_thread_refuses_the_sandbox)
{
    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        int pipe_fds[2];
        if (pipe(pipe_fds) < 0)
            _exit(2);

        // The thread waits on the pipe, so it is still there when we ask for the sandbox.
        pthread_t thread;
        auto wait_for_pipe = [](void* argument) -> void* {
            char byte;
            auto nread = read(*static_cast<int*>(argument), &byte, 1);
            (void)nread;
            return nullptr;
        };
        if (pthread_create(&thread, nullptr, wait_for_pipe, &pipe_fds[0]) != 0)
            _exit(2);

        auto result = Sandbox::restrict_filesystem();
        _exit(result.is_error() ? 0 : 1);
    }

    int status = 0;
    VERIFY(waitpid(child, &status, 0) == child);
    VERIFY(WIFEXITED(status));
    EXPECT_EQ(WEXITSTATUS(status), 0);
}

#ifdef LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET
TEST_CASE(abstract_unix_sockets_outside_the_landlock_domain_are_unreachable)
{
    auto abi = syscall(__NR_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 6) {
        warnln("Skipping abstract UNIX socket scoping test: Landlock ABI 6 is required");
        return;
    }

    auto receiver = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    VERIFY(receiver >= 0);
    // Autobind chooses a unique abstract address without needing a file on disk.
    sockaddr_un address {};
    address.sun_family = AF_UNIX;
    VERIFY(bind(receiver, reinterpret_cast<sockaddr*>(&address), sizeof(sa_family_t)) == 0);
    socklen_t address_length = sizeof(address);
    VERIFY(getsockname(receiver, reinterpret_cast<sockaddr*>(&address), &address_length) == 0);

    auto sender = socket(AF_UNIX, SOCK_DGRAM, 0);
    VERIFY(sender >= 0);
    VERIFY(sendto(sender, "k", 1, 0, reinterpret_cast<sockaddr*>(&address), address_length) == 1);
    char byte = 0;
    VERIFY(recv(receiver, &byte, 1, 0) == 1);
    VERIFY(byte == 'k');

    int handed_over[2];
    VERIFY(socketpair(AF_UNIX, SOCK_STREAM, 0, handed_over) == 0);

    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        MUST(Sandbox::install_no_new_privileges());
        MUST(Sandbox::restrict_filesystem());

        // No seccomp policy is installed: these refusals must come from Landlock.
        VERIFY(connect(sender, reinterpret_cast<sockaddr*>(&address), address_length) == -1);
        VERIFY(errno == EPERM);
        VERIFY(sendto(sender, "k", 1, 0, reinterpret_cast<sockaddr*>(&address), address_length) == -1);
        VERIFY(errno == EPERM);

        char payload = 'k';
        iovec io { .iov_base = &payload, .iov_len = 1 };
        msghdr message {};
        message.msg_name = &address;
        message.msg_namelen = address_length;
        message.msg_iov = &io;
        message.msg_iovlen = 1;
        VERIFY(sendmsg(sender, &message, 0) == -1);
        VERIFY(errno == EPERM);

        // Existing IPC channels remain usable after entering the Landlock domain.
        VERIFY(send(handed_over[0], &payload, 1, 0) == 1);
        VERIFY(recv(handed_over[1], &payload, 1, 0) == 1);
        VERIFY(payload == 'k');
        _exit(0);
    }

    int status = 0;
    VERIFY(waitpid(child, &status, 0) == child);
    EXPECT(WIFEXITED(status));
    if (WIFEXITED(status))
        EXPECT_EQ(WEXITSTATUS(status), 0);
    EXPECT_EQ(recv(receiver, &byte, 1, 0), -1);
    EXPECT_EQ(errno, EAGAIN);
    VERIFY(close(handed_over[0]) == 0);
    VERIFY(close(handed_over[1]) == 0);
    VERIFY(close(sender) == 0);
    VERIFY(close(receiver) == 0);
}
#endif

#ifdef LANDLOCK_SCOPE_SIGNAL
TEST_CASE(signals_stay_within_the_landlock_process_tree)
{
    auto abi = syscall(__NR_landlock_create_ruleset, nullptr, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 6) {
        warnln("Skipping signal scoping test: Landlock ABI 6 is required");
        return;
    }

    auto parent = getpid();
    auto child = fork();
    VERIFY(child >= 0);
    if (child == 0) {
        MUST(Sandbox::install_no_new_privileges());
        MUST(Sandbox::restrict_filesystem());
        VERIFY(Sandbox::signals_stay_within_the_process_tree());
        Sandbox::SeccompPolicy policy;
        policy.allow_common_runtime();
        policy.allow_process_creation();
        policy.allow_file_descriptor_operations();
        MUST(policy.install());

        VERIFY(syscall(__NR_tgkill, parent, parent, 0) == -1);
        VERIFY(errno == EPERM);
        auto grandchild = fork();
        VERIFY(grandchild >= 0);
        if (grandchild == 0) {
            VERIFY(syscall(__NR_tgkill, getpid(), syscall(__NR_gettid), 0) == 0);
            VERIFY(syscall(__NR_tgkill, parent, parent, 0) == -1);
            VERIFY(errno == EPERM);
            _exit(0);
        }
        int status = 0;
        VERIFY(waitpid(grandchild, &status, 0) == grandchild);
        VERIFY(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        _exit(0);
    }
    int status = 0;
    VERIFY(waitpid(child, &status, 0) == child);
    EXPECT(WIFEXITED(status));
    if (WIFEXITED(status))
        EXPECT_EQ(WEXITSTATUS(status), 0);
}
#endif

TEST_CASE(gpu_driver_paths_include_each_mesa_shader_cache_in_the_cache_directory)
{
    char directory_template[] = "/tmp/lb-mesa-caches-XXXXXX";
    VERIFY(mkdtemp(directory_template));
    auto directory = ByteString { directory_template };
    VERIFY(unsetenv("MESA_SHADER_CACHE_DIR") == 0);
    VERIFY(unsetenv("MESA_DISK_CACHE_SINGLE_FILE") == 0);
    VERIFY(unsetenv("MESA_DISK_CACHE_DATABASE") == 0);
    VERIFY(setenv("XDG_CACHE_HOME", directory.characters(), 1) == 0);

    auto has_writable_rule_for = [](Vector<Sandbox::PathRule> const& rules, ByteString const& path) {
        return any_of(rules, [&](auto const& rule) { return rule.path == path && rule.access == Sandbox::PathRule::Access::ReadWrite; });
    };
    auto cache = [&](StringView name) { return ByteString::formatted("{}/{}", directory, name); };

    Vector<Sandbox::PathRule> rules;
    EXPECT(!Sandbox::add_gpu_driver_paths(rules).is_error());
    EXPECT(has_writable_rule_for(rules, cache("mesa_shader_cache"sv)));
    EXPECT(!has_writable_rule_for(rules, cache("mesa_shader_cache_sf"sv)));
    EXPECT(!has_writable_rule_for(rules, cache("mesa_shader_cache_db"sv)));

    // RADV keeps a cache of its built-in shaders of its own, which only a machine with an AMD GPU needs.
    bool has_amd_gpu = false;
    auto flags = static_cast<Core::DirIterator::Flags>(Core::DirIterator::SkipDots | Core::DirIterator::NoStat);
    // A machine with no DRM devices, as in some containers, has no AMD GPU either.
    (void)Core::Directory::for_each_entry("/sys/class/drm"sv, flags, [&](Core::DirectoryEntry const& entry, Core::Directory const&) -> ErrorOr<IterationDecision> {
        if (!entry.name.starts_with("renderD"sv))
            return IterationDecision::Continue;
        auto vendor = Core::File::open(ByteString::formatted("/sys/class/drm/{}/device/vendor", entry.name), Core::File::OpenMode::Read);
        if (vendor.is_error())
            return IterationDecision::Continue;
        auto contents = MUST(vendor.value()->read_until_eof());
        if (StringView { contents }.trim_whitespace() == "0x1002"sv)
            has_amd_gpu = true;
        return IterationDecision::Continue;
    });
    EXPECT_EQ(has_writable_rule_for(rules, cache("radv_builtin_shaders"sv)), has_amd_gpu);

    VERIFY(setenv("MESA_DISK_CACHE_SINGLE_FILE", "true", 1) == 0);
    VERIFY(setenv("MESA_DISK_CACHE_DATABASE", "1", 1) == 0);
    rules.clear();
    EXPECT(!Sandbox::add_gpu_driver_paths(rules).is_error());
    EXPECT(has_writable_rule_for(rules, cache("mesa_shader_cache_sf"sv)));
    EXPECT(has_writable_rule_for(rules, cache("mesa_shader_cache_db"sv)));

    VERIFY(unsetenv("MESA_DISK_CACHE_SINGLE_FILE") == 0);
    VERIFY(unsetenv("MESA_DISK_CACHE_DATABASE") == 0);
    VERIFY(unsetenv("XDG_CACHE_HOME") == 0);
    for (auto name : { "mesa_shader_cache"sv, "mesa_shader_cache_sf"sv, "mesa_shader_cache_db"sv, "radv_builtin_shaders"sv, "nvidia"sv })
        (void)rmdir(cache(name).characters());
    (void)rmdir(directory.characters());
}

TEST_CASE(gpu_driver_paths_leave_out_shader_caches_that_cannot_be_used)
{
    char directory_template[] = "/tmp/lb-shader-cache-XXXXXX";
    VERIFY(mkdtemp(directory_template));
    auto directory = ByteString { directory_template };
    auto regular_file = ByteString::formatted("{}/file", directory);
    auto mesa_cache = ByteString::formatted("{}/mesa", directory);
    auto nvidia_cache = ByteString::formatted("{}/nvidia", directory);

    auto fd = open(regular_file.characters(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
    VERIFY(fd >= 0);
    VERIFY(close(fd) == 0);
    VERIFY(setenv("__GL_SHADER_DISK_CACHE_PATH", nvidia_cache.characters(), 1) == 0);

    auto rules_for_mesa_cache = [](char const* mesa_cache_path) {
        VERIFY(setenv("MESA_SHADER_CACHE_DIR", mesa_cache_path, 1) == 0);
        Vector<Sandbox::PathRule> rules;
        EXPECT(!Sandbox::add_gpu_driver_paths(rules).is_error());
        return rules;
    };
    auto has_rule_for = [](Vector<Sandbox::PathRule> const& rules, StringView path) {
        return any_of(rules, [&](auto const& rule) { return rule.path == path; });
    };

    auto rules = rules_for_mesa_cache(regular_file.characters());
    EXPECT(!has_rule_for(rules, regular_file));

    rules = rules_for_mesa_cache("../cache");
    EXPECT(!has_rule_for(rules, "../cache"sv));

    rules = rules_for_mesa_cache(mesa_cache.characters());
    EXPECT(any_of(rules, [&](auto const& rule) {
        return rule.path == mesa_cache && rule.access == Sandbox::PathRule::Access::ReadWrite;
    }));

    VERIFY(unsetenv("MESA_SHADER_CACHE_DIR") == 0);
    VERIFY(unsetenv("__GL_SHADER_DISK_CACHE_PATH") == 0);
    (void)unlink(regular_file.characters());
    (void)rmdir(mesa_cache.characters());
    (void)rmdir(nvidia_cache.characters());
    (void)rmdir(directory.characters());
}

namespace {

// A directory that is removed, with everything in it, at the end of the scope.
class TemporaryDirectory {
public:
    TemporaryDirectory()
    {
        char path_template[] = "/tmp/lb-gpu-driver-XXXXXX";
        VERIFY(mkdtemp(path_template));
        m_root = path_template;
    }

    ~TemporaryDirectory()
    {
        auto remove_entry = [](char const* path, struct stat const*, int, FTW*) { return remove(path); };
        (void)nftw(m_root.characters(), remove_entry, 16, FTW_DEPTH | FTW_PHYS);
    }

    ByteString const& root() const { return m_root; }
    ByteString path(StringView relative_path) const { return LexicalPath::join(m_root, relative_path).string(); }

    void make_directories(std::initializer_list<StringView> relative_paths) const
    {
        for (auto relative_path : relative_paths)
            VERIFY(mkdir(path(relative_path).characters(), 0700) == 0);
    }

private:
    ByteString m_root;
};

// Sets an environment variable until the end of the scope, then puts back what it was.
class ScopedEnvironmentVariable {
public:
    ScopedEnvironmentVariable(char const* name, ByteString const& value)
        : m_name(name)
    {
        if (auto const* old_value = getenv(name))
            m_old_value = ByteString { old_value };
        VERIFY(setenv(name, value.characters(), 1) == 0);
    }

    ~ScopedEnvironmentVariable()
    {
        if (m_old_value.has_value())
            VERIFY(setenv(m_name, m_old_value->characters(), 1) == 0);
        else
            VERIFY(unsetenv(m_name) == 0);
    }

private:
    char const* m_name;
    Optional<ByteString> m_old_value;
};

struct ElfLibrary {
    Vector<ByteString> needed;
    Optional<ByteString> runpath {};
    Optional<ByteString> rpath {};
};

}

// Writes the smallest shared library that the dynamic loader can find the dependencies of: one PT_LOAD that covers the
// whole file, at an address other than its offset, and a PT_DYNAMIC with the entries that name them.
static void write_elf_library(ByteString const& path, ElfLibrary const& library)
{
    static constexpr u64 load_address = 0x10000;

    ByteBuffer strings;
    strings.append('\0');
    auto add_string = [&](StringView string) -> u64 {
        auto offset = strings.size();
        strings.append(string.bytes());
        strings.append('\0');
        return offset;
    };

    Vector<ElfW(Dyn)> dynamic_entries;
    auto add_entry = [&](auto tag, u64 value) {
        ElfW(Dyn) entry {};
        entry.d_tag = tag;
        entry.d_un.d_val = value;
        dynamic_entries.append(entry);
    };
    for (auto const& name : library.needed)
        add_entry(DT_NEEDED, add_string(name));
    if (library.runpath.has_value())
        add_entry(DT_RUNPATH, add_string(*library.runpath));
    if (library.rpath.has_value())
        add_entry(DT_RPATH, add_string(*library.rpath));

    auto program_headers_offset = sizeof(ElfW(Ehdr));
    auto dynamic_offset = program_headers_offset + 2 * sizeof(ElfW(Phdr));
    auto dynamic_size = (dynamic_entries.size() + 3) * sizeof(ElfW(Dyn));
    auto strings_offset = dynamic_offset + dynamic_size;
    auto file_size = strings_offset + strings.size();
    add_entry(DT_STRTAB, load_address + strings_offset);
    add_entry(DT_STRSZ, strings.size());
    add_entry(DT_NULL, 0);

    ElfW(Ehdr) header {};
    memcpy(header.e_ident, ELFMAG, SELFMAG);
    header.e_ident[EI_CLASS] = sizeof(ElfW(Addr)) == 8 ? ELFCLASS64 : ELFCLASS32;
    header.e_ident[EI_DATA] = AK::HostIsLittleEndian ? ELFDATA2LSB : ELFDATA2MSB;
    header.e_ident[EI_VERSION] = EV_CURRENT;
    header.e_type = ET_DYN;
    header.e_version = EV_CURRENT;
    header.e_phoff = program_headers_offset;
    header.e_ehsize = sizeof(ElfW(Ehdr));
    header.e_phentsize = sizeof(ElfW(Phdr));
    header.e_phnum = 2;

    ElfW(Phdr) load_segment {};
    load_segment.p_type = PT_LOAD;
    load_segment.p_flags = PF_R;
    load_segment.p_vaddr = load_address;
    load_segment.p_paddr = load_address;
    load_segment.p_filesz = file_size;
    load_segment.p_memsz = file_size;
    load_segment.p_align = 0x1000;

    ElfW(Phdr) dynamic_segment {};
    dynamic_segment.p_type = PT_DYNAMIC;
    dynamic_segment.p_flags = PF_R;
    dynamic_segment.p_offset = dynamic_offset;
    dynamic_segment.p_vaddr = load_address + dynamic_offset;
    dynamic_segment.p_paddr = load_address + dynamic_offset;
    dynamic_segment.p_filesz = dynamic_size;
    dynamic_segment.p_memsz = dynamic_size;
    dynamic_segment.p_align = alignof(ElfW(Dyn));

    ByteBuffer contents;
    contents.append(&header, sizeof(header));
    contents.append(&load_segment, sizeof(load_segment));
    contents.append(&dynamic_segment, sizeof(dynamic_segment));
    contents.append(dynamic_entries.data(), dynamic_size);
    contents.append(strings.bytes());
    VERIFY(contents.size() == file_size);

    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(contents));
}

static void write_driver_manifest(ByteString const& path, StringView library_path)
{
    auto file = MUST(Core::File::open(path, Core::File::OpenMode::Write));
    MUST(file->write_until_depleted(ByteString::formatted(R"({{"file_format_version": "1.0.0", "ICD": {{"library_path": "{}", "api_version": "1.3.0"}}}})", library_path)));
}

static void create_empty_file(ByteString const& path)
{
    (void)MUST(Core::File::open(path, Core::File::OpenMode::Write));
}

// The rules for the drivers that the manifests in a file or directory name, with the shader caches kept out of the
// user's cache directory.
static Vector<Sandbox::PathRule> gpu_driver_rules_for(TemporaryDirectory const& directory, ByteString const& manifests)
{
    ScopedEnvironmentVariable driver_files { "VK_ADD_DRIVER_FILES", manifests };
    ScopedEnvironmentVariable mesa_shader_cache { "MESA_SHADER_CACHE_DIR", directory.path("mesa-shader-cache"sv) };
    ScopedEnvironmentVariable nvidia_shader_cache { "__GL_SHADER_DISK_CACHE_PATH", directory.path("nvidia-shader-cache"sv) };
    Vector<Sandbox::PathRule> rules;
    EXPECT(!Sandbox::add_gpu_driver_paths(rules).is_error());
    return rules;
}

static bool allows_reading(Vector<Sandbox::PathRule> const& rules, StringView path)
{
    return any_of(rules, [&](auto const& rule) { return rule.path == path && rule.access == Sandbox::PathRule::Access::ReadOnly; });
}

TEST_CASE(gpu_driver_paths_allow_what_a_driver_loads_through_its_runpath)
{
    TemporaryDirectory directory;
    directory.make_directories({ "driver"sv, "dependencies"sv, "shadowed"sv, "store"sv, "store/lib"sv, "deeper"sv, "deepest"sv, "unreached"sv });

    // The dependency is a symbolic link, as the name of a versioned library usually is. The dynamic loader takes $ORIGIN
    // from the directory of the link, not from that of its target.
    write_elf_library(directory.path("driver/libvulkan_test.so"sv), { .needed = { "libdependency.so.1", "libc.so.6" }, .runpath = "$ORIGIN/../dependencies:${ORIGIN}/../shadowed" });
    write_elf_library(directory.path("store/lib/libdependency.so.1.0"sv), { .needed = { "libdeeper.so" }, .runpath = "$ORIGIN/../deeper" });
    VERIFY(symlink("../store/lib/libdependency.so.1.0", directory.path("dependencies/libdependency.so.1"sv).characters()) == 0);
    write_elf_library(directory.path("shadowed/libdependency.so.1"sv), { .needed = {}, .runpath = directory.path("unreached"sv) });
    write_elf_library(directory.path("deeper/libdeeper.so"sv), { .needed = {}, .runpath = directory.path("deepest"sv) });
    write_driver_manifest(directory.path("driver.json"sv), "driver/libvulkan_test.so"sv);

    auto rules = gpu_driver_rules_for(directory, directory.path("driver.json"sv));
    EXPECT(allows_reading(rules, directory.path("driver/libvulkan_test.so"sv)));
    EXPECT(allows_reading(rules, directory.path("dependencies"sv)));
    EXPECT(allows_reading(rules, directory.path("shadowed"sv)));
    EXPECT(allows_reading(rules, directory.path("dependencies/libdependency.so.1"sv)));
    EXPECT(allows_reading(rules, directory.path("deeper"sv)));
    EXPECT(allows_reading(rules, directory.path("deeper/libdeeper.so"sv)));
    EXPECT(allows_reading(rules, directory.path("deepest"sv)));

    // The dynamic loader takes the first copy that it finds, so it never looks for what the other one needs.
    EXPECT(!allows_reading(rules, directory.path("shadowed/libdependency.so.1"sv)));
    EXPECT(!allows_reading(rules, directory.path("unreached"sv)));
}

TEST_CASE(gpu_driver_paths_follow_the_rpath_of_a_driver_only_without_a_runpath)
{
    TemporaryDirectory directory;
    directory.make_directories({ "manifests"sv, "rpath"sv, "runpath"sv, "ignored-rpath"sv });

    write_elf_library(directory.path("libvulkan_rpath.so"sv), { .needed = {}, .rpath = directory.path("rpath"sv) });
    write_elf_library(directory.path("libvulkan_both.so"sv), { .needed = {}, .runpath = directory.path("runpath"sv), .rpath = directory.path("ignored-rpath"sv) });
    write_driver_manifest(directory.path("manifests/rpath.json"sv), directory.path("libvulkan_rpath.so"sv));
    write_driver_manifest(directory.path("manifests/both.json"sv), directory.path("libvulkan_both.so"sv));

    auto rules = gpu_driver_rules_for(directory, directory.path("manifests"sv));
    EXPECT(allows_reading(rules, directory.path("rpath"sv)));
    EXPECT(allows_reading(rules, directory.path("runpath"sv)));
    EXPECT(!allows_reading(rules, directory.path("ignored-rpath"sv)));
}

TEST_CASE(gpu_driver_paths_allow_nothing_more_for_a_driver_without_a_runpath)
{
    TemporaryDirectory directory;
    directory.make_directories({ "dependencies"sv });

    // The dynamic loader would look for the dependency in the system's directories only.
    write_elf_library(directory.path("libvulkan_test.so"sv), { .needed = { "libdependency.so" } });
    write_elf_library(directory.path("dependencies/libdependency.so"sv), { .needed = {}, .runpath = directory.root() });
    write_driver_manifest(directory.path("driver.json"sv), "./libvulkan_test.so"sv);

    auto rules = gpu_driver_rules_for(directory, directory.path("driver.json"sv));
    for (auto const& rule : rules) {
        if (!LexicalPath { rule.path }.is_child_of(LexicalPath { directory.root() }) || rule.access == Sandbox::PathRule::Access::ReadWrite)
            continue;
        EXPECT(rule.path == directory.path("driver.json"sv) || rule.path == directory.path("libvulkan_test.so"sv));
    }
}

TEST_CASE(gpu_driver_paths_survive_libraries_that_need_each_other)
{
    TemporaryDirectory directory;

    write_elf_library(directory.path("libvulkan_test.so"sv), { .needed = { "liba.so" }, .runpath = "$ORIGIN" });
    write_elf_library(directory.path("liba.so"sv), { .needed = { "libb.so" }, .runpath = "$ORIGIN" });
    write_elf_library(directory.path("libb.so"sv), { .needed = { "liba.so", "libvulkan_test.so" }, .runpath = "$ORIGIN" });
    write_driver_manifest(directory.path("driver.json"sv), "./libvulkan_test.so"sv);

    auto rules = gpu_driver_rules_for(directory, directory.path("driver.json"sv));
    EXPECT(allows_reading(rules, directory.root()));
    EXPECT(allows_reading(rules, directory.path("liba.so"sv)));
    EXPECT(allows_reading(rules, directory.path("libb.so"sv)));
}

TEST_CASE(gpu_driver_paths_allow_the_gbm_backends_and_what_they_load)
{
    TemporaryDirectory directory;
    directory.make_directories({ "gbm"sv, "dependencies"sv, "deeper"sv, "unrelated"sv });

    write_elf_library(directory.path("gbm/test_gbm.so"sv), { .needed = { "libdependency.so" }, .runpath = directory.path("dependencies"sv) });
    write_elf_library(directory.path("dependencies/libdependency.so"sv), { .needed = {}, .runpath = directory.path("deeper"sv) });
    // libgbm only loads the files that end in _gbm.so.
    write_elf_library(directory.path("gbm/libunrelated.so"sv), { .needed = {}, .runpath = directory.path("unrelated"sv) });

    ScopedEnvironmentVariable backends { "GBM_BACKENDS_PATH", ByteString::formatted("relative/gbm:{}", directory.path("gbm"sv)) };
    auto rules = gpu_driver_rules_for(directory, directory.path("no-drivers"sv));
    EXPECT(allows_reading(rules, directory.path("gbm"sv)));
    EXPECT(allows_reading(rules, directory.path("dependencies"sv)));
    EXPECT(allows_reading(rules, directory.path("dependencies/libdependency.so"sv)));
    EXPECT(allows_reading(rules, directory.path("deeper"sv)));
    EXPECT(!allows_reading(rules, directory.path("unrelated"sv)));
    EXPECT(!allows_reading(rules, "relative/gbm"sv));
}

TEST_CASE(gpu_driver_paths_allow_the_driconf_of_the_mesa_that_a_driver_manifest_comes_from)
{
    TemporaryDirectory directory;
    directory.make_directories({ "mesa"sv, "mesa/lib"sv, "mesa/share"sv, "mesa/share/vulkan"sv, "mesa/share/vulkan/icd.d"sv, "mesa/share/drirc.d"sv });

    write_elf_library(directory.path("mesa/lib/libvulkan_test.so"sv), { .needed = {} });
    write_driver_manifest(directory.path("mesa/share/vulkan/icd.d/test_icd.json"sv), directory.path("mesa/lib/libvulkan_test.so"sv));

    auto rules = gpu_driver_rules_for(directory, directory.path("mesa/share/vulkan/icd.d"sv));
    EXPECT(allows_reading(rules, directory.path("mesa/share/drirc.d"sv)));
}

TEST_CASE(gpu_driver_paths_allow_the_driconf_where_a_linked_driver_manifest_points)
{
    TemporaryDirectory directory;
    directory.make_directories({ "store"sv, "store/lib"sv, "store/share"sv, "store/share/vulkan"sv, "store/share/vulkan/icd.d"sv, "store/share/drirc.d"sv });
    directory.make_directories({ "env"sv, "env/share"sv, "env/share/vulkan"sv, "env/share/vulkan/icd.d"sv, "env/share/drirc.d"sv });

    // The driver reads the data directory of the Mesa that it was built in, not that of the place it is linked into.
    write_elf_library(directory.path("store/lib/libvulkan_test.so"sv), { .needed = {} });
    write_driver_manifest(directory.path("store/share/vulkan/icd.d/test_icd.json"sv), directory.path("store/lib/libvulkan_test.so"sv));
    VERIFY(symlink(directory.path("store/share/vulkan/icd.d/test_icd.json"sv).characters(), directory.path("env/share/vulkan/icd.d/test_icd.json"sv).characters()) == 0);

    auto rules = gpu_driver_rules_for(directory, directory.path("env/share/vulkan/icd.d"sv));
    EXPECT(allows_reading(rules, directory.path("store/share/drirc.d"sv)));
    EXPECT(!allows_reading(rules, directory.path("env/share/drirc.d"sv)));
}

TEST_CASE(gpu_driver_paths_allow_the_driconf_of_the_mesa_that_an_egl_vendor_manifest_comes_from)
{
    TemporaryDirectory directory;
    directory.make_directories({ "mesa"sv, "mesa/share"sv, "mesa/share/glvnd"sv, "mesa/share/glvnd/egl_vendor.d"sv, "mesa/share/drirc.d"sv });

    write_driver_manifest(directory.path("mesa/share/glvnd/egl_vendor.d/50_test.json"sv), "libEGL_test.so.0"sv);

    ScopedEnvironmentVariable vendor_directories { "__EGL_VENDOR_LIBRARY_DIRS", directory.path("mesa/share/glvnd/egl_vendor.d"sv) };
    auto rules = gpu_driver_rules_for(directory, directory.path("no-drivers"sv));
    EXPECT(allows_reading(rules, directory.path("mesa/share/drirc.d"sv)));
}

TEST_CASE(gpu_driver_paths_allow_no_driconf_for_a_driver_manifest_outside_a_mesa_installation)
{
    TemporaryDirectory directory;
    directory.make_directories({ "share"sv, "share/other"sv, "share/other/icd.d"sv, "share/drirc.d"sv });

    write_elf_library(directory.path("libvulkan_test.so"sv), { .needed = {} });
    write_driver_manifest(directory.path("share/other/icd.d/test_icd.json"sv), directory.path("libvulkan_test.so"sv));

    auto rules = gpu_driver_rules_for(directory, directory.path("share/other/icd.d"sv));
    EXPECT(!allows_reading(rules, directory.path("share/drirc.d"sv)));
}

TEST_CASE(gpu_driver_paths_allow_the_driconf_of_the_user_and_in_drirc_configdir)
{
    TemporaryDirectory directory;
    directory.make_directories({ "home"sv, "conf-a"sv, "conf-b"sv });
    create_empty_file(directory.path("home/.drirc"sv));

    ScopedEnvironmentVariable home { "HOME", directory.path("home"sv) };
    ScopedEnvironmentVariable configuration_directories { "DRIRC_CONFIGDIR", ByteString::formatted("relative/conf:{}::{}:{}", directory.path("conf-a"sv), directory.path("conf-b"sv), directory.path("missing"sv)) };
    auto rules = gpu_driver_rules_for(directory, directory.path("no-drivers"sv));
    EXPECT(allows_reading(rules, directory.path("home/.drirc"sv)));
    EXPECT(allows_reading(rules, directory.path("conf-a"sv)));
    EXPECT(allows_reading(rules, directory.path("conf-b"sv)));
    EXPECT(!allows_reading(rules, "relative/conf"sv));
    EXPECT(!allows_reading(rules, directory.path("missing"sv)));
}

TEST_CASE(gpu_driver_paths_allow_the_asic_id_table_of_the_libdrm_amdgpu_that_a_driver_loads)
{
    TemporaryDirectory directory;
    directory.make_directories({ "driver"sv, "libdrm"sv, "libdrm/lib"sv, "libdrm/share"sv, "libdrm/share/libdrm"sv });
    directory.make_directories({ "other"sv, "other/lib"sv, "other/share"sv, "other/share/libdrm"sv });

    write_elf_library(directory.path("driver/libvulkan_test.so"sv), { .needed = { "libdrm_amdgpu.so.1", "libother.so" }, .runpath = ByteString::formatted("{}:{}", directory.path("libdrm/lib"sv), directory.path("other/lib"sv)) });
    write_elf_library(directory.path("libdrm/lib/libdrm_amdgpu.so.1.0.0"sv), { .needed = {} });
    VERIFY(symlink("libdrm_amdgpu.so.1.0.0", directory.path("libdrm/lib/libdrm_amdgpu.so.1"sv).characters()) == 0);
    create_empty_file(directory.path("libdrm/share/libdrm/amdgpu.ids"sv));
    write_elf_library(directory.path("other/lib/libother.so"sv), { .needed = {} });
    write_driver_manifest(directory.path("driver.json"sv), "driver/libvulkan_test.so"sv);

    auto rules = gpu_driver_rules_for(directory, directory.path("driver.json"sv));
    EXPECT(allows_reading(rules, directory.path("libdrm/share/libdrm"sv)));
    // Only libdrm_amdgpu reads the table.
    EXPECT(!allows_reading(rules, directory.path("other/share/libdrm"sv)));
}

TEST_CASE(gpu_driver_paths_allow_the_asic_id_tables_in_amdgpu_asic_id_table_paths)
{
    TemporaryDirectory directory;
    directory.make_directories({ "ids-a"sv, "ids-b"sv });
    create_empty_file(directory.path("ids-a/amdgpu.ids"sv));

    ScopedEnvironmentVariable table_directories { "AMDGPU_ASIC_ID_TABLE_PATHS", ByteString::formatted("relative/ids:{}::{}", directory.path("ids-a"sv), directory.path("ids-b"sv)) };
    auto rules = gpu_driver_rules_for(directory, directory.path("no-drivers"sv));
    EXPECT(allows_reading(rules, directory.path("ids-a/amdgpu.ids"sv)));
    EXPECT(!allows_reading(rules, directory.path("ids-b/amdgpu.ids"sv)));
    EXPECT(!allows_reading(rules, directory.path("ids-b"sv)));
    EXPECT(!allows_reading(rules, "relative/ids/amdgpu.ids"sv));
}
