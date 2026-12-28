#include "ir/intrinsics.h"

#include "ir/callable_select.h"
#include "ir/ir.h"
#include "target/target.h"

#include <cstddef>

namespace ir {

namespace {

struct Named {
    Intrinsic id;
    std::string_view name;
};

// Every intrinsic but the allocation functions, in the enumeration's order.
constexpr Named kNamed[] = {
    {Intrinsic::Malloc, "__cpplet_malloc"},
    {Intrinsic::Realloc, "__cpplet_realloc"},
    {Intrinsic::Free, "__cpplet_free"},
    {Intrinsic::Terminate, "__cpplet_terminate"},
    {Intrinsic::AtExit, "__cpplet_at_exit"},
    {Intrinsic::Exit, "__cpplet_exit"},
    {Intrinsic::BuiltinUnreachable, "__builtin_unreachable"},
    {Intrinsic::BuiltinTrap, "__builtin_trap"},
    {Intrinsic::UnsupportedGenericClosureConversion, "__cpplet_unsupported_generic_closure_conversion"},
    {Intrinsic::CurrentException, "__cpplet_current_exception"},
    {Intrinsic::RethrowException, "__cpplet_rethrow_exception"},
    {Intrinsic::ExceptionPtrAddref, "__cpplet_exception_ptr_addref"},
    {Intrinsic::ExceptionPtrRelease, "__cpplet_exception_ptr_release"},
    {Intrinsic::UncaughtExceptions, "__cpplet_uncaught_exceptions"},
    {Intrinsic::ThreadYield, "__cpplet_thread_yield"},
    {Intrinsic::ThreadCurrentTid, "__cpplet_thread_current_tid"},
    {Intrinsic::ThreadSpawn, "__cpplet_thread_spawn"},
    {Intrinsic::ThreadJoin, "__cpplet_thread_join"},
    {Intrinsic::ThreadDetach, "__cpplet_thread_detach"},
    {Intrinsic::MutexLock, "__cpplet_mutex_lock"},
    {Intrinsic::MutexTryLock, "__cpplet_mutex_try_lock"},
    {Intrinsic::MutexUnlock, "__cpplet_mutex_unlock"},
    {Intrinsic::AtomicLoad, "__cpplet_atomic_load"},
    {Intrinsic::AtomicStore, "__cpplet_atomic_store"},
    {Intrinsic::AtomicExchange, "__cpplet_atomic_exchange"},
    {Intrinsic::AtomicCompareExchange, "__cpplet_atomic_compare_exchange"},
    {Intrinsic::AtomicFetch, "__cpplet_atomic_fetch"},
    {Intrinsic::AtomicFence, "__cpplet_atomic_fence"},
    {Intrinsic::Wait, "__cpplet_wait"},
    {Intrinsic::Wake, "__cpplet_wake"},
    {Intrinsic::ClockNow, "__cpplet_clock_now"},
    {Intrinsic::ThreadConcurrency, "__cpplet_thread_concurrency"},
    {Intrinsic::CoroInit, "__cpplet_coro_init"},
    {Intrinsic::CoroTransfer, "__cpplet_coro_transfer"},
    {Intrinsic::CoroDone, "__cpplet_coro_done"},
    {Intrinsic::CoroPromise, "__cpplet_coro_promise"},
    {Intrinsic::CoroFromPromise, "__cpplet_coro_from_promise"},
    {Intrinsic::CoroDestroy, "__cpplet_coro_destroy"},
    {Intrinsic::CoroResume, "__cpplet_coro_resume"},
    {Intrinsic::Memmove, "__cpplet_memmove"},
    {Intrinsic::Memcpy, "__cpplet_memcpy"},
    {Intrinsic::Memset, "__cpplet_memset"},
    {Intrinsic::StaticAssertMessage, "__cpplet_static_assert_message"},
    {Intrinsic::WriteStdout, "__cpplet_write_stdout"},
    {Intrinsic::WriteStderr, "__cpplet_write_stderr"},
    {Intrinsic::ReadStdinByte, "__cpplet_read_stdin_byte"},
    {Intrinsic::TimeNow, "__cpplet_time_now"},
    {Intrinsic::EnvGet, "__cpplet_env_get"},
    {Intrinsic::ParseDouble, "__cpplet_parse_double"},
    {Intrinsic::ParseLongDouble, "__cpplet_parse_long_double"},
    {Intrinsic::FormatFloat, "__cpplet_format_float"},
    {Intrinsic::FormatDouble, "__cpplet_format_double"},
    {Intrinsic::FormatLongDouble, "__cpplet_format_long_double"},
    {Intrinsic::MathFloat, "__cpplet_fmath"},
    {Intrinsic::MathDouble, "__cpplet_dmath"},
    {Intrinsic::MathLongDouble, "__cpplet_ldmath"},
    {Intrinsic::MathFloat32, "__cpplet_f32math"},
    {Intrinsic::MathFloat64, "__cpplet_f64math"},
    {Intrinsic::MathFloat128, "__cpplet_f128math"},
    {Intrinsic::MathFloatI, "__cpplet_fmath_i"},
    {Intrinsic::MathDoubleI, "__cpplet_dmath_i"},
    {Intrinsic::MathLongDoubleI, "__cpplet_ldmath_i"},
    {Intrinsic::MathFloat32I, "__cpplet_f32math_i"},
    {Intrinsic::MathFloat64I, "__cpplet_f64math_i"},
    {Intrinsic::MathFloat128I, "__cpplet_f128math_i"},
    {Intrinsic::FsExists, "__cpplet_fs_exists"},
    {Intrinsic::FsFileType, "__cpplet_fs_file_type"},
    {Intrinsic::FsFileSize, "__cpplet_fs_file_size"},
    {Intrinsic::FsLastWriteTime, "__cpplet_fs_last_write_time"},
    {Intrinsic::FsCreateDirectory, "__cpplet_fs_create_directory"},
    {Intrinsic::FsCreateDirectories, "__cpplet_fs_create_directories"},
    {Intrinsic::FsRemove, "__cpplet_fs_remove"},
    {Intrinsic::FsRemoveAll, "__cpplet_fs_remove_all"},
    {Intrinsic::FsRename, "__cpplet_fs_rename"},
    {Intrinsic::FsCopyFile, "__cpplet_fs_copy_file"},
    {Intrinsic::FsCurrentPathGet, "__cpplet_fs_current_path_get"},
    {Intrinsic::FsCurrentPathSet, "__cpplet_fs_current_path_set"},
    {Intrinsic::FsCanonical, "__cpplet_fs_canonical"},
    {Intrinsic::FsAbsolute, "__cpplet_fs_absolute"},
    {Intrinsic::FsInspect, "__cpplet_fs_inspect"},
    {Intrinsic::FsPerform, "__cpplet_fs_perform"},
    {Intrinsic::FsReadSymlink, "__cpplet_fs_read_symlink"},
    {Intrinsic::FsDirOpen, "__cpplet_fs_dir_open"},
    {Intrinsic::FsDirNext, "__cpplet_fs_dir_next"},
    {Intrinsic::FsDirClose, "__cpplet_fs_dir_close"},
    {Intrinsic::FsFileOpen, "__cpplet_fs_file_open"},
    {Intrinsic::FsFileClose, "__cpplet_fs_file_close"},
    {Intrinsic::FsFileRead, "__cpplet_fs_file_read"},
    {Intrinsic::FsFileWrite, "__cpplet_fs_file_write"},
    {Intrinsic::FsFileSeek, "__cpplet_fs_file_seek"},
    {Intrinsic::FsFileTell, "__cpplet_fs_file_tell"},
    {Intrinsic::FsFileEof, "__cpplet_fs_file_eof"},
    {Intrinsic::FsFileFlush, "__cpplet_fs_file_flush"},
};
constexpr std::size_t kNamedCount = sizeof(kNamed) / sizeof(kNamed[0]);
static_assert(kNamedCount
                  == static_cast<std::size_t>(Intrinsic::FsFileFlush)
                         - static_cast<std::size_t>(Intrinsic::OperatorDeleteArray),
              "an intrinsic without a name");

}  // namespace

Intrinsic classify_intrinsic(const Function& f) {
    const std::string_view name = f.name;
    if (name.size() < 2 || name[0] != '_' || name[1] != '_') {
        if (!detail::callable_select::is_executor_served_allocation_fn(f))
            return Intrinsic::None;
        if (name == "operator new") return Intrinsic::OperatorNew;
        if (name == "operator new[]") return Intrinsic::OperatorNewArray;
        if (name == "operator delete") return Intrinsic::OperatorDelete;
        return Intrinsic::OperatorDeleteArray;
    }
    for (const Named& n : kNamed)
        if (n.name == name) return n.id;
    return Intrinsic::None;
}

bool math_intrinsic(Intrinsic id, MathIntrinsic& out) {
    using ::target::FloatKind;
    switch (id) {
        case Intrinsic::MathFloat:       out = {FloatKind::Float, false}; return true;
        case Intrinsic::MathDouble:      out = {FloatKind::Double, false}; return true;
        case Intrinsic::MathLongDouble:  out = {FloatKind::LongDouble, false}; return true;
        case Intrinsic::MathFloat32:     out = {FloatKind::Float32, false}; return true;
        case Intrinsic::MathFloat64:     out = {FloatKind::Float64, false}; return true;
        case Intrinsic::MathFloat128:    out = {FloatKind::Float128, false}; return true;
        case Intrinsic::MathFloatI:      out = {FloatKind::Float, true}; return true;
        case Intrinsic::MathDoubleI:     out = {FloatKind::Double, true}; return true;
        case Intrinsic::MathLongDoubleI: out = {FloatKind::LongDouble, true}; return true;
        case Intrinsic::MathFloat32I:    out = {FloatKind::Float32, true}; return true;
        case Intrinsic::MathFloat64I:    out = {FloatKind::Float64, true}; return true;
        case Intrinsic::MathFloat128I:   out = {FloatKind::Float128, true}; return true;
        default: return false;
    }
}

}  // namespace ir
