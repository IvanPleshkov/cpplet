#include "backends/interp_ops.h"

#include <functional>
#include <variant>

namespace ir {

bool to_bool(const Value& v) {
    if (auto* b = std::get_if<bool>(&v.payload))         return *b;
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) return *i != 0;
    if (auto* f = std::get_if<double>(&v.payload))       return *f != 0.0;
    if (auto* p = std::get_if<Value*>(&v.payload))       return *p != nullptr;
    if (auto* fp = std::get_if<Function*>(&v.payload))   return *fp != nullptr;
    return false;
}

std::int64_t to_int(const Value& v) {
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) return *i;
    if (auto* b = std::get_if<bool>(&v.payload))         return *b ? 1 : 0;
    if (auto* f = std::get_if<double>(&v.payload))
        return static_cast<std::int64_t>(*f);
    return 0;
}

Value apply_bin_op(BinOp op, const Value& l, const Value& r,
                   TypePtr result_type, const FailFn& fail) {
    // Function-pointer equality (`fp == nullptr` / `fp == gp`).
    {
        auto* lfp = std::get_if<Function*>(&l.payload);
        auto* rfp = std::get_if<Function*>(&r.payload);
        auto* lvp = std::get_if<Value*>(&l.payload);
        auto* rvp = std::get_if<Value*>(&r.payload);
        const bool l_fp_or_null = lfp != nullptr || (lvp && *lvp == nullptr);
        const bool r_fp_or_null = rfp != nullptr || (rvp && *rvp == nullptr);
        if ((lfp || rfp) && l_fp_or_null && r_fp_or_null
            && (op == BinOp::Eq || op == BinOp::Ne)) {
            Function* L = lfp ? *lfp : nullptr;
            Function* R = rfp ? *rfp : nullptr;
            Value out; out.type = result_type;
            out.payload = (op == BinOp::Eq) ? (L == R) : (L != R);
            return out;
        }
    }
    // Data-pointer arithmetic / comparison.
    auto* lp = std::get_if<Value*>(&l.payload);
    auto* rp = std::get_if<Value*>(&r.payload);
    if (lp || rp) {
        Value out; out.type = result_type;
        if (op == BinOp::Add) {
            if (lp && !rp) { out.payload = *lp + to_int(r); return out; }
            if (rp && !lp) { out.payload = *rp + to_int(l); return out; }
            fail("cannot add two pointers"); return out;
        }
        if (op == BinOp::Sub) {
            if (lp && rp) { out.payload = (*lp) - (*rp); return out; }
            if (lp && !rp) { out.payload = *lp - to_int(r); return out; }
            fail("invalid pointer subtraction"); return out;
        }
        if (lp && rp) {
            Value* L = *lp; Value* R = *rp;
            switch (op) {
                case BinOp::Eq: out.payload = (L == R); return out;
                case BinOp::Ne: out.payload = (L != R); return out;
                case BinOp::Lt: out.payload = std::less<Value*>{}(L, R); return out;
                case BinOp::Le: out.payload = !std::less<Value*>{}(R, L); return out;
                case BinOp::Gt: out.payload = std::less<Value*>{}(R, L); return out;
                case BinOp::Ge: out.payload = !std::less<Value*>{}(L, R); return out;
                default: break;
            }
        }
        if ((lp && !rp) || (!lp && rp)) {
            Value* L = lp ? *lp : nullptr;
            Value* R = rp ? *rp : nullptr;
            if (op == BinOp::Eq) { out.payload = (L == R); return out; }
            if (op == BinOp::Ne) { out.payload = (L != R); return out; }
        }
        fail("unsupported pointer binary op"); return out;
    }
    Value out; out.type = result_type;
    // Floating-point path.
    const bool l_fp = std::holds_alternative<double>(l.payload);
    const bool r_fp = std::holds_alternative<double>(r.payload);
    if (l_fp || r_fp) {
        auto to_double = [](const Value& v) -> double {
            if (auto* d = std::get_if<double>(&v.payload)) return *d;
            if (auto* i = std::get_if<std::int64_t>(&v.payload))
                return static_cast<double>(*i);
            if (auto* b = std::get_if<bool>(&v.payload)) return *b ? 1.0 : 0.0;
            return 0.0;
        };
        const double ld = to_double(l);
        const double rd = to_double(r);
        switch (op) {
            case BinOp::Add: out.payload = ld + rd; return out;
            case BinOp::Sub: out.payload = ld - rd; return out;
            case BinOp::Mul: out.payload = ld * rd; return out;
            case BinOp::Div:
                if (rd == 0.0) { fail("division by zero"); return out; }
                out.payload = ld / rd; return out;
            case BinOp::Lt: out.payload = (ld <  rd); return out;
            case BinOp::Le: out.payload = (ld <= rd); return out;
            case BinOp::Gt: out.payload = (ld >  rd); return out;
            case BinOp::Ge: out.payload = (ld >= rd); return out;
            case BinOp::Eq: out.payload = (ld == rd); return out;
            case BinOp::Ne: out.payload = (ld != rd); return out;
            default: fail("unhandled binary op on floating-point"); return out;
        }
    }
    // Integer path (signed/unsigned aware).
    const std::int64_t li = to_int(l);
    const std::int64_t ri = to_int(r);
    const auto is_unsigned = [](const Value& v) {
        return v.type && v.type->kind == TypeKind::Int && !v.type->int_.sgn;
    };
    const bool unsigned_cmp = is_unsigned(l) || is_unsigned(r);
    const std::uint64_t lu = static_cast<std::uint64_t>(li);
    const std::uint64_t ru = static_cast<std::uint64_t>(ri);
    switch (op) {
        case BinOp::Add: out.payload = li + ri; return out;
        case BinOp::Sub: out.payload = li - ri; return out;
        case BinOp::Mul: out.payload = li * ri; return out;
        case BinOp::Div:
            if (ri == 0) { fail("division by zero"); return out; }
            out.payload = unsigned_cmp
                ? static_cast<std::int64_t>(lu / ru) : (li / ri);
            return out;
        case BinOp::Mod:
            if (ri == 0) { fail("modulo by zero"); return out; }
            out.payload = unsigned_cmp
                ? static_cast<std::int64_t>(lu % ru) : (li % ri);
            return out;
        case BinOp::Lt: out.payload = unsigned_cmp ? (lu <  ru) : (li <  ri); return out;
        case BinOp::Le: out.payload = unsigned_cmp ? (lu <= ru) : (li <= ri); return out;
        case BinOp::Gt: out.payload = unsigned_cmp ? (lu >  ru) : (li >  ri); return out;
        case BinOp::Ge: out.payload = unsigned_cmp ? (lu >= ru) : (li >= ri); return out;
        case BinOp::Eq: out.payload = (li == ri); return out;
        case BinOp::Ne: out.payload = (li != ri); return out;
        case BinOp::BitAnd: out.payload = li & ri; return out;
        case BinOp::BitOr:  out.payload = li | ri; return out;
        case BinOp::BitXor: out.payload = li ^ ri; return out;
        case BinOp::BitShl: {
            const Type* lhs_t = l.type ? l.type : result_type;
            const bool lhs_unsigned = lhs_t && lhs_t->kind == TypeKind::Int
                && !lhs_t->int_.sgn;
            if (lhs_unsigned) {
                const std::uint8_t bits = lhs_t->int_.bits ? lhs_t->int_.bits : 64;
                const std::uint64_t mask = (bits >= 64) ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << bits) - 1);
                const std::uint64_t lum = static_cast<std::uint64_t>(li) & mask;
                out.payload = static_cast<std::int64_t>((lum << ri) & mask);
            } else {
                out.payload = li << ri;
            }
            return out;
        }
        case BinOp::BitShr: {
            const Type* lhs_t = l.type ? l.type : result_type;
            const bool lhs_unsigned = lhs_t && lhs_t->kind == TypeKind::Int
                && !lhs_t->int_.sgn;
            if (lhs_unsigned) {
                const std::uint8_t bits = lhs_t->int_.bits ? lhs_t->int_.bits : 64;
                const std::uint64_t mask = (bits >= 64) ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << bits) - 1);
                const std::uint64_t lum = static_cast<std::uint64_t>(li) & mask;
                out.payload = static_cast<std::int64_t>((lum >> ri) & mask);
            } else {
                out.payload = li >> ri;
            }
            return out;
        }
        default: fail("unhandled binary op"); return out;
    }
}

Value apply_unary_op(UnOp op, const Value& operand,
                     TypePtr result_type, const FailFn& fail) {
    Value v; v.type = result_type;
    switch (op) {
        case UnOp::Neg:
            if (auto* d = std::get_if<double>(&operand.payload)) v.payload = -*d;
            else v.payload = -to_int(operand);
            return v;
        case UnOp::BitNot:     v.payload = ~to_int(operand);  return v;
        case UnOp::LogicalNot: v.payload = !to_bool(operand); return v;
        default: fail("apply_unary_op: not a value-operand unary op"); return v;
    }
}

}  // namespace ir
