#pragma once

#include <optional>
#include <string>
#include <string_view>

// Abstract file-system interface used by the compiler for all source I/O.
// Decoupling file lookup from the lexer/preprocessor lets us swap in
// alternative implementations (e.g. an in-memory file system for tests, a
// sandboxed view, a network-backed source) without touching them.
class VirtualFileSystem {
public:
    struct File {
        std::string path;        // resolved path, used for diagnostics
        std::string contents;    // raw bytes of the file
    };

    virtual ~VirtualFileSystem() = default;

    // Read a top-level source file. Resolution of relative paths is
    // implementation-defined (e.g. DiskFileSystem resolves against CWD).
    virtual std::optional<File> read(std::string_view path) = 0;

    // Resolve an #include reference and return its resolved file.
    //   name             : the path inside `<...>` or `"..."`
    //   is_quoted_form   : true for `"..."`, false for `<...>`
    //   including_file   : resolved path of the file performing the include,
    //                      used for resolving quoted-form relative paths;
    //                      may be empty for top-level lookups
    virtual std::optional<File> resolve_include(std::string_view name,
                                                bool is_quoted_form,
                                                std::string_view including_file) = 0;
};
