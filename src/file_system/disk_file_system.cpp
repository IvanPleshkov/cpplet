#include "file_system/disk_file_system.h"

#include <fstream>
#include <sstream>
#include <utility>

namespace {

std::optional<VirtualFileSystem::File> read_path(const std::filesystem::path& path) {
    std::ifstream file(path);
    if (!file) return std::nullopt;
    std::ostringstream buffer;
    buffer << file.rdbuf();
    // Return the path in its natural resolved form (relative when the input
    // was relative, absolute when the input was absolute). Callers that need
    // canonicalisation — e.g. the preprocessor's `#pragma once` set — apply
    // it explicitly, so diagnostic output stays free of absolute paths in
    // golden tests.
    return VirtualFileSystem::File{path.string(), buffer.str()};
}

}  // namespace

DiskFileSystem::DiskFileSystem(std::vector<std::filesystem::path> include_paths)
    : include_paths_(std::move(include_paths)) {}

std::optional<VirtualFileSystem::File> DiskFileSystem::read(std::string_view path) {
    return read_path(std::filesystem::path(path));
}

std::optional<VirtualFileSystem::File> DiskFileSystem::resolve_include(
    std::string_view name,
    bool is_quoted_form,
    std::string_view including_file) {
    namespace fs = std::filesystem;

    // Quoted form: first try resolving relative to the directory of the file
    // that contains the #include directive.
    if (is_quoted_form && !including_file.empty()) {
        const fs::path including_dir = fs::path(including_file).parent_path();
        const fs::path candidate = including_dir / fs::path(name);
        if (auto result = read_path(candidate)) return result;
    }

    // Then walk -I search paths in order.
    for (const fs::path& include_path : include_paths_) {
        const fs::path candidate = include_path / fs::path(name);
        if (auto result = read_path(candidate)) return result;
    }

    return std::nullopt;
}
