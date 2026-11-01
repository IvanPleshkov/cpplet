#include "backends/interp_ops.h"

#include <functional>
#include <variant>

#include "ir/arith_conv.h"
#include "semantics/declaration.h"
#include "semantics/symbol_table.h"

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

// `promoted_int_shape` / `common_int_shape` are shared with lowering —
// ir/arith_conv.h, so the width an expression is *typed* with and the width
// its result *wraps to* can never drift apart again (#637).

// Wrap an integer result to `bits`/`sgn`, matching C++ modular integer
// semantics ([basic.fundamental]: unsigned wraps mod 2^bits; signed overflow
// is UB but a 2's-complement wrap is the universally-expected behaviour).
static std::int64_t narrow_bits(std::int64_t raw, unsigned bits, bool sgn) {
    if (bits >= 64) return raw;        // nothing to mask
    const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
    std::uint64_t u = static_cast<std::uint64_t>(raw) & mask;
    if (sgn) {
        const std::uint64_t sign_bit = std::uint64_t{1} << (bits - 1);
        if (u & sign_bit) u |= ~mask;  // sign-extend into the 64-bit payload
    }
    return static_cast<std::int64_t>(u);
}

// Wrap an integer arithmetic result to the (promoted) width and signedness of
// its result type. The interpreter holds every integer in a 64-bit payload, so
// without this an `int` (32-bit) multiply that exceeds 2^31 silently kept its
// full 64-bit value instead of overflowing.
//
// Per the usual arithmetic conversions the result of an arithmetic operator is
// never narrower than `int`, so a sub-int result type (which arises whenever
// lowering hands the operand type straight through as the result type) is
// promoted to 32-bit signed rather than truncated below it.
static std::int64_t narrow_int(const ::target::TargetInfo& ti,
                               std::int64_t raw, const Type* t) {
    unsigned bits = 0;
    bool sgn = true;
    promoted_int_shape(ti, t, bits, sgn);
    return narrow_bits(raw, bits, sgn);
}

void check_ptr_bounds(const Value& carrier, Value* p, std::int64_t idx,
                      const char* what, const FailFn& fail) {
    if (carrier.ptr_meta_id() == 0 || !p) return;   // #2048 fast path
    const PtrMeta meta = ptr_meta_at(carrier.ptr_meta_id());
    Value* base = meta.prov_base;
    if (!base) return;
    const std::size_t n = meta.prov_count;
    // `std::less` rather than raw `<`: `p` is derived from `base` in
    // every shape we stamp, but a cast could have moved it elsewhere
    // and only `std::less` is a total order over unrelated pointers.
    if (std::less<Value*>{}(p, base) || std::less<Value*>{}(base + n, p))
        return;                                  // not inside its own block
    const std::int64_t off = static_cast<std::int64_t>(p - base);
    // Bound `idx` against the block instead of forming `off + idx`:
    // the guest may hand us any int64 and the sum would overflow
    // before the comparison could reject it.
    if (idx < -off || idx > static_cast<std::int64_t>(n) - off) {
        // Wraps on a hostile index; it only ever reaches the message.
        const std::int64_t target = static_cast<std::int64_t>(
            static_cast<std::uint64_t>(off) + static_cast<std::uint64_t>(idx));
        fail(std::string(what) + ": index " + std::to_string(target)
             + " is out of bounds for a block of " + std::to_string(n)
             + " element" + (n == 1 ? "" : "s"));
    }
}

// Byte size of what a pointer/reference type points at; -1 when it
// isn't a pointer or the pointee has no computable layout (`void*`,
// an incomplete class).
std::int64_t ptr_elem_bytes(const ::target::Target& tg, TypePtr t) {
    if (!t) return -1;
    if (t->kind != TypeKind::Pointer && t->kind != TypeKind::Reference)
        return -1;
    TypePtr pointee = t->pointee;
    // `&container[i]` lowers to an AddrOf over a `T&`-returning call,
    // and the AddrOf node keeps the reference in its type:
    // `Pointer(Reference(T))`. The object being stepped over is still
    // a `T` — without this peel `&_data[0] + 1` would advance by a
    // pointer width instead of `sizeof(T)`.
    if (pointee && pointee->kind == TypeKind::Reference)
        pointee = pointee->pointee;
    return type_byte_size(tg, pointee);
}

// `q = p ± k` — what the fresh `q` inherits from `p`.
//
// Issue #452 — `q` keeps `p`'s provenance, so the block stays
// attributable however far the pointer is carried through the program.
//
// Issue #645 — `q` moves `k * sizeof(*p)` BYTES along the same complete
// object, so the anchor shifts by that much. Without a known element
// size we cannot say where `q` landed, and leaving the old offset in
// place would be worse than saying nothing: `q` would claim to be at
// `p`'s position and a later difference would report 0.
//
// #2048 — both in ONE `set_ptr_meta` (one intern: no intermediate
// `{base, count, null}` record enters the never-freed table).
static void carry_ptr(const ::target::Target& tg, Value& out,
                      const Value& from, std::int64_t k) {
    if (from.ptr_meta_id() == 0) return;   // nothing to carry
    const PtrMeta meta = ptr_meta_at(from.ptr_meta_id());
    const std::int64_t elem = ptr_elem_bytes(tg, from.type);
    if (!meta.obj_root || elem <= 0) {     // stays unanchored
        out.set_ptr_meta(meta.prov_base, meta.prov_count, nullptr, 0);
        return;
    }
    out.set_ptr_meta(meta.prov_base, meta.prov_count, meta.obj_root,
                     from.obj_off() + k * elem);
}

// Issue #645 — `p - q` in units of the pointee type.
//
// The raw host distance `(*lp) - (*rp)` counts interpreter CELLS, and
// a cell is one scalar or one subobject whatever its width. That is
// the right answer only when both pointers walk the same homogeneous
// run of cells with a pointee type that is exactly one cell wide —
// true for `&a[i] - &a[j]`, false the moment a `(char*)` (or any other
// retyping) cast is involved, and meaningless across the members of a
// struct. When both sides carry a byte anchor into the SAME complete
// object we can answer in bytes and divide by the real element size,
// which is what makes `(char*)&s.c - (char*)&s` equal 8 and agree with
// `sizeof(S)`. Otherwise the cell distance stays as the fallback.
static std::int64_t ptr_diff(const ::target::Target& tg, const Value& l,
                             const Value& r) {
    Value* const lp = *std::get_if<Value*>(&l.payload);
    Value* const rp = *std::get_if<Value*>(&r.payload);
    Value* const lroot = l.obj_root();
    if (lroot && lroot == r.obj_root()) {
        std::int64_t elem = ptr_elem_bytes(tg, l.type);
        if (elem <= 0) elem = ptr_elem_bytes(tg, r.type);
        if (elem > 0) return (l.obj_off() - r.obj_off()) / elem;
    }
    return lp - rp;
}

Value apply_bin_op(const ::target::Target& tg, BinOp op, const Value& l,
                   const Value& r, TypePtr result_type, const FailFn& fail) {
    const ::target::TargetInfo& ti = tg.info;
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
        // Issue #452 — the pointer ± integer forms are where a wild
        // pointer is BORN, and the only place it can still be blamed on
        // a block: once `p + 100` exists, the dereference site can no
        // longer tell where it came from, and [expr.add]/4 makes the
        // addition itself the undefined step. Pointer difference and the
        // comparisons below are left alone — they produce no pointer.
        if (op == BinOp::Add) {
            if (lp && !rp) {
                const std::int64_t k = to_int(r);
                check_ptr_bounds(l, *lp, k, "pointer arithmetic", fail);
                out.payload = *lp + k; carry_ptr(tg, out, l, k); return out;
            }
            if (rp && !lp) {
                const std::int64_t k = to_int(l);
                check_ptr_bounds(r, *rp, k, "pointer arithmetic", fail);
                out.payload = *rp + k; carry_ptr(tg, out, r, k); return out;
            }
            fail("cannot add two pointers"); return out;
        }
        if (op == BinOp::Sub) {
            if (lp && rp) { out.payload = ptr_diff(tg, l, r); return out; }
            if (lp && !rp) {
                const std::int64_t k = to_int(r);
                // Negate through uint64: `p - INT64_MIN` would overflow
                // the negation itself.
                const std::int64_t step = static_cast<std::int64_t>(
                    0u - static_cast<std::uint64_t>(k));
                check_ptr_bounds(l, *lp, step, "pointer arithmetic", fail);
                out.payload = *lp - k; carry_ptr(tg, out, l, step); return out;
            }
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
    // Usual arithmetic conversions: convert BOTH operands to their common
    // type, then let that type decide signed vs. unsigned (#245).
    unsigned cbits = 0;
    bool csgn = true;
    common_int_shape(ti, l.type, r.type, cbits, csgn);
    const std::int64_t lc = narrow_bits(li, cbits, csgn);
    const std::int64_t rc = narrow_bits(ri, cbits, csgn);
    const bool unsigned_cmp = !csgn;
    const std::uint64_t lu = static_cast<std::uint64_t>(lc);
    const std::uint64_t ru = static_cast<std::uint64_t>(rc);
    switch (op) {
        case BinOp::Add: out.payload = narrow_int(ti, li + ri, result_type); return out;
        case BinOp::Sub: out.payload = narrow_int(ti, li - ri, result_type); return out;
        case BinOp::Mul: out.payload = narrow_int(ti, li * ri, result_type); return out;
        case BinOp::Div:
            if (rc == 0) { fail("division by zero"); return out; }
            out.payload = narrow_int(ti, unsigned_cmp
                ? static_cast<std::int64_t>(lu / ru) : (lc / rc), result_type);
            return out;
        case BinOp::Mod:
            if (rc == 0) { fail("modulo by zero"); return out; }
            out.payload = narrow_int(ti, unsigned_cmp
                ? static_cast<std::int64_t>(lu % ru) : (lc % rc), result_type);
            return out;
        case BinOp::Lt: out.payload = unsigned_cmp ? (lu <  ru) : (lc <  rc); return out;
        case BinOp::Le: out.payload = unsigned_cmp ? (lu <= ru) : (lc <= rc); return out;
        case BinOp::Gt: out.payload = unsigned_cmp ? (lu >  ru) : (lc >  rc); return out;
        case BinOp::Ge: out.payload = unsigned_cmp ? (lu >= ru) : (lc >= rc); return out;
        // Equality obeys the same conversions: `int(-1) == 4294967295u` is
        // true, because -1 converts to the unsigned common type.
        case BinOp::Eq: out.payload = (lc == rc); return out;
        case BinOp::Ne: out.payload = (lc != rc); return out;
        case BinOp::BitAnd: out.payload = narrow_int(ti, li & ri, result_type); return out;
        case BinOp::BitOr:  out.payload = narrow_int(ti, li | ri, result_type); return out;
        case BinOp::BitXor: out.payload = narrow_int(ti, li ^ ri, result_type); return out;
        case BinOp::BitShl:
        case BinOp::BitShr: {
            // [expr.shift]: both operands are promoted and the result has the
            // type of the *promoted* left operand — so the width/signedness a
            // shift wraps to comes from the left operand, after promotion. An
            // `unsigned char`/`unsigned short` operand therefore shifts as
            // `int`; masking to its own 8/16 bits would drop every bit the
            // shift moved out of the narrow operand (`(unsigned char)3 << 30`
            // is -1073741824, not 0). A compound `E1 <<= E2` gets its
            // narrowing back to E1's type from lowering ([expr.ass]/7).
            // Shifting `int` left into bit 31 wraps to INT_MIN instead of
            // keeping a 64-bit payload (#243, #244).
            const Type* lhs_t = l.type ? l.type : result_type;
            unsigned bits = 0;
            bool sgn = true;
            promoted_int_shape(ti, lhs_t, bits, sgn);
            const std::uint64_t mask = (bits >= 64) ? ~std::uint64_t{0}
                : ((std::uint64_t{1} << bits) - 1);
            const std::int64_t lhs_v = narrow_bits(li, bits, sgn);
            std::int64_t raw;
            if (op == BinOp::BitShl) {
                raw = static_cast<std::int64_t>(
                    (static_cast<std::uint64_t>(lhs_v) & mask) << ri);
            } else if (sgn) {
                raw = lhs_v >> ri;     // arithmetic shift, sign-preserving
            } else {
                raw = static_cast<std::int64_t>(
                    (static_cast<std::uint64_t>(lhs_v) & mask) >> ri);
            }
            out.payload = narrow_bits(raw, bits, sgn);
            return out;
        }
        default: fail("unhandled binary op"); return out;
    }
}

Value apply_unary_op(const ::target::TargetInfo& ti, UnOp op,
                     const Value& operand, TypePtr result_type,
                     const FailFn& fail) {
    Value v; v.type = result_type;
    switch (op) {
        case UnOp::Neg:
            if (auto* d = std::get_if<double>(&operand.payload)) v.payload = -*d;
            else {
                // Compute in the unsigned carrier to avoid host overflow,
                // then normalize to the promoted result type, as binary
                // arithmetic does. In particular, -1u is UINT_MAX, not a
                // negative payload that later widens to ULLONG_MAX.
                const auto raw = std::uint64_t{0}
                    - static_cast<std::uint64_t>(to_int(operand));
                v.payload = narrow_int(ti, static_cast<std::int64_t>(raw),
                                       result_type);
            }
            return v;
        case UnOp::BitNot:
            v.payload = narrow_int(ti, ~to_int(operand), result_type);
            return v;
        case UnOp::LogicalNot: v.payload = !to_bool(operand); return v;
        default: fail("apply_unary_op: not a value-operand unary op"); return v;
    }
}

bool try_dispatch_meta(const Function& fn, const std::vector<Value>& args,
                       const ::SymbolTable& symbols, Value& out) {
    if (!fn.is_consteval || args.empty()) return false;
    // `info` lowers as a raw int64 id (the single-field wrapper is
    // dropped on var-decl init); also accept the ValueList-wrapped shape.
    std::int64_t id = -1;
    bool have_id = false;
    if (auto* i = std::get_if<std::int64_t>(&args[0].payload)) {
        id = *i; have_id = true;
    } else if (auto* vl = get_list_if(&args[0].payload)) {
        if (!vl->empty())
            if (auto* i2 = std::get_if<std::int64_t>(&(*vl)[0].payload)) {
                id = *i2; have_id = true;
            }
    }
    if (!have_id || id < 0) return false;
    const Declaration* d =
        symbols.reflection_lookup(static_cast<std::uint32_t>(id));
    const std::string_view name = fn.name;
    auto bool_value = [&](bool v) {
        Value r; r.payload = v; r.type = fn.return_type; return r;
    };
    auto int_value = [&](std::int64_t v) {
        Value r; r.payload = v; r.type = fn.return_type; return r;
    };
    if (name == "has_identifier") { out = bool_value(d != nullptr); return true; }
    if (name == "is_type") {
        out = bool_value(d && (d->kind == DeclKind::Type
                               || d->kind == DeclKind::TypeAlias));
        return true;
    }
    if (name == "is_variable") {
        out = bool_value(d && d->kind == DeclKind::Variable); return true;
    }
    if (name == "is_function") {
        out = bool_value(d && d->kind == DeclKind::Function); return true;
    }
    if (name == "is_namespace") {
        out = bool_value(d && d->kind == DeclKind::Namespace); return true;
    }
    if (name == "is_enumerator") {
        out = bool_value(d && d->kind == DeclKind::Enumerator); return true;
    }
    if (name == "is_template") {
        out = bool_value(d && d->is_template); return true;
    }
    if (name == "is_template_specialization" || name == "is_specialization") {
        out = bool_value(d && d->is_specialization); return true;
    }
    // Class-key predicates go through the semantic accessor rather than
    // the Declaration's AST back-pointer: the backend consumes semantic
    // facts, not parser node shape (#290). The AST-fold twin of this
    // dispatcher (intrinsics.cpp) reads the same accessor, so the two
    // answers cannot drift.
    if (name == "is_class") {
        const ClassKey k = class_key_of(d);
        out = bool_value(k == ClassKey::Class || k == ClassKey::Struct);
        return true;
    }
    if (name == "is_union") {
        out = bool_value(class_key_of(d) == ClassKey::Union); return true;
    }
    if (name == "is_type_alias" || name == "is_alias") {
        out = bool_value(d && d->kind == DeclKind::TypeAlias); return true;
    }
    if (name == "is_concept") {
        out = bool_value(d && d->kind == DeclKind::Concept); return true;
    }
    if (name == "is_explicit")       { out = bool_value(d && d->is_explicit); return true; }
    if (name == "is_noexcept")       { out = bool_value(d && d->is_noexcept); return true; }
    if (name == "is_virtual")        { out = bool_value(d && d->is_virtual); return true; }
    if (name == "is_pure_virtual")   { out = bool_value(d && d->is_pure_virtual); return true; }
    if (name == "is_static_member")  { out = bool_value(d && d->is_static_member); return true; }
    if (name == "is_mutable_member") { out = bool_value(d && d->is_mutable_member); return true; }
    if (name == "is_inline")         { out = bool_value(d && d->is_inline); return true; }
    if (name == "is_constexpr")      { out = bool_value(d && d->is_constexpr); return true; }
    if (name == "is_consteval")      { out = bool_value(d && d->is_consteval); return true; }
    if (name == "is_constinit")      { out = bool_value(d && d->is_constinit); return true; }
    if (name == "is_const")          { out = bool_value(d && d->is_const_method); return true; }
    if (name == "is_final")          { out = bool_value(d && d->is_final_member); return true; }
    if (name == "is_public") {
        out = bool_value(d && d->access == Declaration::Access::Public); return true;
    }
    if (name == "is_private") {
        out = bool_value(d && d->access == Declaration::Access::Private); return true;
    }
    if (name == "is_protected") {
        out = bool_value(d && d->access == Declaration::Access::Protected); return true;
    }
    if (name == "is_constructor" || name == "is_destructor"
        || name == "is_volatile") {
        out = bool_value(false); return true;
    }
    if (name == "bases_count") {
        std::size_t n = (d && d->kind == DeclKind::Type) ? d->bases.size() : 0;
        out = int_value(static_cast<std::int64_t>(n)); return true;
    }
    return false;
}

}  // namespace ir
