#include "lir/lir.h"

#include "target/target.h"

namespace lir {

bool is_int(Ty t) { return t >= Ty::I8 && t <= Ty::I128; }
bool is_float(Ty t) { return t >= Ty::F16 && t <= Ty::F128; }

unsigned int_bits(Ty t) {
    switch (t) {
        case Ty::I8: return 8;
        case Ty::I16: return 16;
        case Ty::I32: return 32;
        case Ty::I64: return 64;
        case Ty::I128: return 128;
        default: return 0;
    }
}

Ty int_of_bits(unsigned bits) {
    switch (bits) {
        case 8: return Ty::I8;
        case 16: return Ty::I16;
        case 32: return Ty::I32;
        case 64: return Ty::I64;
        case 128: return Ty::I128;
        default: return Ty::None;
    }
}

std::string_view name(Ty t) {
    switch (t) {
        case Ty::None: return "none";
        case Ty::I8: return "i8";
        case Ty::I16: return "i16";
        case Ty::I32: return "i32";
        case Ty::I64: return "i64";
        case Ty::I128: return "i128";
        case Ty::F16: return "f16";
        case Ty::BF16: return "bf16";
        case Ty::F32: return "f32";
        case Ty::F64: return "f64";
        case Ty::F80: return "f80";
        case Ty::F128: return "f128";
        case Ty::Ptr: return "ptr";
    }
    return "?";
}

std::string_view name(Op op) {
    switch (op) {
        case Op::Const: return "const";
        case Op::Copy: return "copy";
        case Op::Load: return "load";
        case Op::Store: return "store";
        case Op::MemCopy: return "mem_copy";
        case Op::MemMove: return "mem_move";
        case Op::MemFill: return "mem_fill";
        case Op::SlotAddr: return "slot_addr";
        case Op::DataAddr: return "data_addr";
        case Op::FuncAddr: return "func_addr";
        case Op::PtrAdd: return "ptr_add";
        case Op::Add: return "add";
        case Op::Sub: return "sub";
        case Op::Mul: return "mul";
        case Op::SDiv: return "sdiv";
        case Op::UDiv: return "udiv";
        case Op::SRem: return "srem";
        case Op::URem: return "urem";
        case Op::And: return "and";
        case Op::Or: return "or";
        case Op::Xor: return "xor";
        case Op::Not: return "not";
        case Op::Neg: return "neg";
        case Op::Shl: return "shl";
        case Op::LShr: return "lshr";
        case Op::AShr: return "ashr";
        case Op::FAdd: return "fadd";
        case Op::FSub: return "fsub";
        case Op::FMul: return "fmul";
        case Op::FDiv: return "fdiv";
        case Op::FNeg: return "fneg";
        case Op::Eq: return "eq";
        case Op::Ne: return "ne";
        case Op::SLt: return "slt";
        case Op::SLe: return "sle";
        case Op::ULt: return "ult";
        case Op::ULe: return "ule";
        case Op::FEq: return "feq";
        case Op::FNe: return "fne";
        case Op::FLt: return "flt";
        case Op::FLe: return "fle";
        case Op::FGt: return "fgt";
        case Op::FGe: return "fge";
        case Op::Trunc: return "trunc";
        case Op::SExt: return "sext";
        case Op::ZExt: return "zext";
        case Op::FpToS: return "fptosi";
        case Op::FpToU: return "fptoui";
        case Op::SToFp: return "sitofp";
        case Op::UToFp: return "uitofp";
        case Op::FpConv: return "fpconv";
        case Op::PtrToInt: return "ptrtoint";
        case Op::IntToPtr: return "inttoptr";
        case Op::Call: return "call";
        case Op::CallPtr: return "call_ptr";
        case Op::CallRt: return "rt";
        case Op::ExcTake: return "exc_take";
        case Op::Br: return "br";
        case Op::CondBr: return "cond_br";
        case Op::Ret: return "ret";
        case Op::Resume: return "resume";
        case Op::Trap: return "trap";
        case Op::Unreachable: return "unreachable";
    }
    return "?";
}

bool ends_block(Op op) { return op >= Op::Br; }

std::uint64_t byte_size(const Module& m, Ty t) {
    const ::target::TargetInfo& ti = m.target.info;
    if (is_int(t)) return int_bits(t) / 8;
    switch (t) {
        case Ty::F16: case Ty::BF16: return 2;
        case Ty::F32: return 4;
        case Ty::F64: return 8;
        case Ty::F80: return ti.float_rep(::target::FloatKind::LongDouble).size;
        case Ty::F128: return 16;
        case Ty::Ptr: return ti.pointer_rep(::target::AddressSpace::Data).size;
        default: return 0;
    }
}

Ty pointer_int(const Module& m) {
    return int_of_bits(static_cast<unsigned>(byte_size(m, Ty::Ptr) * 8));
}

}  // namespace lir
