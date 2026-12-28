#pragma once

#include <cstdint>
#include <string_view>

// Abstract host bridge for runtime (interpreted) programs. All
// `__cpplet_*` intrinsics that need to reach OUT of the interpreter
// — stdio, filesystem, clock, environment — go through this interface.
//
// Why a single class and not several:
//   * the intrinsics are few and stable; one virtual table keeps the
//     wiring trivial (Backend holds one pointer, every intrinsic
//     handler dispatches via it),
//   * tests that need a hermetic interpreter (no host filesystem, no
//     real stdout) implement one mock instead of N.
//
// Why NOT reuse `VirtualFileSystem`:
//   * VFS is a COMPILE-time abstraction (source loader + #include
//     resolver). Read-only, narrow surface. Mixing runtime FS ops
//     into it would couple unrelated concerns,
//   * the runtime FS layer needs write/mutation operations, directory
//     iteration, status checks — none of which the compiler ever
//     needs.
//
// Default implementation: `DefaultRuntimeHost` (host_runtime_host.h)
// routes everything through `std::filesystem` + `std::FILE*` stdio.
// Test implementations may swap in an in-memory layer.
class RuntimeHost {
public:
    virtual ~RuntimeHost() = default;

    // -----------------------------------------------------------------
    // Standard streams.
    // -----------------------------------------------------------------
    // Write `len` bytes to stdout / stderr. No newline is added.
    virtual void write_stdout(const char* data, std::int64_t len) = 0;
    virtual void write_stderr(const char* data, std::int64_t len) = 0;
    // Read a single byte from stdin. Returns -1 on EOF.
    virtual int read_stdin_byte() = 0;

    // -----------------------------------------------------------------
    // Clock.
    // -----------------------------------------------------------------
    // Current wall-clock time as Unix seconds (seconds since
    // 1970-01-01T00:00:00Z), i.e. the value C's `time(nullptr)`
    // yields on a POSIX host. This is the ONLY clock capability the
    // host exposes: everything else `<ctime>` offers (civil-date
    // decomposition, formatting) is pure integer math and lives
    // guest-side in `std/ctime`. A local-timezone offset would need a
    // second capability and is deliberately out of scope — `std/ctime`
    // treats local time as UTC (#841).
    virtual std::int64_t time_now() = 0;

    // -----------------------------------------------------------------
    // Text -> floating-point conversion (#1975).
    // -----------------------------------------------------------------
    // Convert the longest prefix of `text[0..len)` that matches the C
    // `strtod` subject-sequence grammar (C 7.24.1.5: decimal with an
    // optional exponent, hexadecimal `0x…p…`, `inf` / `infinity`,
    // `nan` / `nan(n-char-sequence)`, an optional sign; the guest skips
    // the leading white space itself) and return the value CORRECTLY
    // ROUNDED (IEC 60559 / C Annex F) to
    //   kind 0 = float (`strtof`: rounded to float directly, never
    //            double-then-float — the two differ on some inputs),
    //   kind 1 = double (`strtod`),
    //   kind 2 = long double (`strtold`: cpplet's IR carries every
    //            floating value as a host double, so this IS the
    //            double conversion).
    // `*consumed` = the number of bytes that form the subject sequence,
    // 0 when no conversion could be performed (the result is then 0).
    // `*range_error` = 1 when the C function sets `errno` to ERANGE
    // (overflow → ±HUGE_VAL, underflow → what the host returns), else 0.
    //
    // A host capability, not guest code, the way the clock and the byte
    // writes are: the host libc's strtod IS the correctly rounded
    // conversion. A pure-C++ implementation (Eisel–Lemire + a bignum
    // fallback) may replace it later behind the SAME std/ API
    // (std/cstdlib `strtod`, std/string `stod`, std/charconv
    // `from_chars`, std/istream's floating extractor).
    virtual double parse_double(const char* text, std::int64_t len,
                                int kind, std::int64_t* consumed,
                                int* range_error) = 0;

    // -----------------------------------------------------------------
    // Environment — READ-ONLY (#842).
    // -----------------------------------------------------------------
    // Look `name` up in the host environment. On success writes the
    // value into `buf[..cap]` and returns its FULL length, so a caller
    // seeing `result > cap` can re-allocate and retry — the same
    // truncation convention as `fs_dir_next` / `fs_canonical`.
    // Returns -1 when the variable is unset.
    //
    // There is deliberately NO setter: guest `setenv`/`putenv`/
    // `unsetenv` write a private overlay table in std/cstdlib and never
    // mutate the host process environment. A host is free to serve an
    // empty environment (and the interpreter's no-host mode reports
    // every name as unset) — the sandbox stance is preserved, reads
    // are simply no longer forced to be blind.
    virtual std::int64_t env_get(std::string_view name,
                                 char* buf, std::int64_t cap) = 0;

    // -----------------------------------------------------------------
    // Liveness channel (#2560).
    // -----------------------------------------------------------------
    // Called by the interpreter, never by the guest, once the program
    // has ENTERED main (the `entered_main` latch, taken after global
    // initialisation). A host that offers an out-of-band channel to a
    // test runner records the fact there; the default is to have none.
    // The channel must be one the guest cannot write: that is the whole
    // point (a line on stderr can be forged by the guest, #2560).
    virtual void report_entered_main() {}

    // -----------------------------------------------------------------
    // Filesystem — status / inspection.
    // -----------------------------------------------------------------
    virtual bool fs_exists(std::string_view path) = 0;
    // Returns the integer matching `std::filesystem::file_type`:
    //   none=-1, not_found=0, regular=1, directory=2, symlink=3,
    //   block=4, character=5, fifo=6, socket=7, unknown=8.
    virtual int fs_file_type(std::string_view path) = 0;
    // Returns the size in bytes, or -1 on error (not found / not a
    // regular file / permission denied).
    virtual std::int64_t fs_file_size(std::string_view path) = 0;
    // Returns last write time as Unix seconds, or -1 on error.
    virtual std::int64_t fs_last_write_time(std::string_view path) = 0;

    // -----------------------------------------------------------------
    // Filesystem — mutation.
    // -----------------------------------------------------------------
    // Create a single directory. Returns true if a new directory was
    // created, false otherwise (including "already exists").
    virtual bool fs_create_directory(std::string_view path) = 0;
    // Create the directory and any missing parents. Returns true if
    // at least one directory was created.
    virtual bool fs_create_directories(std::string_view path) = 0;
    // Remove a single file or empty directory. Returns 1 if removed,
    // 0 if it did not exist, -1 on error.
    virtual std::int64_t fs_remove(std::string_view path) = 0;
    // Recursively remove `path`. Returns the number of entries
    // removed, or -1 on error.
    virtual std::int64_t fs_remove_all(std::string_view path) = 0;
    virtual bool fs_rename(std::string_view from, std::string_view to) = 0;
    // copy_file: `opts` is the bitmask matching
    // `std::filesystem::copy_options` — only `none(0)`,
    // `skip_existing(1)`, `overwrite_existing(2)`,
    // `update_existing(4)` are honoured in the first cut.
    virtual bool fs_copy_file(std::string_view from,
                              std::string_view to,
                              int opts) = 0;

    // -----------------------------------------------------------------
    // Filesystem — directory iteration.
    // -----------------------------------------------------------------
    // Opaque handle for an in-progress directory walk. Caller MUST
    // pair every successful `fs_dir_open` with `fs_dir_close`. nullptr
    // result = open failed.
    virtual void* fs_dir_open(std::string_view path) = 0;
    // Write the next entry's filename (NOT full path) into `buf[..cap]`,
    // returning the number of bytes written. 0 = end-of-iteration.
    // If the entry is longer than `cap`, the buffer is filled and the
    // FULL untruncated length is returned (caller can detect & retry).
    virtual std::int64_t fs_dir_next(void* handle,
                                     char* buf, std::int64_t cap) = 0;
    virtual void fs_dir_close(void* handle) = 0;

    // -----------------------------------------------------------------
    // Filesystem — working directory.
    // -----------------------------------------------------------------
    // Write the current working directory into `buf[..cap]`. Returns
    // its actual length; if larger than `cap`, the buffer holds a
    // truncated prefix and the caller can re-allocate.
    virtual std::int64_t fs_current_path_get(char* buf,
                                             std::int64_t cap) = 0;
    virtual bool fs_current_path_set(std::string_view path) = 0;

    // -----------------------------------------------------------------
    // Filesystem — what the functions above do not tell. Each answers a
    // negated error number (`errno`) where it fails.
    // -----------------------------------------------------------------
    // `what`: 0 the status of the file, `permissions * 16 + type` with the
    // types of `fs_file_type`; 1 that of a symbolic link itself; 2 the number
    // of hard links; 3, 4, 5 the capacity of its file system, the bytes
    // that are free there and those the program can have.
    virtual std::int64_t fs_inspect(std::string_view path, int what) = 0;
    // `what`: 0 is `path` the same file as `other` (1 or 0)? A new name
    // `other` for `path`: 1 a hard link, 2 a symbolic one, 3 one to a
    // directory. 4 give the file the size `value`; 5 the permissions
    // `value & 0xffff`, `value >> 16` being the `std::filesystem::
    // perm_options` (1 replace, 2 add, 4 remove, 8 of the link itself);
    // 6 the last write time `value`, in Unix seconds.
    virtual std::int64_t fs_perform(int what, std::string_view path,
                                    std::string_view other,
                                    std::int64_t value) = 0;
    // As `fs_canonical`: what the symbolic link `path` holds.
    virtual std::int64_t fs_read_symlink(std::string_view path,
                                         char* buf, std::int64_t cap) = 0;

    // -----------------------------------------------------------------
    // Filesystem — path resolution.
    // -----------------------------------------------------------------
    // canonical/absolute: write the resolved path into `buf[..cap]`,
    // return its actual length. Returns -1 if the path cannot be
    // resolved (canonical requires the file to exist).
    virtual std::int64_t fs_canonical(std::string_view path,
                                      char* buf, std::int64_t cap) = 0;
    virtual std::int64_t fs_absolute(std::string_view path,
                                     char* buf, std::int64_t cap) = 0;

    // -----------------------------------------------------------------
    // File I/O. Backs `<fstream>` (`basic_ifstream` / `basic_ofstream`
    // / `basic_fstream`). Mode flag values mirror `std/ios`'s
    // `ios_base::openmode` so user code's `ios::in | ios::out` reaches
    // the host as the raw bitmask:
    //   0x01 = app
    //   0x02 = ate
    //   0x04 = binary
    //   0x08 = in
    //   0x10 = out
    //   0x20 = trunc
    // Returns a `void*` handle (non-null on success). Same round-trip
    // through `long`/`int64` as the dir iteration intrinsics.
    // -----------------------------------------------------------------
    virtual void* file_open(std::string_view path, int mode) = 0;
    virtual void  file_close(void* handle) = 0;
    // Read up to `cap` bytes into `buf`. Returns bytes read (0 = EOF,
    // -1 = error).
    virtual std::int64_t file_read(void* handle,
                                   char* buf, std::int64_t cap) = 0;
    // Write `len` bytes from `buf`. Returns bytes written, -1 = error.
    virtual std::int64_t file_write(void* handle,
                                    const char* buf, std::int64_t len) = 0;
    // Seek. `whence`: 0=begin, 1=current, 2=end. Returns new
    // absolute position or -1 on error.
    virtual std::int64_t file_seek(void* handle,
                                   std::int64_t offset, int whence) = 0;
    virtual std::int64_t file_tell(void* handle) = 0;
    // 1 if at EOF, 0 otherwise. (`good`/`fail`/`bad` are implementable
    // on top of `file_read`'s return value, so we don't expose them.)
    virtual int file_eof(void* handle) = 0;
    virtual void file_flush(void* handle) = 0;
};
