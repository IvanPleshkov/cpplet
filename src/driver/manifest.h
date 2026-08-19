#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace driver {

// Parsed + expanded project.cpplet (build-system manifest v0, F4; see
// docs/build-system.md "Manifest"). Deliberately self-contained: this
// module knows nothing about the compilation pipeline — it hands the
// driver a flat TU list plus include dirs and the driver feeds them to
// the ordinary --program path.
struct Manifest {
    std::string name;              // [project] name (informational)
    std::string std_version;       // "" (unset) | "c++23" | "c++26"
    std::vector<std::string> tus;  // expanded src list, in build order
    std::vector<std::filesystem::path> include_dirs;  // [project] include
};

// Reads <project_dir>/project.cpplet and expands its `src` entries into
// `out.tus`: a directory entry expands recursively to its *.cpp files
// sorted by byte-wise relative path (LC_ALL=C semantics), symlinks are
// not followed, and the same file reached via two entries is an error.
// On failure returns false and sets `error` to a one-line message
// without the "cpplet:" prefix — the caller routes it through
// Diagnostics::emit_tool_error and exits 2.
bool load_manifest(const std::filesystem::path& project_dir,
                   Manifest& out,
                   std::string& error);

}  // namespace driver
