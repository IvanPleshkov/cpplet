#include "lir/builder_internal.h"

#include "ir/arith_conv.h"

// Arithmetic and conversions. The rules, and the texts of the traps, are
// those of src/backends/interp_ops.cpp: every result wraps to the promoted
// type's width, a floating operation runs in the target's evaluation format
// and keeps that format until it is stored or cast.
namespace lir {

using ir::BinOp;
using ir::UnOp;
using ::target::FloatKind;
using ::target::IntKind;

namespace {

bool is_pointer(TypePtr t) { return t && t->kind == TypeKind::Pointer && !t->member_of; }

struct Shape {
    Ty ty = Ty::None;
    bool sgn = false;
};
Shape shape(const ::target::TargetInfo& ti, IntKind k) {
    return {int_of_bits(ti.int_rep(k).size * 8u), ti.is_signed(k)};
}

const char* text(BinOp op) {
    switch (op) {
        case BinOp::Div: return "division by zero";
        case BinOp::Mod: return "modulo by zero";
        default: return "";
    }
}

}  // namespace

Reg FunctionBuilder::constant(Ty t, Wide bits) {
    const Reg r = reg(t);
    const unsigned n = is_int(t) ? int_bits(t) : 0;
    emit(Op::Const, t, r).imm = n != 0 ? ir::wide_wrap(bits, n, false) : bits;
    return r;
}

Val FunctionBuilder::resize(Val v, Ty to, bool sgn) {
    const Ty from = ty(v.reg);
    if (int_bits(to) == int_bits(from)) return {v.reg, sgn};
    const Reg r = reg(to);
    const Op o = int_bits(to) < int_bits(from) ? Op::Trunc : v.sgn ? Op::SExt : Op::ZExt;
    emit(o, to, r, v.reg).from = from;
    return {r, sgn};
}

Val FunctionBuilder::convert_float(Val v, Ty to) {
    const Ty from = ty(v.reg);
    if (from == to) return v;
    if (!is_int(from) && !is_float(from)) unsupported(nullptr, "a floating operation on a pointer");
    const Reg r = reg(to);
    const Op o = is_float(from) ? Op::FpConv : v.sgn ? Op::SToFp : Op::UToFp;
    emit(o, to, r, v.reg).from = from;
    return {r};
}

// [conv.bool]
Reg FunctionBuilder::truth(Val v) {
    if (v.flag) return v.reg;
    const Ty t = ty(v.reg);
    if (is_float(t)) return compare(Op::FNe, v.reg, constant(t, 0));
    return compare(Op::Ne, v.reg, constant(t, 0));
}

Val FunctionBuilder::convert(Val v, TypePtr to, const IrNode* at) {
    to = strip_ref(to);
    if (!to || v.reg == kNoReg) return v;
    const Ty from = ty(v.reg), dst = mb_.scalar(to);
    if (dst == Ty::None) unsupported(at, "a value of class or array type");
    switch (to->kind) {
        case TypeKind::Bool: return flag(truth(v));
        case TypeKind::Float: return convert_float(v, dst);
        case TypeKind::Pointer:
            if (from == Ty::Ptr) return v;
            if (!is_int(from)) unsupported(at, "a conversion of a floating value to a pointer");
            return {op(Op::IntToPtr, Ty::Ptr, resize(v, pointer_int(*mb_.out), false).reg)};
        case TypeKind::Int: break;
        default: unsupported(at, "a conversion to this type");
    }
    const bool sgn = mb_.is_signed(to);
    if (is_float(from)) {
        const Reg r = reg(dst);
        emit(sgn ? Op::FpToS : Op::FpToU, dst, r, v.reg).from = from;
        v = {r, sgn};
    } else if (from == Ty::Ptr) {
        v = resize({op(Op::PtrToInt, pointer_int(*mb_.out), v.reg)}, dst, sgn);
    } else {
        v = resize(v, dst, sgn);
    }
    // [class.bit] — a bit-field's type keeps its own low bits.
    if (const unsigned bits = to->int_.field_bits; bits != 0 && bits < int_bits(dst)) {
        const Reg n = constant(dst, int_bits(dst) - bits);
        v = {op(sgn ? Op::AShr : Op::LShr, dst, op(Op::Shl, dst, v.reg, n), n), sgn};
    }
    return v;
}

// `index * size` as a pointer-wide integer.
Reg FunctionBuilder::scaled(Val index, std::int64_t size) {
    const Ty p = pointer_int(*mb_.out);
    const Reg i = resize(index, p, true).reg;
    return size == 1 ? i : op(Op::Mul, p, i, constant(p, size));
}

std::int64_t FunctionBuilder::step_of(TypePtr pointer, const IrNode& n) {
    const TypePtr e = pointer ? strip_ref(pointer->pointee) : nullptr;
    const std::int64_t size = e ? ir::type_byte_size(mb_.tg, e) : -1;
    if (size <= 0) unsupported(&n, "arithmetic on a pointer to an incomplete type");
    return size;
}

Val FunctionBuilder::pointer_binary(BinOp o, Val l, TypePtr lt, Val r, TypePtr rt,
                                    TypePtr result, const IrNode& n) {
    const bool lp = ty(l.reg) == Ty::Ptr, rp = ty(r.reg) == Ty::Ptr;
    const Ty pint = pointer_int(*mb_.out);
    if (o == BinOp::Add || (o == BinOp::Sub && !rp)) {
        if (lp == rp || (o == BinOp::Sub && !lp)) unsupported(&n, "invalid pointer arithmetic");
        Reg d = scaled(lp ? r : l, step_of(lp ? lt : rt, n));
        if (o == BinOp::Sub) d = op(Op::Neg, pint, d);
        return {op(Op::PtrAdd, Ty::Ptr, lp ? l.reg : r.reg, d)};
    }
    // The null pointer constant is an integer in places.
    const auto pointer = [&](Val v) {
        return ty(v.reg) == Ty::Ptr
                   ? v.reg
                   : op(Op::IntToPtr, Ty::Ptr, resize(v, pint, false).reg);
    };
    if (o == BinOp::Lt || o == BinOp::Le || o == BinOp::Gt || o == BinOp::Ge) {
        const auto function = [](TypePtr t) {
            return is_pointer(t) && t->pointee && t->pointee->kind == TypeKind::Function ? t->pointee : nullptr;
        };
        const TypePtr lf = function(lt), rf = function(rt);
        if (lf && rf && !ir::function_pointers_ordered(lf, rf)) {
            trap("relational comparison of pointers to functions of different types: no composite"
                 " pointer type ([expr.rel]/2, [expr.type]/4)" + mb_.where(n));
            throw NeverReached{};
        }
    }
    const Reg a = pointer(l), b = pointer(r);
    switch (o) {
        case BinOp::Sub: {
            const Reg from = op(Op::PtrToInt, pint, b), to = op(Op::PtrToInt, pint, a);
            const Reg d = op(Op::Sub, pint, to, from);
            const Reg q = op(Op::SDiv, pint, d, constant(pint, step_of(lt, n)));
            return result && result->kind == TypeKind::Int ? convert({q, true}, result, &n) : Val{q, true};
        }
        case BinOp::Eq: return flag(compare(Op::Eq, a, b));
        case BinOp::Ne: return flag(compare(Op::Ne, a, b));
        case BinOp::Lt: return flag(compare(Op::ULt, a, b));
        case BinOp::Le: return flag(compare(Op::ULe, a, b));
        case BinOp::Gt: return flag(compare(Op::ULt, b, a));
        case BinOp::Ge: return flag(compare(Op::ULe, b, a));
        default: unsupported(&n, "this operation on a pointer");
    }
}

Val FunctionBuilder::binary(BinOp o, Val l, TypePtr lt, Val r, TypePtr rt,
                            TypePtr result, const IrNode& n) {
    lt = strip_ref(lt);
    rt = strip_ref(rt);
    result = strip_ref(result);
    if (l.reg == kNoReg || r.reg == kNoReg) unsupported(&n, "an operand without a value");
    if (ty(l.reg) == Ty::Ptr || ty(r.reg) == Ty::Ptr)
        return pointer_binary(o, l, lt, r, rt, result, n);

    const bool lf = is_float(ty(l.reg)), rf = is_float(ty(r.reg));
    if (lf || rf) {
        std::optional<FloatKind> k;
        if (lf && rf && lt && rt)
            k = semantics::usual_arithmetic_float_kind(lt->float_.kind, rt->float_.kind, mb_.ti);
        else if (lf && lt) k = lt->float_.kind;
        else if (rf && rt) k = rt->float_.kind;
        if (!k) unsupported(&n, "a floating operation of no common type");
        const Ty t = mb_.format(mb_.ti.evaluation_float_kind(*k));
        const Reg a = convert_float(l, t).reg, b = convert_float(r, t).reg;
        switch (o) {
            case BinOp::Add: return {op(Op::FAdd, t, a, b)};
            case BinOp::Sub: return {op(Op::FSub, t, a, b)};
            case BinOp::Mul: return {op(Op::FMul, t, a, b)};
            case BinOp::Div: return {op(Op::FDiv, t, a, b)};
            case BinOp::Eq: return flag(compare(Op::FEq, a, b));
            case BinOp::Ne: return flag(compare(Op::FNe, a, b));
            case BinOp::Lt: return flag(compare(Op::FLt, a, b));
            case BinOp::Le: return flag(compare(Op::FLe, a, b));
            case BinOp::Gt: return flag(compare(Op::FGt, a, b));
            case BinOp::Ge: return flag(compare(Op::FGe, a, b));
            default: unsupported(&n, "this operation on a floating value");
        }
    }

    const std::optional<IntKind> lk = ir::promoted_int_kind_of(mb_.ti, lt);
    const std::optional<IntKind> rk = ir::promoted_int_kind_of(mb_.ti, rt);
    if (!lk || !rk) unsupported(&n, "an integer operation on an operand with no integer type");
    // The type of the result: the operation's, or what the lowering says.
    const auto finish = [&](Val v) {
        const std::optional<IntKind> k = ir::promoted_int_kind_of(mb_.ti, result);
        if (!k) return v;
        const Shape s = shape(mb_.ti, *k);
        return resize(v, s.ty, s.sgn);
    };

    if (o == BinOp::BitShl || o == BinOp::BitShr) {
        // [expr.shift]: each operand is promoted by itself, the left one
        // decides.
        const Shape ls = shape(mb_.ti, *lk), rs = shape(mb_.ti, *rk);
        const Reg a = resize(l, ls.ty, ls.sgn).reg;
        const Val count = resize(r, rs.ty, rs.sgn);
        const unsigned bits = int_bits(ls.ty);
        trap_if(compare(Op::ULe, constant(rs.ty, bits), count.reg),
                "shift count is out of range for a " + std::to_string(bits)
                    + "-bit operand ([expr.shift]/1: undefined behaviour)" + mb_.where(n));
        const Reg c = resize(count, ls.ty, false).reg;
        const Op x = o == BinOp::BitShl ? Op::Shl : ls.sgn ? Op::AShr : Op::LShr;
        return finish({op(x, ls.ty, a, c), ls.sgn});
    }

    const Shape s = shape(mb_.ti, *lk == *rk ? *lk
                                             : semantics::usual_arithmetic_int_kind(*lk, *rk, mb_.ti));
    const Reg a = resize(l, s.ty, s.sgn).reg, b = resize(r, s.ty, s.sgn).reg;
    const auto arith = [&](Op x) { return finish({op(x, s.ty, a, b), s.sgn}); };
    const Op less = s.sgn ? Op::SLt : Op::ULt, at_most = s.sgn ? Op::SLe : Op::ULe;
    switch (o) {
        case BinOp::Add: return arith(Op::Add);
        case BinOp::Sub: return arith(Op::Sub);
        case BinOp::Mul: return arith(Op::Mul);
        case BinOp::BitAnd: return arith(Op::And);
        case BinOp::BitOr: return arith(Op::Or);
        case BinOp::BitXor: return arith(Op::Xor);
        case BinOp::Div:
        case BinOp::Mod:
            trap_if(compare(Op::Eq, b, constant(s.ty, 0)), text(o) + mb_.where(n));
            if (o == BinOp::Div) return arith(s.sgn ? Op::SDiv : Op::UDiv);
            return arith(s.sgn ? Op::SRem : Op::URem);
        case BinOp::Eq: return flag(compare(Op::Eq, a, b));
        case BinOp::Ne: return flag(compare(Op::Ne, a, b));
        case BinOp::Lt: return flag(compare(less, a, b));
        case BinOp::Le: return flag(compare(at_most, a, b));
        case BinOp::Gt: return flag(compare(less, b, a));
        case BinOp::Ge: return flag(compare(at_most, b, a));
        default: unsupported(&n, "this binary operation");
    }
}

// Unary `-`, `~` and `!`.
Val FunctionBuilder::unary(const IrNode& n) {
    const IrNode& operand = *n.children[0];
    if (n.un_op == UnOp::LogicalNot && is_member_pointer(strip_ref(operand.type)))
        return flag(compare_const(Op::Eq, member_truth(operand), 0));
    const Val v = scalar(operand);
    if (v.reg == kNoReg) unsupported(&n, "an operand without a value");
    if (n.un_op == UnOp::LogicalNot) return flag(compare_const(Op::Eq, truth(v), 0));
    const TypePtr rt = strip_ref(n.type);
    if (is_float(ty(v.reg))) {
        // A value in an excess format is negated there; the sign is exact.
        return {op(Op::FNeg, ty(v.reg), v.reg)};
    }
    std::optional<IntKind> k = ir::promoted_int_kind_of(mb_.ti, rt);
    if (!k) k = ir::promoted_int_kind_of(mb_.ti, strip_ref(operand.type));
    if (!k || !is_int(ty(v.reg))) unsupported(&n, "a unary operation on an operand with no integer type");
    const Shape s = shape(mb_.ti, *k);
    return {op(n.un_op == UnOp::Neg ? Op::Neg : Op::Not, s.ty, resize(v, s.ty, s.sgn).reg), s.sgn};
}

// `__builtin_bit_cast` between scalars: through memory.
Val FunctionBuilder::bit_cast(Val v, TypePtr to, const IrNode& n) {
    const Ty from = ty(v.reg), dst = mb_.scalar(to);
    if (dst == Ty::None) unsupported(&n, "a bit cast to a class or an array");
    if (from == dst) return {v.reg, mb_.is_signed(to)};
    if (byte_size(*mb_.out, from) != byte_size(*mb_.out, dst))
        unsupported(&n, "a bit cast between types of different sizes");
    Slot s;
    s.size = byte_size(*mb_.out, from);
    s.align = 16;
    s.name = "bit_cast";
    f_.slots.push_back(std::move(s));
    const Reg p = reg(Ty::Ptr);
    emit(Op::SlotAddr, Ty::Ptr, p).id = static_cast<std::uint32_t>(f_.slots.size() - 1);
    emit(Op::Store, from, kNoReg, p, v.reg);
    const Reg r = reg(dst);
    emit(Op::Load, dst, r, p);
    return {r, mb_.is_signed(to)};
}

// `++` / `--` on the object at n's operand: `result` is the expression's
// value, the place the operand's.
Place FunctionBuilder::step(const IrNode& n, Val& result) {
    const Place p = place(*n.children[0]);
    const Val before = load(p, &n);
    const std::int64_t delta = n.un_op == UnOp::PreInc || n.un_op == UnOp::PostInc ? 1 : -1;
    Val after;
    if (is_pointer(p.type)) {
        const Ty pint = pointer_int(*mb_.out);
        after = {op(Op::PtrAdd, Ty::Ptr, before.reg, constant(pint, delta * step_of(p.type, n)))};
    } else if (p.type->kind == TypeKind::Float) {
        const Ty t = mb_.format(mb_.ti.evaluation_float_kind(p.type->float_.kind));
        const Reg one = convert_float({constant(Ty::I32, delta), true}, t).reg;
        after = convert({op(Op::FAdd, t, convert_float(before, t).reg, one)}, p.type, &n);
    } else {
        const std::optional<IntKind> k = ir::promoted_int_kind_of(mb_.ti, p.type);
        if (!k) unsupported(&n, "an increment of an object with no arithmetic type");
        const Shape s = shape(mb_.ti, *k);
        after = convert({op_const(Op::Add, s.ty, resize(before, s.ty, s.sgn).reg, delta), s.sgn},
                        p.type, &n);
    }
    after = fit(p, after);
    store(p, after, &n);
    result = n.un_op == UnOp::PreInc || n.un_op == UnOp::PreDec ? after : before;
    return p;
}

}  // namespace lir
