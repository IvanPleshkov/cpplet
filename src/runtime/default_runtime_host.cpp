#include "runtime/default_runtime_host.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

fs::path to_path(std::string_view sv) {
    return fs::path(std::string(sv));
}

// Map `std::filesystem::file_type` to the int contract documented on
// `RuntimeHost::fs_file_type`. Kept side-by-side with the doc comment
// so a drift would be obvious.
int encode_file_type(fs::file_type ft) {
    switch (ft) {
        case fs::file_type::none:      return -1;
        case fs::file_type::not_found: return 0;
        case fs::file_type::regular:   return 1;
        case fs::file_type::directory: return 2;
        case fs::file_type::symlink:   return 3;
        case fs::file_type::block:     return 4;
        case fs::file_type::character: return 5;
        case fs::file_type::fifo:      return 6;
        case fs::file_type::socket:    return 7;
        case fs::file_type::unknown:
        default:                       return 8;
    }
}

// Write `s` into `buf[..cap]` and return the FULL length of `s` (so
// the caller can detect truncation by `result > cap`).
std::int64_t copy_out(const std::string& s, char* buf, std::int64_t cap) {
    const auto n = static_cast<std::int64_t>(s.size());
    if (buf && cap > 0) {
        const std::int64_t to_copy = n < cap ? n : cap;
        std::memcpy(buf, s.data(), static_cast<std::size_t>(to_copy));
    }
    return n;
}

// Wrap a directory iterator on the heap so it survives the
// open/next/close intrinsic boundary.
struct DirHandle {
    fs::directory_iterator it;
    fs::directory_iterator end;
};

}  // namespace

void DefaultRuntimeHost::write_stdout(const char* data, std::int64_t len) {
    if (data && len > 0) {
        std::fwrite(data, 1, static_cast<std::size_t>(len), stdout);
        std::fflush(stdout);
    }
}

void DefaultRuntimeHost::write_stderr(const char* data, std::int64_t len) {
    if (data && len > 0) {
        std::fwrite(data, 1, static_cast<std::size_t>(len), stderr);
        std::fflush(stderr);
    }
}

int DefaultRuntimeHost::read_stdin_byte() {
    return std::fgetc(stdin);
}

bool DefaultRuntimeHost::fs_exists(std::string_view path) {
    std::error_code ec;
    return fs::exists(to_path(path), ec);
}

int DefaultRuntimeHost::fs_file_type(std::string_view path) {
    std::error_code ec;
    // `status()` (not `symlink_status()`) follows symlinks — what
    // `std::filesystem::is_directory(p)` etc. consult by default.
    auto st = fs::status(to_path(path), ec);
    if (ec) return 0;  // not_found
    return encode_file_type(st.type());
}

std::int64_t DefaultRuntimeHost::fs_file_size(std::string_view path) {
    std::error_code ec;
    auto sz = fs::file_size(to_path(path), ec);
    if (ec) return -1;
    return static_cast<std::int64_t>(sz);
}

std::int64_t DefaultRuntimeHost::fs_last_write_time(std::string_view path) {
    std::error_code ec;
    auto t = fs::last_write_time(to_path(path), ec);
    if (ec) return -1;
    // C++17 doesn't expose a file_clock<->sys_clock conversion;
    // approximate by treating the file_clock epoch as roughly
    // equal to the sys_clock epoch. Good enough for "did this file
    // change since X" comparisons at second-or-coarser resolution.
    using namespace std::chrono;
    return duration_cast<seconds>(t.time_since_epoch()).count();
}

bool DefaultRuntimeHost::fs_create_directory(std::string_view path) {
    std::error_code ec;
    return fs::create_directory(to_path(path), ec);
}

bool DefaultRuntimeHost::fs_create_directories(std::string_view path) {
    std::error_code ec;
    return fs::create_directories(to_path(path), ec);
}

std::int64_t DefaultRuntimeHost::fs_remove(std::string_view path) {
    std::error_code ec;
    const bool removed = fs::remove(to_path(path), ec);
    if (ec) return -1;
    return removed ? 1 : 0;
}

std::int64_t DefaultRuntimeHost::fs_remove_all(std::string_view path) {
    std::error_code ec;
    const auto n = fs::remove_all(to_path(path), ec);
    if (ec) return -1;
    return static_cast<std::int64_t>(n);
}

bool DefaultRuntimeHost::fs_rename(std::string_view from, std::string_view to) {
    std::error_code ec;
    fs::rename(to_path(from), to_path(to), ec);
    return !ec;
}

bool DefaultRuntimeHost::fs_copy_file(std::string_view from,
                                       std::string_view to,
                                       int opts) {
    fs::copy_options copts = fs::copy_options::none;
    if (opts & 1) copts |= fs::copy_options::skip_existing;
    if (opts & 2) copts |= fs::copy_options::overwrite_existing;
    if (opts & 4) copts |= fs::copy_options::update_existing;
    std::error_code ec;
    return fs::copy_file(to_path(from), to_path(to), copts, ec);
}

void* DefaultRuntimeHost::fs_dir_open(std::string_view path) {
    std::error_code ec;
    auto it = fs::directory_iterator(to_path(path), ec);
    if (ec) return nullptr;
    return new DirHandle{std::move(it), fs::directory_iterator{}};
}

std::int64_t DefaultRuntimeHost::fs_dir_next(void* handle,
                                              char* buf, std::int64_t cap) {
    auto* h = static_cast<DirHandle*>(handle);
    if (!h || h->it == h->end) return 0;
    const auto name = h->it->path().filename().string();
    std::error_code ec;
    h->it.increment(ec);
    return copy_out(name, buf, cap);
}

void DefaultRuntimeHost::fs_dir_close(void* handle) {
    delete static_cast<DirHandle*>(handle);
}

std::int64_t DefaultRuntimeHost::fs_current_path_get(char* buf,
                                                      std::int64_t cap) {
    std::error_code ec;
    auto p = fs::current_path(ec);
    if (ec) return -1;
    return copy_out(p.string(), buf, cap);
}

bool DefaultRuntimeHost::fs_current_path_set(std::string_view path) {
    std::error_code ec;
    fs::current_path(to_path(path), ec);
    return !ec;
}

std::int64_t DefaultRuntimeHost::fs_canonical(std::string_view path,
                                               char* buf, std::int64_t cap) {
    std::error_code ec;
    auto p = fs::canonical(to_path(path), ec);
    if (ec) return -1;
    return copy_out(p.string(), buf, cap);
}

std::int64_t DefaultRuntimeHost::fs_absolute(std::string_view path,
                                              char* buf, std::int64_t cap) {
    std::error_code ec;
    auto p = fs::absolute(to_path(path), ec);
    if (ec) return -1;
    return copy_out(p.string(), buf, cap);
}
