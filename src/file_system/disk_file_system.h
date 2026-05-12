#pragma once

#include "file_system/virtual_file_system.h"

#include <filesystem>
#include <vector>

// Default VirtualFileSystem implementation backed by the host file system
// via std::filesystem. `include_paths` are searched in order when resolving
// `#include <...>` references and as a fallback for `#include "..."` if the
// quoted-form relative lookup misses.
class DiskFileSystem : public VirtualFileSystem {
public:
    explicit DiskFileSystem(std::vector<std::filesystem::path> include_paths);

    std::optional<File> read(std::string_view path) override;
    std::optional<File> resolve_include(std::string_view name,
                                        bool is_quoted_form,
                                        std::string_view including_file) override;

private:
    std::vector<std::filesystem::path> include_paths_;
};
