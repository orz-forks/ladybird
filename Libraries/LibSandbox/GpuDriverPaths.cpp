/*
 * Copyright (c) 2026-present, the Ladybird developers.
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <AK/CharacterTypes.h>
#include <AK/Endian.h>
#include <AK/HashTable.h>
#include <AK/JsonArray.h>
#include <AK/JsonObject.h>
#include <AK/JsonValue.h>
#include <AK/LexicalPath.h>
#include <AK/String.h>
#include <AK/StringBuilder.h>
#include <LibCore/Directory.h>
#include <LibCore/Environment.h>
#include <LibCore/File.h>
#include <LibCore/MappedFile.h>
#include <LibCore/StandardPaths.h>
#include <LibCore/System.h>
#include <LibSandbox/Sandbox.h>
#include <limits.h>
#include <link.h>
#include <stdlib.h>
#include <string.h>

namespace Sandbox {

struct DynamicSection {
    Vector<ByteString> needed;
    Optional<ByteString> runpath;
    Optional<ByteString> rpath;
};

template<typename T>
static Optional<T> read_at(ReadonlyBytes bytes, u64 offset)
{
    if (offset > bytes.size() || bytes.size() - offset < sizeof(T))
        return {};
    // NB: The file may place a structure at an offset that is not aligned for it.
    T value;
    memcpy(&value, bytes.offset_pointer(offset), sizeof(T));
    return value;
}

// Reads what the dynamic loader would read to find the libraries that an ELF object needs. An object that this process
// could not load cannot pull in anything, so a file that is not one, or that is malformed, reads as needing nothing.
static ErrorOr<DynamicSection> read_dynamic_section(ReadonlyBytes file)
{
    static constexpr u8 native_class = sizeof(ElfW(Addr)) == 8 ? ELFCLASS64 : ELFCLASS32;
    static constexpr u8 native_data = AK::HostIsLittleEndian ? ELFDATA2LSB : ELFDATA2MSB;

    auto header = read_at<ElfW(Ehdr)>(file, 0);
    if (!header.has_value() || memcmp(header->e_ident, ELFMAG, SELFMAG) != 0)
        return DynamicSection {};
    if (header->e_ident[EI_CLASS] != native_class || header->e_ident[EI_DATA] != native_data)
        return DynamicSection {};
    if (header->e_phentsize != sizeof(ElfW(Phdr)) || header->e_phoff > file.size())
        return DynamicSection {};

    Optional<ElfW(Phdr)> dynamic_segment;
    Vector<ElfW(Phdr)> load_segments;
    for (size_t i = 0; i < header->e_phnum; ++i) {
        auto segment = read_at<ElfW(Phdr)>(file, header->e_phoff + i * sizeof(ElfW(Phdr)));
        if (!segment.has_value())
            return DynamicSection {};
        if (segment->p_type == PT_DYNAMIC && !dynamic_segment.has_value())
            dynamic_segment = segment;
        else if (segment->p_type == PT_LOAD)
            TRY(load_segments.try_append(*segment));
    }
    if (!dynamic_segment.has_value() || dynamic_segment->p_offset > file.size() || dynamic_segment->p_filesz > file.size() - dynamic_segment->p_offset)
        return DynamicSection {};
    auto dynamic_entries = file.slice(dynamic_segment->p_offset, dynamic_segment->p_filesz);

    Vector<u64> needed_offsets;
    Optional<u64> runpath_offset;
    Optional<u64> rpath_offset;
    Optional<u64> string_table_address;
    Optional<u64> string_table_size;
    for (size_t offset = 0;; offset += sizeof(ElfW(Dyn))) {
        auto entry = read_at<ElfW(Dyn)>(dynamic_entries, offset);
        if (!entry.has_value())
            return DynamicSection {};
        if (entry->d_tag == DT_NULL)
            break;
        switch (entry->d_tag) {
        case DT_NEEDED:
            TRY(needed_offsets.try_append(entry->d_un.d_val));
            break;
        case DT_RUNPATH:
            runpath_offset = entry->d_un.d_val;
            break;
        case DT_RPATH:
            rpath_offset = entry->d_un.d_val;
            break;
        case DT_STRTAB:
            string_table_address = entry->d_un.d_ptr;
            break;
        case DT_STRSZ:
            string_table_size = entry->d_un.d_val;
            break;
        default:
            break;
        }
    }
    if (!string_table_address.has_value() || !string_table_size.has_value())
        return DynamicSection {};

    // DT_STRTAB is an address in memory, which the segment that loads it maps back to the file.
    Optional<ReadonlyBytes> string_table;
    for (auto const& segment : load_segments) {
        if (*string_table_address < segment.p_vaddr || *string_table_address - segment.p_vaddr >= segment.p_filesz)
            continue;
        auto offset_in_segment = *string_table_address - segment.p_vaddr;
        if (segment.p_offset > file.size() || offset_in_segment > file.size() - segment.p_offset)
            return DynamicSection {};
        auto offset = segment.p_offset + offset_in_segment;
        if (*string_table_size > file.size() - offset)
            return DynamicSection {};
        string_table = file.slice(offset, *string_table_size);
        break;
    }
    if (!string_table.has_value())
        return DynamicSection {};

    auto string_at = [&](u64 offset) -> Optional<ByteString> {
        if (offset >= string_table->size())
            return {};
        auto rest = string_table->slice(offset);
        auto const* end = static_cast<u8 const*>(memchr(rest.data(), '\0', rest.size()));
        if (!end)
            return {};
        return ByteString { StringView { rest.slice(0, end - rest.data()) } };
    };

    DynamicSection section;
    for (auto offset : needed_offsets) {
        auto name = string_at(offset);
        if (!name.has_value())
            return DynamicSection {};
        TRY(section.needed.try_append(name.release_value()));
    }
    if (runpath_offset.has_value()) {
        section.runpath = string_at(*runpath_offset);
        if (!section.runpath.has_value())
            return DynamicSection {};
    }
    if (rpath_offset.has_value()) {
        section.rpath = string_at(*rpath_offset);
        if (!section.rpath.has_value())
            return DynamicSection {};
    }
    return section;
}

// The dynamic loader replaces $ORIGIN with the directory of the object that it reads the entry from. It also knows
// variables such as $LIB and $PLATFORM, whose values we cannot tell, so we leave out the entries that use any other.
static Optional<ByteString> substitute_origin(StringView entry, StringView origin)
{
    StringBuilder builder;
    while (true) {
        auto dollar = entry.find('$');
        if (!dollar.has_value()) {
            builder.append(entry);
            return builder.to_byte_string();
        }
        builder.append(entry.substring_view(0, *dollar));
        auto rest = entry.substring_view(*dollar + 1);
        if (rest.starts_with("{ORIGIN}"sv)) {
            entry = rest.substring_view(8);
        } else if (rest.starts_with("ORIGIN"sv) && (rest.length() == 6 || !(is_ascii_alphanumeric(rest[6]) || rest[6] == '_'))) {
            entry = rest.substring_view(6);
        } else {
            return {};
        }
        builder.append(origin);
    }
}

// libdrm_amdgpu reads amdgpu.ids, the table of AMD GPU names, when a driver opens an AMD device, which is after Landlock
// is in place. It looks in share/libdrm of the prefix that it was built with. A distribution's is /usr/share/libdrm,
// which is allowed already, but a libdrm that a driver finds through its RUNPATH, as with Nix, has a prefix of its own.
// Without the table, the driver calls the GPU "AMD Unknown".
static ErrorOr<void> add_amdgpu_ids_path_for_library(Vector<PathRule>& paths, ByteString const& library_path)
{
    // NB: The library is usually a symbolic link to its versioned name, and the prefix is that of where it really is.
    char resolved_path[PATH_MAX];
    if (realpath(library_path.characters(), resolved_path) == nullptr)
        return {};

    // NB: Such a libdrm is in <prefix>/lib or <prefix>/lib64. A multiarch directory such as /usr/lib/x86_64-linux-gnu
    //     leads to a share directory that does not exist, which we skip.
    LexicalPath library_directory { LexicalPath::dirname(resolved_path) };
    auto table_directory = LexicalPath::join(library_directory.dirname(), "share/libdrm"sv).string();
    auto metadata = Core::System::stat(table_directory);
    if (metadata.is_error() || !S_ISDIR(metadata.value().st_mode))
        return {};
    return add_path_if_exists(paths, table_directory, PathRule::Access::ReadOnly);
}

// A library built by Nix, for example, finds each library that it needs in a directory of its own, which its DT_RUNPATH
// names. The dynamic loader looks for an object's DT_NEEDED entries in the directories of that object's own DT_RUNPATH,
// or of its DT_RPATH if it has no DT_RUNPATH, and then in the system's, which are allowed already. A driver is loaded
// after Landlock is in place, so we allow what the dynamic loader will look at, from the library down. What we cannot
// read we leave out instead of failing, as the library may load without it.
static ErrorOr<void> add_library_dependency_paths(Vector<PathRule>& paths, ByteString const& library_path, HashTable<ByteString>& visited)
{
    if (visited.contains(library_path))
        return {};
    TRY(visited.try_set(library_path));

    auto metadata = Core::System::stat(library_path);
    if (metadata.is_error() || !S_ISREG(metadata.value().st_mode))
        return {};
    auto file = Core::MappedFile::map(library_path);
    if (file.is_error())
        return {};
    auto section = TRY(read_dynamic_section(file.value()->bytes()));

    auto const& search_path = section.runpath.has_value() ? section.runpath : section.rpath;
    if (!search_path.has_value())
        return {};

    // NB: Like the dynamic loader, we take $ORIGIN from the path that the library was found at, without following
    //     symbolic links.
    auto origin = LexicalPath::dirname(library_path);
    Vector<ByteString> directories;
    for (auto entry : search_path->split_view(':')) {
        auto directory = substitute_origin(entry, origin);
        if (!directory.has_value() || !directory->starts_with('/'))
            continue;
        auto canonical_directory = LexicalPath::canonicalized_path(directory.release_value());
        // NB: add_path_if_exists() fails on a path that we cannot stat for any reason but its absence.
        if (Core::System::stat(canonical_directory).is_error())
            continue;
        TRY(add_path_if_exists(paths, canonical_directory, PathRule::Access::ReadOnly));
        TRY(directories.try_append(move(canonical_directory)));
    }

    for (auto const& name : section.needed) {
        if (name.contains('/'))
            continue;
        for (auto const& directory : directories) {
            auto dependency_path = LexicalPath::join(directory, name).string();
            auto dependency_metadata = Core::System::stat(dependency_path);
            if (dependency_metadata.is_error() || !S_ISREG(dependency_metadata.value().st_mode))
                continue;
            // The name is often a symbolic link, which may point into another directory, and Landlock checks the file
            // that it points to.
            TRY(add_path_if_exists(paths, dependency_path, PathRule::Access::ReadOnly));
            if (name.starts_with("libdrm_amdgpu.so"sv))
                TRY(add_amdgpu_ids_path_for_library(paths, dependency_path));
            TRY(add_library_dependency_paths(paths, dependency_path, visited));
            break;
        }
    }
    return {};
}

// Mesa's drivers read driconf from the drirc.d in the data directory that Mesa was built with, which is after Landlock
// is in place. Mesa installs its Vulkan driver manifests into vulkan/icd.d and its EGL vendor manifest into
// glvnd/egl_vendor.d of that same directory, so a manifest there tells us where it is, even when it is not /usr/share,
// as with Nix. Without it, the driver runs without the settings that Mesa keeps there for particular GPUs and apps.
static ErrorOr<void> add_mesa_configuration_path(Vector<PathRule>& paths, StringView manifest_path)
{
    // NB: The manifest may be a symbolic link, as in the driver directory of NixOS. The driver reads the data directory
    //     of the Mesa that it comes from, which is where the link points.
    char resolved_path[PATH_MAX];
    if (realpath(manifest_path.to_byte_string().characters(), resolved_path) == nullptr)
        return {};

    LexicalPath manifest_directory { LexicalPath::dirname(resolved_path) };
    auto loader_directory = manifest_directory.parent();
    auto is_vulkan_driver_manifest = manifest_directory.basename() == "icd.d"sv && loader_directory.basename() == "vulkan"sv;
    auto is_egl_vendor_manifest = manifest_directory.basename() == "egl_vendor.d"sv && loader_directory.basename() == "glvnd"sv;
    // A manifest anywhere else does not tell us where its driver keeps its data.
    if (!is_vulkan_driver_manifest && !is_egl_vendor_manifest)
        return {};

    auto configuration_directory = LexicalPath::join(loader_directory.dirname(), "drirc.d"sv).string();
    // NB: add_path_if_exists() fails on a path that we cannot stat for any reason but its absence.
    auto metadata = Core::System::stat(configuration_directory);
    if (metadata.is_error() || !S_ISDIR(metadata.value().st_mode))
        return {};
    return add_path_if_exists(paths, configuration_directory, PathRule::Access::ReadOnly);
}

// A driver or layer manifest names the library that the loader opens. A bare name is found by the dynamic loader in
// the library directories, which are already allowed. A path, which may be relative to the manifest, can be anywhere.
static ErrorOr<void> add_manifest_library_paths(Vector<PathRule>& paths, StringView manifest_path, HashTable<ByteString>& visited)
{
    auto file = Core::File::open(manifest_path, Core::File::OpenMode::Read);
    if (file.is_error())
        return {};
    auto contents = TRY(file.value()->read_until_eof());
    auto manifest = JsonValue::from_string(contents);
    if (manifest.is_error() || !manifest.value().is_object())
        return {};
    TRY(add_mesa_configuration_path(paths, manifest_path));

    auto add_library_path = [&](JsonObject const& entry) -> ErrorOr<void> {
        auto library_path = entry.get_string("library_path"sv);
        if (!library_path.has_value() || !library_path->contains('/'))
            return {};
        auto path = LexicalPath::absolute_path(LexicalPath::dirname(manifest_path), *library_path);
        TRY(add_path_if_exists(paths, path, PathRule::Access::ReadOnly));
        return add_library_dependency_paths(paths, path, visited);
    };

    auto const& object = manifest.value().as_object();
    for (auto key : { "ICD"sv, "layer"sv }) {
        if (auto entry = object.get_object(key); entry.has_value())
            TRY(add_library_path(*entry));
    }
    if (auto layers = object.get_array("layers"sv); layers.has_value()) {
        for (auto const& layer : layers->values()) {
            if (layer.is_object())
                TRY(add_library_path(layer.as_object()));
        }
    }
    return {};
}

// Allows a manifest, or every manifest in a directory, along with the libraries that they point to.
static ErrorOr<void> add_manifest_paths(Vector<PathRule>& paths, StringView manifest_file_or_directory, HashTable<ByteString>& visited)
{
    auto metadata = Core::System::stat(manifest_file_or_directory);
    if (metadata.is_error())
        return {};
    TRY(add_path_if_exists(paths, manifest_file_or_directory, PathRule::Access::ReadOnly));
    if (!S_ISDIR(metadata.value().st_mode))
        return add_manifest_library_paths(paths, manifest_file_or_directory, visited);

    auto flags = static_cast<Core::DirIterator::Flags>(Core::DirIterator::SkipDots | Core::DirIterator::NoStat);
    return Core::Directory::for_each_entry(manifest_file_or_directory, flags, [&](Core::DirectoryEntry const& entry, Core::Directory const&) -> ErrorOr<IterationDecision> {
        if (entry.name.ends_with(".json"sv))
            TRY(add_manifest_library_paths(paths, LexicalPath::join(manifest_file_or_directory, entry.name).string(), visited));
        return IterationDecision::Continue;
    });
}

// The Vulkan loader and glvnd find their drivers and layers through manifests, which they read while the GPU backend
// starts, after Landlock is in place. So we allow the directories that they search by default, and whatever the
// environment points them at instead.
static ErrorOr<void> add_loader_manifest_paths(Vector<PathRule>& paths, HashTable<ByteString>& visited)
{
    auto home = Core::Environment::get("HOME"sv).value_or(""sv);
    auto environment_or = [](StringView name, ByteString fallback) {
        auto value = Core::Environment::get(name);
        return value.has_value() && !value->is_empty() ? value->to_byte_string() : move(fallback);
    };

    // The Vulkan loader looks for a vulkan directory in each of these, in this order.
    Vector<ByteString> vulkan_search_roots;
    vulkan_search_roots.append(environment_or("XDG_CONFIG_HOME"sv, ByteString::formatted("{}/.config", home)));
    auto config_directories = environment_or("XDG_CONFIG_DIRS"sv, "/etc/xdg"sv);
    for (auto directory : config_directories.split_view(':'))
        vulkan_search_roots.append(directory);
    vulkan_search_roots.append("/etc"sv);
    vulkan_search_roots.append("/usr/local/etc"sv);
    vulkan_search_roots.append(environment_or("XDG_DATA_HOME"sv, ByteString::formatted("{}/.local/share", home)));
    auto data_directories = environment_or("XDG_DATA_DIRS"sv, "/usr/local/share:/usr/share"sv);
    for (auto directory : data_directories.split_view(':'))
        vulkan_search_roots.append(directory);

    for (auto const& root : vulkan_search_roots) {
        if (root.is_empty() || !root.starts_with('/'))
            continue;
        for (auto subdirectory : { "icd.d"sv, "implicit_layer.d"sv, "explicit_layer.d"sv })
            TRY(add_manifest_paths(paths, ByteString::formatted("{}/vulkan/{}", root, subdirectory), visited));
    }
    for (auto directory : { "/etc/glvnd/egl_vendor.d"sv, "/usr/share/glvnd/egl_vendor.d"sv })
        TRY(add_manifest_paths(paths, directory, visited));

    static constexpr Array manifest_variables {
        "VK_DRIVER_FILES"sv,
        "VK_ICD_FILENAMES"sv,
        "VK_ADD_DRIVER_FILES"sv,
        "VK_LAYER_PATH"sv,
        "VK_ADD_LAYER_PATH"sv,
        "VK_IMPLICIT_LAYER_PATH"sv,
        "VK_ADD_IMPLICIT_LAYER_PATH"sv,
        "__EGL_VENDOR_LIBRARY_FILENAMES"sv,
        "__EGL_VENDOR_LIBRARY_DIRS"sv,
    };
    for (auto variable : manifest_variables) {
        auto value = Core::Environment::get(variable);
        if (!value.has_value())
            continue;
        for (auto entry : value->split_view(':'))
            TRY(add_manifest_paths(paths, entry, visited));
    }
    return {};
}

// libgbm loads its backend when the first device is created, after Landlock is in place, from the directories in
// GBM_BACKENDS_PATH or else from the one that it was built with. We cannot tell the latter, but it is among the library
// directories of the systems that use it, which are allowed already.
static ErrorOr<void> add_gbm_backend_paths(Vector<PathRule>& paths, HashTable<ByteString>& visited)
{
    auto backend_directories = Core::Environment::get("GBM_BACKENDS_PATH"sv);
    if (!backend_directories.has_value())
        return {};

    for (auto directory : backend_directories->split_view(':')) {
        if (!directory.starts_with('/'))
            continue;
        auto metadata = Core::System::stat(directory);
        if (metadata.is_error() || !S_ISDIR(metadata.value().st_mode))
            continue;
        TRY(add_path_if_exists(paths, directory, PathRule::Access::ReadOnly));

        ErrorOr<void> result;
        auto flags = static_cast<Core::DirIterator::Flags>(Core::DirIterator::SkipDots | Core::DirIterator::NoStat);
        // NB: A directory that we cannot list only costs us what its backends need, so we let it go.
        (void)Core::Directory::for_each_entry(directory, flags, [&](Core::DirectoryEntry const& entry, Core::Directory const&) -> ErrorOr<IterationDecision> {
            if (!entry.name.ends_with("_gbm.so"sv))
                return IterationDecision::Continue;
            auto backend_path = LexicalPath::join(directory, entry.name).string();
            auto backend_metadata = Core::System::stat(backend_path);
            if (backend_metadata.is_error() || !S_ISREG(backend_metadata.value().st_mode))
                return IterationDecision::Continue;
            // A backend may be a symbolic link into another directory, as in the driver directory of NixOS, and Landlock
            // checks the file that it points to.
            result = add_path_if_exists(paths, backend_path, PathRule::Access::ReadOnly);
            if (!result.is_error())
                result = add_library_dependency_paths(paths, backend_path, visited);
            return result.is_error() ? IterationDecision::Break : IterationDecision::Continue;
        });
        TRY(result);
    }
    return {};
}

// Besides its own drirc.d, Mesa reads driconf from /etc/drirc and ~/.drirc, or from the directories in DRIRC_CONFIGDIR
// instead of the first two. They hold what the administrator and the user chose, which the GPU process should follow as
// every other program does.
static ErrorOr<void> add_mesa_user_configuration_paths(Vector<PathRule>& paths)
{
    TRY(add_path_if_exists(paths, "/etc/drirc"sv, PathRule::Access::ReadOnly));

    // NB: add_path_if_exists() fails on a path that we cannot stat for any reason but its absence, and a file of the
    //     user's that we cannot read must not keep the GPU process from starting.
    if (auto home = Core::Environment::get("HOME"sv); home.has_value() && home->starts_with('/')) {
        auto user_configuration_path = LexicalPath::join(*home, ".drirc"sv).string();
        if (!Core::System::stat(user_configuration_path).is_error())
            TRY(add_path_if_exists(paths, user_configuration_path, PathRule::Access::ReadOnly));
    }

    auto configuration_directories = Core::Environment::get("DRIRC_CONFIGDIR"sv);
    if (!configuration_directories.has_value())
        return {};
    for (auto directory : configuration_directories->split_view(':')) {
        if (!directory.starts_with('/'))
            continue;
        auto metadata = Core::System::stat(directory);
        if (metadata.is_error() || !S_ISDIR(metadata.value().st_mode))
            continue;
        TRY(add_path_if_exists(paths, directory, PathRule::Access::ReadOnly));
    }
    return {};
}

// libdrm_amdgpu looks for amdgpu.ids in each directory in AMDGPU_ASIC_ID_TABLE_PATHS before its own share/libdrm. It
// opens nothing else there, so we allow only that file.
static ErrorOr<void> add_amdgpu_ids_paths_from_environment(Vector<PathRule>& paths)
{
    auto table_directories = Core::Environment::get("AMDGPU_ASIC_ID_TABLE_PATHS"sv);
    if (!table_directories.has_value())
        return {};
    for (auto directory : table_directories->split_view(':')) {
        if (!directory.starts_with('/'))
            continue;
        auto table_path = LexicalPath::join(directory, "amdgpu.ids"sv).string();
        auto metadata = Core::System::stat(table_path);
        if (metadata.is_error() || !S_ISREG(metadata.value().st_mode))
            continue;
        TRY(add_path_if_exists(paths, table_path, PathRule::Access::ReadOnly));
    }
    return {};
}

// A shader cache only makes the driver faster. If we cannot create or open its directory, for example because another
// user owns it, we leave it out and the driver runs without its disk cache.
static ErrorOr<void> add_shader_cache_path(Vector<PathRule>& paths, ByteString const& path)
{
    if (!path.starts_with('/')) {
        dbgln("Leaving out the shader cache at {}: Not an absolute path", path);
        return {};
    }
    if (auto result = Core::Directory::create(path, Core::Directory::CreateDirectories::Yes); result.is_error()) {
        dbgln("Leaving out the shader cache at {}: {}", path, result.error());
        return {};
    }
    if (auto result = add_path_if_exists(paths, path, PathRule::Access::ReadWrite); result.is_error())
        dbgln("Leaving out the shader cache at {}: {}", path, result.error());
    return {};
}

// Whether one of Mesa's boolean options is set to a value that Mesa reads as true.
static bool mesa_option_is_on(StringView name)
{
    auto value = Core::Environment::get(name);
    if (!value.has_value())
        return false;
    for (auto on : { "1"sv, "y"sv, "yes"sv, "t"sv, "true"sv }) {
        if (value->equals_ignoring_ascii_case(on))
            return true;
    }
    return false;
}

// Whether a render node belongs to an AMD GPU, which RADV drives.
static bool has_amd_gpu()
{
    bool found = false;
    auto flags = static_cast<Core::DirIterator::Flags>(Core::DirIterator::SkipDots | Core::DirIterator::NoStat);
    auto result = Core::Directory::for_each_entry("/sys/class/drm"sv, flags, [&](Core::DirectoryEntry const& entry, Core::Directory const&) -> ErrorOr<IterationDecision> {
        if (!entry.name.starts_with("renderD"sv))
            return IterationDecision::Continue;
        auto file = Core::File::open(ByteString::formatted("/sys/class/drm/{}/device/vendor", entry.name), Core::File::OpenMode::Read);
        if (file.is_error())
            return IterationDecision::Continue;
        auto vendor = file.value()->read_until_eof();
        if (!vendor.is_error() && StringView { vendor.value() }.trim_whitespace() == "0x1002"sv) {
            found = true;
            return IterationDecision::Break;
        }
        return IterationDecision::Continue;
    });
    return !result.is_error() && found;
}

ErrorOr<void> add_gpu_driver_paths(Vector<PathRule>& paths)
{
    TRY(add_path_if_exists(paths, "/lib"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/lib64"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/lib"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/local/lib"sv, PathRule::Access::ReadOnly));
    // The driver loads more libraries after Landlock is in place, and they must come from where the libraries that we
    // already use came from. Otherwise the dynamic loader skips to another copy, such as the system's instead of our own.
    TRY(add_loaded_library_directories(paths));
    // cpptrace opens loaded ELF objects when symbolizing in-process stack traces, and drivers read it too.
    TRY(add_path_if_exists(paths, TRY(Core::System::current_executable_path()), PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/etc/glvnd"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/share/glvnd"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/share/drirc.d"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/share/libdrm"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/share/vulkan"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/dev/dri"sv, PathRule::Access::ReadWrite));
    TRY(add_path_if_exists(paths, "/dev/udmabuf"sv, PathRule::Access::ReadWrite));
    TRY(add_path_if_exists(paths, "/sys"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/etc/ld.so.cache"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/etc/egl"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/share/egl"sv, PathRule::Access::ReadOnly));
    HashTable<ByteString> visited;
    TRY(add_loader_manifest_paths(paths, visited));
    TRY(add_gbm_backend_paths(paths, visited));
    TRY(add_mesa_user_configuration_paths(paths));
    TRY(add_amdgpu_ids_paths_from_environment(paths));

    // NB: GPU drivers read these while they set up and while they run. They used to do the setup before Landlock was in
    //     place, and in threads that it never confined.
    TRY(add_path_if_exists(paths, "/proc/self"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/proc/meminfo"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/proc/stat"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/proc/filesystems"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/proc/sys/dev"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/proc/driver/nvidia"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/etc/nvidia"sv, PathRule::Access::ReadOnly));
    TRY(add_path_if_exists(paths, "/usr/share/nvidia"sv, PathRule::Access::ReadOnly));

    TRY(add_path_if_exists(paths, "/dev/nvidiactl"sv, PathRule::Access::ReadWrite));
    TRY(add_path_if_exists(paths, "/dev/nvidia-modeset"sv, PathRule::Access::ReadWrite));
    TRY(add_path_if_exists(paths, "/dev/nvidia-uvm"sv, PathRule::Access::ReadWrite));
    TRY(add_path_if_exists(paths, "/dev/nvidia-uvm-tools"sv, PathRule::Access::ReadWrite));
    TRY(add_path_if_exists(paths, "/dev/nvidia-caps"sv, PathRule::Access::ReadWrite));

    // NB: Add all of the primary nvidia device files (e.g. /dev/nvidia0, /dev/nvidia1, etc).
    auto flags = static_cast<Core::DirIterator::Flags>(Core::DirIterator::SkipDots | Core::DirIterator::NoStat);
    TRY(Core::Directory::for_each_entry("/dev"sv, flags, [&](Core::DirectoryEntry const& entry, Core::Directory const&) -> ErrorOr<IterationDecision> {
        if (entry.name.starts_with("nvidia"sv)) {
            auto suffix = entry.name.substring_view(6);
            if (!suffix.is_empty() && all_of(suffix, is_ascii_digit))
                TRY(add_path_if_exists(paths, TRY(String::formatted("/dev/{}", entry.name)), PathRule::Access::ReadWrite));
        }

        return IterationDecision::Continue;
    }));

    // Mesa keeps its shader caches in MESA_SHADER_CACHE_DIR, which holds them all, or else in directories of their own in
    // the user's cache directory: mesa_shader_cache by default, mesa_shader_cache_sf or mesa_shader_cache_db when Mesa
    // is set to keep a single-file or database cache, and RADV's cache of its built-in shaders in radv_builtin_shaders.
    if (auto mesa_shader_cache_path = Core::Environment::get("MESA_SHADER_CACHE_DIR"sv); mesa_shader_cache_path.has_value()) {
        TRY(add_shader_cache_path(paths, mesa_shader_cache_path->to_byte_string()));
    } else {
        auto cache_directory = Core::StandardPaths::cache_directory();
        TRY(add_shader_cache_path(paths, ByteString::formatted("{}/mesa_shader_cache", cache_directory)));
        if (mesa_option_is_on("MESA_DISK_CACHE_SINGLE_FILE"sv))
            TRY(add_shader_cache_path(paths, ByteString::formatted("{}/mesa_shader_cache_sf", cache_directory)));
        if (mesa_option_is_on("MESA_DISK_CACHE_DATABASE"sv))
            TRY(add_shader_cache_path(paths, ByteString::formatted("{}/mesa_shader_cache_db", cache_directory)));
        if (has_amd_gpu())
            TRY(add_shader_cache_path(paths, ByteString::formatted("{}/radv_builtin_shaders", cache_directory)));
    }

    // The NVIDIA driver keeps its own shader cache.
    if (!Core::System::access("/dev/nvidiactl"sv, F_OK).is_error()) {
        auto nvidia_shader_cache_path = Core::Environment::get("__GL_SHADER_DISK_CACHE_PATH"sv)
                                            .map([](auto path) { return path.to_byte_string(); })
                                            .value_or_lazy_evaluated([] { return ByteString::formatted("{}/nvidia", Core::StandardPaths::cache_directory()); });
        TRY(add_shader_cache_path(paths, nvidia_shader_cache_path));
    }

    return {};
}

}
