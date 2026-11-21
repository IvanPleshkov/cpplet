#include "runtime/default_runtime_host.h"

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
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

double DefaultRuntimeHost::parse_double(const char* text, std::int64_t len,
                                        int kind, std::int64_t* consumed,
                                        int* range_error) {
    // The guest's text is a (ptr, len) span, never NUL-terminated: the
    // C functions need a terminated copy.
    std::string copy;
    if (text && len > 0) copy.assign(text, static_cast<std::size_t>(len));
    const char* begin = copy.c_str();
    char* end = nullptr;
    const int saved_errno = errno;
    errno = 0;
    double value = 0.0;
    if (kind == 0) value = static_cast<double>(std::strtof(begin, &end));
    else           value = std::strtod(begin, &end);
    const bool erange = (errno == ERANGE);
    errno = saved_errno;
    const bool none = (end == begin);
    if (consumed) *consumed = static_cast<std::int64_t>(end - begin);
    if (range_error) *range_error = (!none && erange) ? 1 : 0;
    return none ? 0.0 : value;
}

std::int64_t DefaultRuntimeHost::time_now() {
    // `system_clock`'s epoch is Unix time in every implementation we
    // target (C++20 mandates it; C++17 leaves it unspecified but no
    // shipping standard library disagrees), so truncating
    // `time_since_epoch()` to seconds gives exactly what C's
    // `time(nullptr)` returns.
    using namespace std::chrono;
    return static_cast<std::int64_t>(
        duration_cast<seconds>(system_clock::now().time_since_epoch())
            .count());
}

// Read-only environment lookup (#842). `std::getenv` needs a
// NUL-terminated key, but the intrinsic hands the name across as a
// (ptr, len) pair, so materialise one. An embedded NUL can never match
// a real environment key — report "unset" rather than silently looking
// up a truncated name.
std::int64_t DefaultRuntimeHost::env_get(std::string_view name,
                                         char* buf, std::int64_t cap) {
    if (name.empty() || name.find('\0') != std::string_view::npos) return -1;
    // The interpreter's liveness nonce (cps_interp.cpp, the `[enter-main
    // <nonce>]` trace line) is the HOST's: a guest that could read it
    // could forge the line a test runner reads as "main ran".
    if (name == "CPPLET_TRACE_NONCE") return -1;
    const std::string key(name);
    const char* value = std::getenv(key.c_str());
    if (!value) return -1;
    return copy_out(std::string(value), buf, cap);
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
    // C++17 has no file_clock <-> system_clock conversion, and the
    // file_clock EPOCH is implementation-defined: libc++ (macOS) uses
    // the Unix epoch, libstdc++ (Linux) an epoch in 2174, so reading
    // `t.time_since_epoch()` as Unix seconds was NEGATIVE on the
    // server (tests/std/filesystem/last_write_time_file_time_type
    // failed there and passed here, 2026-09-28). Convert through the
    // one instant both clocks can name — now — which is portable C++17
    // and exact at second resolution.
    // Integer seconds only: `time_point + duration` is still untyped
    // under cpplet (#1120 / #1935), and the first version of this
    // conversion put a Placeholder back on the whole-program ladder
    // (job 1420); `duration_cast<seconds>(x.time_since_epoch()).count()`
    // is the one chrono shape cpplet lowers today (the :84 site).
    using namespace std::chrono;
    const std::int64_t t_s =
        duration_cast<seconds>(t.time_since_epoch()).count();
    const std::int64_t file_now_s =
        duration_cast<seconds>(fs::file_time_type::clock::now().time_since_epoch()).count();
    const std::int64_t sys_now_s =
        duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
    return sys_now_s + (t_s - file_now_s);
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

// File I/O. The host implementation uses `std::FILE*` rather than
// `std::fstream` because the streaming layer's text/binary mode and
// translation logic isn't observable through our intrinsics (which
// pass raw byte buffers).
namespace {
// Mirror `std/ios`'s `ios_base::openmode` bit values verbatim.
constexpr int kModeApp    = 0x01;
constexpr int kModeAte    = 0x02;
constexpr int kModeBinary = 0x04;
constexpr int kModeIn     = 0x08;
constexpr int kModeOut    = 0x10;
constexpr int kModeTrunc  = 0x20;

// Map `ios_base::openmode` bits to a `fopen` mode string.
// [tab:filebuf.modes] from the standard.
const char* fopen_mode(int mode) {
    const bool in    = (mode & kModeIn) != 0;
    const bool out   = (mode & kModeOut) != 0;
    const bool app   = (mode & kModeApp) != 0;
    const bool trunc = (mode & kModeTrunc) != 0;
    const bool bin   = (mode & kModeBinary) != 0;
    // Spec: app implies out; trunc implies out.
    if (app) {
        if (in)         return bin ? "a+b" : "a+";
        return bin ? "ab" : "a";
    }
    if (in && out) {
        if (trunc) return bin ? "w+b" : "w+";
        return bin ? "r+b" : "r+";
    }
    if (out) {
        // Bare out always truncates (matches [filebuf.members]).
        return bin ? "wb" : "w";
    }
    if (in) {
        return bin ? "rb" : "r";
    }
    return nullptr;  // neither in nor out — invalid
}
}  // namespace

void* DefaultRuntimeHost::file_open(std::string_view path, int mode) {
    const char* m = fopen_mode(mode);
    if (!m) return nullptr;
    std::string p(path);
    std::FILE* fp = std::fopen(p.c_str(), m);
    if (!fp) return nullptr;
    if (mode & kModeAte) {
        if (std::fseek(fp, 0, SEEK_END) != 0) {
            std::fclose(fp);
            return nullptr;
        }
    }
    return static_cast<void*>(fp);
}

void DefaultRuntimeHost::file_close(void* handle) {
    if (handle) std::fclose(static_cast<std::FILE*>(handle));
}

std::int64_t DefaultRuntimeHost::file_read(void* handle,
                                            char* buf, std::int64_t cap) {
    if (!handle || !buf || cap <= 0) return -1;
    auto* fp = static_cast<std::FILE*>(handle);
    std::size_t n = std::fread(buf, 1, static_cast<std::size_t>(cap), fp);
    if (n == 0 && std::ferror(fp)) return -1;
    return static_cast<std::int64_t>(n);
}

std::int64_t DefaultRuntimeHost::file_write(void* handle,
                                             const char* buf,
                                             std::int64_t len) {
    if (!handle || !buf || len < 0) return -1;
    auto* fp = static_cast<std::FILE*>(handle);
    std::size_t n = std::fwrite(buf, 1, static_cast<std::size_t>(len), fp);
    if (n != static_cast<std::size_t>(len)) return -1;
    return static_cast<std::int64_t>(n);
}

std::int64_t DefaultRuntimeHost::file_seek(void* handle,
                                            std::int64_t offset, int whence) {
    if (!handle) return -1;
    auto* fp = static_cast<std::FILE*>(handle);
    int w = (whence == 1) ? SEEK_CUR
          : (whence == 2) ? SEEK_END
                          : SEEK_SET;
    if (std::fseek(fp, static_cast<long>(offset), w) != 0) return -1;
    return static_cast<std::int64_t>(std::ftell(fp));
}

std::int64_t DefaultRuntimeHost::file_tell(void* handle) {
    if (!handle) return -1;
    auto* fp = static_cast<std::FILE*>(handle);
    return static_cast<std::int64_t>(std::ftell(fp));
}

int DefaultRuntimeHost::file_eof(void* handle) {
    if (!handle) return 1;
    return std::feof(static_cast<std::FILE*>(handle)) ? 1 : 0;
}

void DefaultRuntimeHost::file_flush(void* handle) {
    if (handle) std::fflush(static_cast<std::FILE*>(handle));
}
