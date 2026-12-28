#include "lir/builder_internal.h"

#include "ir/intrinsics.h"

// The operations std/ and the front end leave to the implementation, as calls
// of the runtime library (src/rt/).
namespace lir {

namespace {

// The function that performs an operation. `types`: its result, then its
// parameters: v nothing, p a pointer, z an integer as wide as one, i an
// `int`, l 64 bits, d a `double`. Every integer is signed.
struct RuntimeCall {
    ir::Intrinsic id;
    const char* name;
    const char* types;
    bool throws = false;
};
using I = ir::Intrinsic;
constexpr RuntimeCall kCalls[] = {
    {I::Malloc, "cpl_malloc", "pzz"},
    {I::Realloc, "cpl_realloc", "ppz"},
    {I::Free, "cpl_release", "vp"},
    {I::Terminate, "cpl_terminate", "v"},
    {I::Memmove, "cpl_memmove", "vppz"},
    {I::Memcpy, "cpl_memcpy", "vppz"},
    {I::Memset, "cpl_memset", "vpiz"},
    {I::WriteStdout, "cpl_write_stdout", "vpl"},
    {I::WriteStderr, "cpl_write_stderr", "vpl"},
    {I::ReadStdinByte, "cpl_read_stdin_byte", "i"},
    {I::CurrentException, "cpl_exc_current", "z"},
    {I::UncaughtExceptions, "cpl_exc_uncaught", "i"},
    {I::ExceptionPtrAddref, "cpl_exc_addref", "vz"},
    {I::ExceptionPtrRelease, "cpl_exc_release", "vz", true},
    {I::ThreadYield, "cpl_thread_yield", "v"},
    {I::ThreadCurrentTid, "cpl_thread_current", "i"},
    {I::ThreadSpawn, "cpl_thread_spawn", "ipp"},
    {I::ThreadJoin, "cpl_thread_join", "vi"},
    {I::ThreadDetach, "cpl_thread_detach", "vi"},
    {I::MutexLock, "cpl_mutex_lock", "vp"},
    {I::MutexTryLock, "cpl_mutex_try_lock", "ip"},
    {I::MutexUnlock, "cpl_mutex_unlock", "vp"},
    {I::AtExit, "cpl_at_exit", "vp"},
    {I::Exit, "cpl_exit", "vii"},
    {I::AtomicLoad, "cpl_atomic_load", "vppzi"},
    {I::AtomicStore, "cpl_atomic_store", "vppzi"},
    {I::AtomicExchange, "cpl_atomic_exchange", "vpppzi"},
    {I::AtomicCompareExchange, "cpl_atomic_compare_exchange", "ipppzii"},
    {I::AtomicFetch, "cpl_atomic_fetch", "lplzii"},
    {I::AtomicFence, "cpl_atomic_fence", "vi"},
    {I::Wait, "cpl_wait", "vppzlp"},
    {I::Wake, "cpl_wake", "vpi"},
    {I::ClockNow, "cpl_clock_now", "li"},
    {I::ThreadConcurrency, "cpl_thread_concurrency", "i"},
    {I::CoroTransfer, "cpl_coro_transfer", "vp"},
    {I::TimeNow, "cpl_time_now", "l"},
    {I::EnvGet, "cpl_env_get", "lplpl"},
    {I::ParseDouble, "cpl_parse_double", "dplip"},
    {I::FsExists, "cpl_fs_exists", "ipl"},
    {I::FsFileType, "cpl_fs_file_type", "ipl"},
    {I::FsFileSize, "cpl_fs_file_size", "lpl"},
    {I::FsLastWriteTime, "cpl_fs_last_write_time", "lpl"},
    {I::FsCreateDirectory, "cpl_fs_create_directory", "ipl"},
    {I::FsCreateDirectories, "cpl_fs_create_directories", "ipl"},
    {I::FsRemove, "cpl_fs_remove", "lpl"},
    {I::FsRemoveAll, "cpl_fs_remove_all", "lpl"},
    {I::FsRename, "cpl_fs_rename", "iplpl"},
    {I::FsCopyFile, "cpl_fs_copy_file", "iplpli"},
    {I::FsCurrentPathGet, "cpl_fs_current_path_get", "lpl"},
    {I::FsCurrentPathSet, "cpl_fs_current_path_set", "ipl"},
    {I::FsCanonical, "cpl_fs_canonical", "lplpl"},
    {I::FsAbsolute, "cpl_fs_absolute", "lplpl"},
    {I::FsInspect, "cpl_fs_inspect", "lpli"},
    {I::FsPerform, "cpl_fs_perform", "liplpll"},
    {I::FsReadSymlink, "cpl_fs_read_symlink", "lplpl"},
    {I::FsDirOpen, "cpl_fs_dir_open", "ppl"},
    {I::FsDirNext, "cpl_fs_dir_next", "lppl"},
    {I::FsDirClose, "cpl_fs_dir_close", "vp"},
    {I::FsFileOpen, "cpl_file_open", "ppli"},
    {I::FsFileClose, "cpl_file_close", "vp"},
    {I::FsFileRead, "cpl_file_read", "lppl"},
    {I::FsFileWrite, "cpl_file_write", "lppl"},
    {I::FsFileSeek, "cpl_file_seek", "lpli"},
    {I::FsFileTell, "cpl_file_tell", "lp"},
    {I::FsFileEof, "cpl_file_eof", "ip"},
    {I::FsFileFlush, "cpl_file_flush", "vp"},
};

Ty machine(const Module& m, char c) {
    switch (c) {
        case 'p': return Ty::Ptr;
        case 'z': return pointer_int(m);
        case 'i': return Ty::I32;
        case 'l': return Ty::I64;
        case 'd': return Ty::F64;
        default: return Ty::None;
    }
}

}  // namespace

// The runtime's `types` function on `args`, whose integers it takes as wide
// as it wants them; the result as the operation declares it.
Val FunctionBuilder::runtime_call(const char* name, std::string_view types, std::vector<Reg> args,
                                  const ir::Function& f, bool throws, const IrNode& n) {
    if (args.size() + 1 != types.size()) unsupported(&n, "`" + std::string(f.name) + "` with these arguments");
    for (std::size_t k = 0; k < args.size(); ++k) {
        const Ty want = machine(*mb_.out, types[k + 1]);
        if (ty(args[k]) == want || types[k + 1] == '=') continue;
        if (!is_int(want) || !is_int(ty(args[k]))) unsupported(&n, "`" + std::string(f.name) + "` with these arguments");
        const TypePtr t = k < f.params.size() ? f.params[k]->type : nullptr;
        args[k] = resize({args[k], !t || mb_.is_signed(t)}, want, true).reg;
    }
    const TypePtr t = f.return_type;
    const Ty declared = !t || t->kind == TypeKind::Void ? Ty::None : mb_.scalar(t);
    const Ty result = types[0] == '=' ? declared : machine(*mb_.out, types[0]);
    Reg r = kNoReg;
    if (throws) {
        r = throwing_runtime(name, result, std::move(args));
    } else {
        r = result == Ty::None ? kNoReg : reg(result);
        Inst& i = emit(Op::CallRt, result, r);
        i.text = name;
        i.args = std::move(args);
    }
    if (declared == Ty::None) return {};
    // A program's own declaration may name a result the operation has not.
    if (result == Ty::None && is_int(declared)) return {constant(declared, 0)};
    if (result != declared && !(is_int(result) && is_int(declared)))
        unsupported(&n, "`" + std::string(f.name) + "` with this result");
    return is_int(declared) ? resize({r, true}, declared, mb_.is_signed(t)) : Val{r};
}

Val FunctionBuilder::intrinsic(const ir::Function& f, const std::vector<Reg>& args, const IrNode& n) {
    for (const RuntimeCall& c : kCalls)
        if (c.id == f.intrinsic) return runtime_call(c.name, c.types, args, f, c.throws, n);
    ir::MathIntrinsic math;
    if (ir::math_intrinsic(f.intrinsic, math)) {
        // (int op, F a, F b[, F c], long long n), F in its own format
        const std::string to = math.integer_result ? "cpl_math_i_" : "cpl_math_";
        return float_call(to, math.integer_result ? "li==l" : "=i===l", args, 1, f, n);
    }
    switch (f.intrinsic) {
        case I::BuiltinUnreachable:
        case I::BuiltinTrap:
            trap(std::string(f.name) + "() reached" + mb_.where(n));
            return {};
        case I::UnsupportedGenericClosureConversion:
            trap("unsupported: conversion of a generic lambda to a function pointer (#1419)" + mb_.where(n));
            throw NeverReached{};
        case I::RethrowException: {
            const Reg e = reg(Ty::Ptr);
            Inst& i = emit(Op::CallRt, Ty::Ptr, e);
            i.text = "cpl_exc_rethrow_handle";
            i.args = args;
            unwind(e);
        }
        case I::FormatFloat:
        case I::FormatDouble:
        case I::FormatLongDouble: return float_call("cpl_format_", "l=iiipl", args, 0, f, n);
        case I::ParseLongDouble: {
            if (args.empty()) break;
            std::vector<Reg> all = args;
            all.push_back(constant(Ty::I32, static_cast<std::int64_t>(mb_.ti.float_format(::target::FloatKind::LongDouble))));
            return runtime_call("cpl_parse_soft", "=plpi", std::move(all), f, false, n);
        }
        case I::CoroInit:
        case I::CoroDone:
        case I::CoroPromise:
        case I::CoroFromPromise:
        case I::CoroDestroy:
        case I::CoroResume: return coroutine_intrinsic(f, args, n);
        default: break;
    }
    unsupported(&n, "the runtime function `" + std::string(f.name) + "`");
}

// `name` for the format of args[at]: a machine float, or any other with its
// number after the arguments. '=' in `types` is a value of the format.
Val FunctionBuilder::float_call(std::string name, std::string types, std::vector<Reg> args, std::size_t at,
                                const ir::Function& f, const IrNode& n) {
    if (at >= args.size()) unsupported(&n, "`" + std::string(f.name) + "` with these arguments");
    const Ty t = ty(args[at]);
    if (t == Ty::F32) name += "f32";
    else if (t == Ty::F64) name += "f64";
    else {
        const TypePtr declared = at < f.params.size() ? strip_ref(f.params[at]->type) : nullptr;
        if (!declared || declared->kind != TypeKind::Float) unsupported(&n, "`" + std::string(f.name) + "` with these arguments");
        name += "soft";
        types += 'i';
        args.push_back(constant(Ty::I32, static_cast<std::int64_t>(mb_.ti.float_format(declared->float_.kind))));
    }
    return runtime_call(name.c_str(), types, std::move(args), f, false, n);
}

}  // namespace lir
