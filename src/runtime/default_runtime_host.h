#pragma once

#include "runtime/runtime_host.h"

// Default `RuntimeHost` implementation: routes stdio through the host
// `std::FILE*` streams and filesystem operations through
// `std::filesystem`. This is what `cpplet --execute` uses unless a
// test framework or sandboxed harness installs an alternative.
class DefaultRuntimeHost : public RuntimeHost {
public:
    DefaultRuntimeHost() = default;

    void write_stdout(const char* data, std::int64_t len) override;
    void write_stderr(const char* data, std::int64_t len) override;
    int  read_stdin_byte() override;

    std::int64_t time_now() override;

    double parse_double(const char* text, std::int64_t len, int kind,
                        std::int64_t* consumed, int* range_error) override;

    std::int64_t env_get(std::string_view name,
                         char* buf, std::int64_t cap) override;

    // #2560 — `CPPLET_LIVENESS_FD=<n>`: an inherited descriptor (a test
    // runner's pipe) that receives ONE line, `[enter-main]`, when the
    // program entered main, and is closed after it. The guest can neither
    // read the variable (`env_get`) nor open the object behind the
    // descriptor through any path (`file_open` / `fs_copy_file` refuse
    // it by identity, so `/dev/fd/<n>`, `/proc/self/fd/<n>`,
    // `/proc/<pid>/fd/<m>` all fail). A host without POSIX descriptors
    // (cpplet compiling itself) has no channel.
    void report_entered_main() override;

    bool         fs_exists(std::string_view path) override;
    int          fs_file_type(std::string_view path) override;
    std::int64_t fs_file_size(std::string_view path) override;
    std::int64_t fs_last_write_time(std::string_view path) override;

    bool         fs_create_directory(std::string_view path) override;
    bool         fs_create_directories(std::string_view path) override;
    std::int64_t fs_remove(std::string_view path) override;
    std::int64_t fs_remove_all(std::string_view path) override;
    bool         fs_rename(std::string_view from, std::string_view to) override;
    bool         fs_copy_file(std::string_view from, std::string_view to,
                              int opts) override;

    void*        fs_dir_open(std::string_view path) override;
    std::int64_t fs_dir_next(void* handle, char* buf, std::int64_t cap) override;
    void         fs_dir_close(void* handle) override;

    std::int64_t fs_current_path_get(char* buf, std::int64_t cap) override;
    bool         fs_current_path_set(std::string_view path) override;

    std::int64_t fs_inspect(std::string_view path, int what) override;
    std::int64_t fs_perform(int what, std::string_view path, std::string_view other,
                            std::int64_t value) override;
    std::int64_t fs_read_symlink(std::string_view path,
                                 char* buf, std::int64_t cap) override;

    std::int64_t fs_canonical(std::string_view path,
                              char* buf, std::int64_t cap) override;
    std::int64_t fs_absolute(std::string_view path,
                             char* buf, std::int64_t cap) override;

    void*        file_open(std::string_view path, int mode) override;
    void         file_close(void* handle) override;
    std::int64_t file_read(void* handle, char* buf, std::int64_t cap) override;
    std::int64_t file_write(void* handle, const char* buf, std::int64_t len) override;
    std::int64_t file_seek(void* handle, std::int64_t offset, int whence) override;
    std::int64_t file_tell(void* handle) override;
    int          file_eof(void* handle) override;
    void         file_flush(void* handle) override;
};
