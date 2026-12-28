#pragma once

#include <cstdint>
#include <string_view>

namespace target {
enum class FloatKind : std::uint8_t;
}

namespace ir {

struct Function;

// The functions the implementation provides itself, without a definition in
// std/ or in the program. `Function::intrinsic` says which one a function
// is; a consumer of the module switches on it and compares no names.
enum class Intrinsic : std::uint8_t {
    None,

    // The replaceable global allocation functions ([new.delete]) the
    // program does not replace. Which optional parameters one declares is
    // `alloc_fn_form`'s answer.
    OperatorNew,
    OperatorNewArray,
    OperatorDelete,
    OperatorDeleteArray,

    // The storage of `std::malloc` and its family: apart from the
    // allocation functions above, which a program may define through it.
    Malloc,
    Realloc,
    Free,

    // Ending the program.
    Terminate,
    AtExit,
    Exit,
    BuiltinUnreachable,
    BuiltinTrap,
    UnsupportedGenericClosureConversion,

    // Exceptions.
    CurrentException,
    RethrowException,
    ExceptionPtrAddref,
    ExceptionPtrRelease,
    UncaughtExceptions,

    // Threads.
    ThreadYield,
    ThreadCurrentTid,
    ThreadSpawn,
    ThreadJoin,
    ThreadDetach,
    MutexLock,
    MutexTryLock,
    MutexUnlock,
    AtomicLoad,
    AtomicStore,
    AtomicExchange,
    AtomicCompareExchange,
    AtomicFetch,
    AtomicFence,
    Wait,
    Wake,
    ClockNow,
    ThreadConcurrency,

    // Coroutines.
    CoroInit,
    CoroTransfer,
    CoroDone,
    CoroPromise,
    CoroFromPromise,
    CoroDestroy,
    CoroResume,

    // Memory.
    Memmove,
    Memcpy,
    Memset,

    StaticAssertMessage,

    // Standard streams, clock, environment.
    WriteStdout,
    WriteStderr,
    ReadStdinByte,
    TimeNow,
    EnvGet,

    // Text and floating-point values.
    ParseDouble,
    ParseLongDouble,
    FormatFloat,
    FormatDouble,
    FormatLongDouble,

    // <cmath>, one per format; `…I` returns the integer result.
    // `math_intrinsic` tells them apart.
    MathFloat,
    MathDouble,
    MathLongDouble,
    MathFloat32,
    MathFloat64,
    MathFloat128,
    MathFloatI,
    MathDoubleI,
    MathLongDoubleI,
    MathFloat32I,
    MathFloat64I,
    MathFloat128I,

    // Files.
    FsExists,
    FsFileType,
    FsFileSize,
    FsLastWriteTime,
    FsCreateDirectory,
    FsCreateDirectories,
    FsRemove,
    FsRemoveAll,
    FsRename,
    FsCopyFile,
    FsCurrentPathGet,
    FsCurrentPathSet,
    FsCanonical,
    FsAbsolute,
    FsInspect,
    FsPerform,
    FsReadSymlink,
    FsDirOpen,
    FsDirNext,
    FsDirClose,
    FsFileOpen,
    FsFileClose,
    FsFileRead,
    FsFileWrite,
    FsFileSeek,
    FsFileTell,
    FsFileEof,
    FsFileFlush,
};

// Which intrinsic `f` is. A name of the implementation's namespace
// (`__cpplet_…`) decides on its own; an allocation function is one only
// without a body, at namespace scope. Asked once per function, when the
// module is finished (`stamp_module_facts`): everyone else reads
// `Function::intrinsic`.
Intrinsic classify_intrinsic(const Function& f);

inline bool is_allocation_intrinsic(Intrinsic id) {
    return id >= Intrinsic::OperatorNew && id <= Intrinsic::OperatorDeleteArray;
}

// The <cmath> intrinsics (#2300 T5, #2572): the type a call computes in
// and whether it returns the integer result. False for any other one.
struct MathIntrinsic {
    ::target::FloatKind kind{};
    bool integer_result = false;
};
bool math_intrinsic(Intrinsic id, MathIntrinsic& out);

}  // namespace ir
