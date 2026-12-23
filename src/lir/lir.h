#pragma once

#include "ir/wide.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

// LIR — the low-level IR between the Tree IR and the code generators
// (docs/design/codegen.md §3): a control-flow graph over registers and
// bytes. It has no classes, references, constructors, scopes or overloads;
// `lir::build` (builder.h) has decided all of that. A code generator reads
// this header and nothing above it.
namespace target {
class Target;
}

namespace lir {

using ir::Wide;

// The machine types. An integer has no sign: operations do. A C++ `bool`
// is an I8 holding 0 or 1.
enum class Ty : std::uint8_t {
    None,
    I8, I16, I32, I64, I128,
    F16, BF16, F32, F64, F80, F128,
    Ptr,
};
bool is_int(Ty t);
bool is_float(Ty t);
unsigned int_bits(Ty t);          // of an integer type
Ty int_of_bits(unsigned bits);    // 8, 16, 32, 64 or 128
std::string_view name(Ty t);

// A register: a mutable, function-local value of one type. LIR is not SSA.
using Reg = std::uint32_t;
inline constexpr Reg kNoReg = 0xFFFFFFFFu;
using BlockId = std::uint32_t;
inline constexpr BlockId kNoBlock = 0xFFFFFFFFu;

enum class Op : std::uint8_t {
    // dst = imm (its low `ty` bits: an integer, or the encoding of a
    // floating value; a null pointer is the constant 0 of type Ptr).
    Const,
    Copy,                       // dst = a

    // Memory. Addresses are Ptr registers; `imm` is a byte offset.
    Load,                       // dst = *(ty*)(a + imm)
    Store,                      // *(ty*)(a + imm) = b
    MemCopy, MemMove,           // imm bytes from b to a
    MemFill,                    // imm bytes at a, each the low byte of b
    SlotAddr,                   // dst = the address of slot `id`
    DataAddr,                   // dst = the address of data object `id` + imm
    FuncAddr,                   // dst = the address of function `id`
    PtrAdd,                     // dst = a + b bytes (b: the pointer-wide integer)

    // Integers. Every result wraps.
    Add, Sub, Mul,
    SDiv, UDiv, SRem, URem,     // b == 0 is excluded by the builder
    And, Or, Xor, Not, Neg,
    Shl, LShr, AShr,            // 0 <= b < bits is ensured by the builder;
                                // b has type `ty` too

    FAdd, FSub, FMul, FDiv, FNeg,

    // Comparisons: `ty` is the OPERANDS' type, dst an I8 holding 0 or 1.
    Eq, Ne, SLt, SLe, ULt, ULe,
    FEq, FNe, FLt, FLe, FGt, FGe,   // unordered: false, FNe true

    // Conversions from `from` to `ty`.
    Trunc, SExt, ZExt,
    FpToS, FpToU,               // a value out of range ends the program
    SToFp, UToFp, FpConv,
    PtrToInt, IntToPtr,         // the pointer-wide integer

    // Calls. dst is kNoReg for no result. `to`, where there is one, is where
    // the function goes on when the call left an exception pending; dst is
    // not written then, and the call does not end its block.
    Call,                       // function `id`(args)
    CallPtr,                    // (*args[0])(args[1..]) by the signature the
                                // argument registers and `ty` spell
    CallRt,                     // the runtime function `text`

    // dst = the pending exception (a Ptr), which is no longer pending. No
    // call is made while one is.
    ExcTake,

    // Block ends.
    Br,                         // to
    CondBr,                     // a != 0 ? to : other
    Ret,                        // a, or nothing
    Resume,                     // return with the exception a pending
                                // (kNoReg: the one that already is)
    Trap,                       // end the program with the diagnostic `text`
    Unreachable,
};
std::string_view name(Op op);
bool ends_block(Op op);

struct Inst {
    Op op = Op::Unreachable;
    Ty ty = Ty::None;           // of the result; of the operands of a
                                // comparison, and of the value of a Store
    Ty from = Ty::None;         // conversions
    Reg dst = kNoReg;
    Reg a = kNoReg;
    Reg b = kNoReg;
    std::uint32_t id = 0;       // slot, data object or function
    BlockId to = kNoBlock;      // block ends and calls
    BlockId other = kNoBlock;
    Wide imm{};
    std::vector<Reg> args;      // calls
    std::string text;           // CallRt, Trap
};

struct Block {
    std::vector<Inst> insts;    // the last one, and only it, ends the block
};

// Storage of the function: an object whose address is taken, or that no
// register can hold.
struct Slot {
    std::uint64_t size = 0;
    std::uint64_t align = 1;
    std::string name;           // for the reader
};

struct Function {
    std::string name;           // for the reader; the id is the identity
    std::vector<Reg> params;
    Ty result = Ty::None;
    std::vector<Ty> regs;       // the type of every register
    std::vector<Slot> slots;
    std::vector<Block> blocks;  // blocks[0] is the entry; none: a
                                // declaration nothing calls
    bool address_taken = false;
};

// A static object. A relocation stores the address of an object or a
// function, plus an offset, over the bytes at `at`.
struct Reloc {
    std::uint64_t at = 0;
    bool function = false;
    std::uint32_t id = 0;
    std::int64_t offset = 0;
};
struct Data {
    std::string name;
    std::uint64_t size = 0;
    std::uint64_t align = 1;
    bool read_only = false;
    bool per_thread = false;           // each thread has its own; no
                                       // relocation names it
    std::vector<std::uint8_t> bytes;   // shorter than `size`: zeros follow
    std::vector<Reloc> relocs;         // ascending `at`
};

struct Module {
    explicit Module(const ::target::Target& t) : target(t) {}
    const ::target::Target& target;
    std::vector<Function> functions;
    std::vector<Data> data;
    // `init` runs before `entry`; the program is `entry`, which takes
    // nothing or (int, char**).
    std::uint32_t init = 0;
    std::uint32_t entry = 0;
    bool entry_takes_args = false;
    // The object that holds the program's terminate handler (a function
    // pointer, or null); kNoReg: it has none.
    std::uint32_t terminate_handler = kNoReg;
};

// The size of `t` in memory on the module's target.
std::uint64_t byte_size(const Module& m, Ty t);
Ty pointer_int(const Module& m);

// Is `m` well formed: operand types, block ends, calls against signatures,
// slot bounds, and every register written before it is read? The first
// fault, or empty. A fault is a bug of the builder.
std::string verify(const Module& m);

void dump(std::ostream& out, const Module& m);

}  // namespace lir
