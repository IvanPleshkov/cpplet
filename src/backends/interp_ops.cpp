#include "backends/interp_ops.h"

#include <functional>
#include <cstring>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <variant>

#include "ir/arith_conv.h"
#include "ir/dump.h"
#include "semantics/declaration.h"
#include "semantics/symbol_table.h"
#include "text_format.h"

// #2300 T5 — `float` / `double` register values ARE IEEE binary32 /
// binary64 (design §6): the executor computes a `float` operation in the
// host `float` and a `double` one in the host `double`, so both must be
// those exact formats, and the host must evaluate them without excess
// precision (FLT_EVAL_METHOD 0, what the targets publish) — or a `float`
// sum would be rounded to binary32 only when it is stored.
static_assert(std::numeric_limits<float>::is_iec559
                  && std::numeric_limits<float>::digits == 24,
              "the executor's IEEESingle is the host float");
static_assert(std::numeric_limits<double>::is_iec559
                  && std::numeric_limits<double>::digits == 53,
              "the executor's IEEEDouble is the host double");
#if defined(__FLT_EVAL_METHOD__) && __FLT_EVAL_METHOD__ != 0
#error "the executor needs a host that evaluates float/double without excess precision (FLT_EVAL_METHOD 0)"
#endif

namespace ir {

namespace {

TypePtr peel_reference(TypePtr t) {
    while (t && t->kind == TypeKind::Reference) t = t->pointee;
    return t;
}

bool is_int_or_bool(TypePtr t) {
    return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool);
}

bool is_arith(TypePtr t) {
    return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                 || t->kind == TypeKind::Float);
}

// The tail every undefined-behaviour trap appends under a constant
// evaluation: the condition is then not a constant expression.
std::string ub_in_constant(EvalMode mode) {
    return mode.constant
               ? std::string(", so not allowed in a constant expression "
                             "([expr.const]/5.8)")
               : std::string();
}

bool holds_float(const Value& v) {
    return std::holds_alternative<float>(v.payload)
           || std::holds_alternative<double>(v.payload)
           || std::holds_alternative<SoftFloat>(v.payload);
}

bool holds_int_or_bool(const Value& v) {
    return std::holds_alternative<Wide>(v.payload)
           || std::holds_alternative<bool>(v.payload);
}

// The static type an operand is computed in: the operand node's own
// (peeled) type when it is arithmetic, else the value's — the fallback
// for a caller with no node at hand. Null when neither is arithmetic.
TypePtr operand_type(TypePtr stat, const Value& v) {
    stat = peel_reference(stat);
    if (is_arith(stat)) return stat;
    TypePtr vt = peel_reference(v.type);
    return is_arith(vt) ? vt : nullptr;
}

std::uint64_t double_bits(double d) {
    std::uint64_t b = 0;
    std::memcpy(&b, &d, sizeof b);
    return b;
}
double double_of_bits(std::uint64_t b) {
    double d = 0;
    std::memcpy(&d, &b, sizeof d);
    return d;
}
std::uint32_t float_bits(float f) {
    std::uint32_t b = 0;
    std::memcpy(&b, &f, sizeof b);
    return b;
}
float float_of_bits(std::uint32_t b) {
    float f = 0;
    std::memcpy(&f, &b, sizeof f);
    return f;
}

// The value of a floating payload as a host binary64: exact from
// binary32, CORRECTLY ROUNDED from a soft format (the engine rounds; the
// host only receives the bits).
double float_as_double(const Value& v) {
    if (auto* d = std::get_if<double>(&v.payload)) return *d;
    if (auto* f = std::get_if<float>(&v.payload)) return *f;
    if (auto* x = std::get_if<SoftFloat>(&v.payload))
        return double_of_bits(soft_to_ieee(*x, ::target::FloatFormat::IEEEDouble));
    return 0.0;
}
// The same as a host binary32, rounded once.
float float_as_float(const Value& v) {
    if (auto* f = std::get_if<float>(&v.payload)) return *f;
    if (auto* d = std::get_if<double>(&v.payload)) return static_cast<float>(*d);
    if (auto* x = std::get_if<SoftFloat>(&v.payload))
        return float_of_bits(static_cast<std::uint32_t>(
            soft_to_ieee(*x, ::target::FloatFormat::IEEESingle)));
    return 0.0f;
}
// A floating payload in soft format `f`: exact when `f` is wider,
// correctly rounded otherwise.
SoftFloat float_as_soft(const Value& v, ::target::FloatFormat f) {
    if (auto* x = std::get_if<SoftFloat>(&v.payload)) return soft_convert(*x, f);
    if (auto* d = std::get_if<double>(&v.payload))
        return soft_from_ieee(f, double_bits(*d), soft_binary64_params(),
                              ::target::FloatFormat::IEEEDouble);
    if (auto* fl = std::get_if<float>(&v.payload))
        return soft_from_ieee(f, float_bits(*fl), soft_binary32_params(),
                              ::target::FloatFormat::IEEESingle);
    return soft_zero(f, false);
}
// [conv.fpint]/1 of a floating payload: truncated toward zero; false for
// NaN / infinity / a truncation outside 128 bits of that signedness.
bool float_trunc(const Value& v, bool sgn, Wide& out) {
    if (auto* x = std::get_if<SoftFloat>(&v.payload))
        return soft_to_wide(*x, sgn, out);
    return wide_from_double(float_as_double(v), sgn, out);
}


}  // namespace

// #2300 T7c-2b — [basic.indet]/2's narrow exceptions (interp_ops.h).
bool indeterminate_copyable(const ::target::TargetInfo& ti, TypePtr t) {
    if (!t || t->kind != TypeKind::Int || t->int_.field_bits != 0) return false;
    if (t->int_.kind == ::target::IntKind::UChar) return true;
    return t->int_.kind == ::target::IntKind::Char
           && !ti.is_signed(::target::IntKind::Char);
}

Value indeterminate_value(TypePtr t) {
    Value v;
    v.type = t;
    v.payload = Wide{};
    v.set_indeterminate(true);
    return v;
}

namespace {
const FailFn* g_indeterminate_use = nullptr;
const char* bin_op_text(BinOp op) {
    static const char* const t[] = {"+", "-", "*", "/", "%", "<", "<=", ">",
                                    ">=", "==", "!=", "&&", "||", "&", "|",
                                    "^", "<<", ">>"};
    const auto i = static_cast<std::size_t>(op);
    return i < sizeof t / sizeof t[0] ? t[i] : "?";
}
}

void set_indeterminate_use_handler(const FailFn* h) { g_indeterminate_use = h; }

void indeterminate_use(const std::string& what) {
    const std::string m = "use of an indeterminate value ([basic.indet]/2): " + what
        + " (only an unsigned ordinary character or std::byte may copy one)";
    if (g_indeterminate_use) (*g_indeterminate_use)(m);
    throw std::runtime_error("cps-interp: " + m);
}

// [conv.bool] — the one rule, shared with the static_assert evaluator.
bool to_bool(const Value& v) {
    if (v.is_indeterminate()) indeterminate_use("its truth value");
    return value_truth(v);
}

Wide to_wide(const Value& v) {
    if (v.is_indeterminate()) indeterminate_use("its integer value");
    if (auto* i = std::get_if<Wide>(&v.payload)) return *i;
    if (auto* g = std::get_if<GuestAddr>(&v.payload)) return Wide::from_u64(g->addr);
    if (auto* b = std::get_if<bool>(&v.payload)) return Wide::from_u64(*b ? 1 : 0);
    if (holds_float(v)) {
        Wide w;
        if (float_trunc(v, /*sgn=*/true, w)) return w;
    }
    return Wide{};
}

std::int64_t to_int(const Value& v) {
    if (v.is_indeterminate()) indeterminate_use("its integer value");
    if (auto* i = std::get_if<Wide>(&v.payload)) return i->low_i64();
    if (auto* g = std::get_if<GuestAddr>(&v.payload))
        return static_cast<std::int64_t>(g->addr);
    if (auto* b = std::get_if<bool>(&v.payload)) return *b ? 1 : 0;
    if (holds_float(v)) {
        Wide w;
        if (float_trunc(v, /*sgn=*/true, w) && w.fits_i64())
            return w.low_i64();
    }
    return 0;
}

IntShape int_shape(const ::target::TargetInfo& ti, TypePtr t) {
    t = peel_reference(t);
    // `int_value_bits` / `int_value_signed` (ir.h), spelled out: this is
    // the executor's hottest type question.
    IntShape s;
    if (!t) return s;
    if (t->kind == TypeKind::Bool) {
        s.bits = 1;
        return s;
    }
    if (t->kind != TypeKind::Int) return s;
    s.bits = t->int_.field_bits ? t->int_.field_bits
                                : ti.int_rep(t->int_.kind).width_bits;
    s.sgn = ti.is_signed(t->int_.kind);
    return s;
}

Value make_int_value(const ::target::TargetInfo& ti, TypePtr t, Wide v) {
    const IntShape s = int_shape(ti, t);
    Value out;
    out.type = t;
    out.payload = wide_wrap(v, s.bits, s.sgn);
    return out;
}

bool float_payload_format(const Value& v, ::target::FloatFormat& fmt) {
    if (std::holds_alternative<float>(v.payload)) {
        fmt = ::target::FloatFormat::IEEESingle;
        return true;
    }
    if (std::holds_alternative<double>(v.payload)) {
        fmt = ::target::FloatFormat::IEEEDouble;
        return true;
    }
    if (auto* x = std::get_if<SoftFloat>(&v.payload)) {
        fmt = x->fmt;
        return true;
    }
    return false;
}

FloatCarrier float_carrier(::target::FloatFormat f) {
    switch (f) {
        case ::target::FloatFormat::IEEESingle: return FloatCarrier::Single;
        case ::target::FloatFormat::IEEEDouble: return FloatCarrier::Double;
        // The soft engine (ir/softfloat.h): every binary format of at
        // most 64 significand digits.
        case ::target::FloatFormat::X87DoubleExtended:
        case ::target::FloatFormat::IEEEHalf:
        case ::target::FloatFormat::BFloat16:
            return soft_supports(f) ? FloatCarrier::Soft : FloatCarrier::None;
        // binary128 needs a 113-bit significand (#2294); double-double is
        // not binary-exponent-regular. Refused, never substituted.
        case ::target::FloatFormat::IEEEQuad:
        case ::target::FloatFormat::PPCDoubleDouble:
            return FloatCarrier::None;
    }
    return FloatCarrier::None;
}

FloatCarrier float_carrier_of(const ::target::TargetInfo& ti, TypePtr t) {
    t = peel_reference(t);
    if (!t || t->kind != TypeKind::Float) return FloatCarrier::None;
    return float_carrier(ti.float_format(t->float_.kind));
}

void refuse_float_format(const ::target::TargetInfo& ti, TypePtr t,
                         const FailFn& fail) {
    refuse_float_kind(ti, t->float_.kind, fail);
}

void refuse_float_kind(const ::target::TargetInfo& ti, ::target::FloatKind k,
                       const FailFn& fail) {
    const ::target::FloatFormat f = ti.float_format(k);
    fail(std::string("floating format not implemented: `")
         + ::target::float_spelling(k) + "` is " + ::target::format_name(f)
         + " on " + ti.triple
         + "; the executor implements IEEESingle, IEEEDouble and (soft)"
           " X87DoubleExtended, IEEEHalf and BFloat16 — binary128 is #2294");
    throw std::runtime_error("refuse_float_format: fail returned");
}

Value make_float_value(const ::target::TargetInfo& ti, TypePtr t, double d,
                       const FailFn& fail) {
    Value out;
    out.type = t;
    switch (float_carrier_of(ti, t)) {
        case FloatCarrier::Single:
            out.payload = static_cast<float>(d);
            return out;
        case FloatCarrier::Double:
            out.payload = d;
            return out;
        case FloatCarrier::Soft:
            out.payload = soft_from_ieee(ti.float_format(peel_reference(t)->float_.kind),
                                         double_bits(d), soft_binary64_params(),
                                         ::target::FloatFormat::IEEEDouble);
            return out;
        default:
            refuse_float_format(ti, t, fail);
    }
}

SoftFloat float_value_as_soft(const Value& v, ::target::FloatFormat f) {
    return float_as_soft(v, f);
}

Value make_float_from_soft(const ::target::TargetInfo& ti, TypePtr t,
                           const SoftFloat& x, const FailFn& fail) {
    Value out;
    out.type = t;
    switch (float_carrier_of(ti, t)) {
        case FloatCarrier::Single:
            out.payload = float_of_bits(static_cast<std::uint32_t>(
                soft_to_ieee(x, ::target::FloatFormat::IEEESingle)));
            return out;
        case FloatCarrier::Double:
            out.payload = double_of_bits(soft_to_ieee(x, ::target::FloatFormat::IEEEDouble));
            return out;
        case FloatCarrier::Soft:
            out.payload = soft_convert(x, ti.float_format(peel_reference(t)->float_.kind));
            return out;
        default:
            refuse_float_format(ti, t, fail);
    }
}

bool convert_scalar(const ::target::TargetInfo& ti, const Value& v,
                    TypePtr from, TypePtr to, Value& out,
                    const FailFn& fail, EvalMode mode) {
    if (v.is_indeterminate()) {   // #2300 T7c-2b — [basic.indet]/2.3
        if (indeterminate_copyable(ti, to)) {
            out = indeterminate_value(to);
            return true;
        }
        indeterminate_use(std::string("its conversion to ")
                          + (to && to->kind == TypeKind::Int
                                 ? std::string("`") + ::target::spelling(to->int_.kind) + "`"
                                 : std::string("another type")));
    }
    if (!is_arith(to)) return false;
    const bool src_float = holds_float(v);
    const bool src_int = holds_int_or_bool(v);
    Value* const* src_ptr = std::get_if<Value*>(&v.payload);
    out = Value{};
    out.type = to;
    const GuestAddr* src_addr = std::get_if<GuestAddr>(&v.payload);
    if (to->kind == TypeKind::Bool) {           // [conv.bool]
        if (!src_float && !src_int && !src_ptr && !src_addr
            && !std::holds_alternative<Function*>(v.payload)
            && !std::holds_alternative<MemberPtr>(v.payload))
            return false;
        out.payload = to_bool(v);
        return true;
    }
    // The source integer IN ITS OWN SHAPE: the static type's when the
    // caller has one, else the value's; a value with neither reads
    // signed, which is its value under the representation invariant.
    IntShape src_shape;
    Wide src_w;
    if (src_int) {
        TypePtr st = peel_reference(from);
        if (!is_int_or_bool(st)) st = peel_reference(v.type);
        src_shape = int_shape(ti, st);
        if (src_shape.bits == 0) src_shape.sgn = true;
        src_w = wide_wrap(to_wide(v), src_shape.bits, src_shape.sgn);
    }
    if (to->kind == TypeKind::Float) {
        const FloatCarrier car = float_carrier_of(ti, to);
        if (car == FloatCarrier::None) {
            if (!src_float && !src_int) return false;
            refuse_float_format(ti, to, fail);
        }
        if (car == FloatCarrier::Soft) {
            const ::target::FloatFormat f = ti.float_format(to->float_.kind);
            if (src_int) {                      // [conv.fpint]/3
                out.payload = soft_from_wide(f, src_w, src_shape.sgn);
                return true;
            }
            if (src_float) {                    // [conv.double]
                out.payload = float_as_soft(v, f);
                return true;
            }
            return false;
        }
        const bool single = car == FloatCarrier::Single;
        if (src_int) {                          // [conv.fpint]/3
            if (single) out.payload = wide_to_float(src_w, src_shape.sgn);
            else        out.payload = wide_to_double(src_w, src_shape.sgn);
            return true;
        }
        if (src_float) {                        // [conv.double]
            if (single) out.payload = float_as_float(v);
            else        out.payload = float_as_double(v);
            return true;
        }
        return false;
    }
    // An integer destination.
    const IntShape dst = int_shape(ti, to);
    if (src_float) {                            // [conv.fpint]/1
        // The range is the destination KIND's ([conv.fpint]/1 converts
        // to the type; a bit-field then keeps its own low bits).
        const unsigned kind_bits = ti.int_rep(to->int_.kind).width_bits;
        const bool kind_sgn = ti.is_signed(to->int_.kind);
        Wide w;
        if (!float_trunc(v, kind_sgn, w)
            || wide_wrap(w, kind_bits, kind_sgn) != w) {
            fail(std::string("floating value ")
                 + text_format::general(float_as_double(v))
                 + " is out of the range of `"
                 + ::target::spelling(to->int_.kind)
                 + "` ([conv.fpint]/1: undefined behaviour"
                 + ub_in_constant(mode) + ")");
            return false;
        }
        out.payload = wide_wrap(w, dst.bits, dst.sgn);
        return true;
    }
    if (src_int) {                              // [conv.integral]
        out.payload = wide_wrap(src_w, dst.bits, dst.sgn);
        return true;
    }
    if (src_ptr) {
        // #724 — a pointer converted to an integer answers with its
        // ADDRESS (the host `Value*` cell until #2048 / T7 gives the
        // guest a target address space), so `(size_t)p == (size_t)q`
        // exactly when `p == q`.
        out.payload = wide_wrap(
            Wide::from_u64(static_cast<std::uint64_t>(
                reinterpret_cast<std::uintptr_t>(*src_ptr))),
            dst.bits, dst.sgn);
        return true;
    }
    if (src_addr) {
        // #2300 T7a — a pointer into guest memory IS its target address
        // (design §6): deterministic, and of the target's width.
        out.payload = wide_wrap(Wide::from_u64(src_addr->addr), dst.bits, dst.sgn);
        return true;
    }
    // Anything else (a function pointer — the executor answers its code
    // address before calling here —, an empty value) has no integer
    // reading; it converts to 0, as it always did.
    out.payload = Wide{};
    return true;
}

// #2300 T7c — a CHARACTER view of an object the executor still holds as
// host cells (a class that is not trivially copyable, T7c-2; a polymorphic
// one, T7d) has no bytes to show: the cell model stepped CELLS, so
// `((unsigned char*)&s)[i]` read the next member — or walked off the host
// buffer (#2064's class half, exit 139). Refused loudly instead. A class
// object in bytes (T7c-1) never reaches here: its pointer is an address.
void refuse_char_view_of_cell(const Value& carrier, const Value* p,
                              const FailFn& fail) {
    if (!p || !carrier.type || carrier.type->kind != TypeKind::Pointer) return;
    TypePtr pe = carrier.type->pointee;
    if (!pe || pe->kind != TypeKind::Int || pe->member_of) return;
    const ::target::IntKind k = pe->int_.kind;
    if (k != ::target::IntKind::Char && k != ::target::IntKind::SChar
        && k != ::target::IntKind::UChar && k != ::target::IntKind::Char8)
        return;
    if (!p->type || p->type->kind != TypeKind::Struct) return;
    fail("a character view of a class object the executor still holds as "
         "host cells (a class with no valid byte layout, which #2300 T7d-4 "
         "refuses where it is created) is not observable");
}

void check_ptr_bounds(const Value& carrier, Value* p, std::int64_t idx,
                      const char* what, const FailFn& fail) {
    refuse_char_view_of_cell(carrier, p, fail);   // #2300 T7c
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
    // #2300 T7d-1 review r4 — `p + 0` is `p`: it keeps the class the
    // anchor proves; any other step names another object.
    out.set_ptr_meta(meta.prov_base, meta.prov_count, meta.obj_root,
                     from.obj_off() + k * elem, k == 0 ? meta.obj_cls : nullptr);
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


namespace {

// ---- integer operations ---------------------------------------------------

// The promoted kind's shape of an integer operand typed `t` ([conv.prom],
// the ONE semantics rule through arith_conv.h).
// The promoted kind of an integer type ([conv.prom]). The hot case is
// answered here: a plain (undecorated) integer of conversion rank at
// least `int`'s is its own promotion — [conv.prom] promotes only the
// kinds ranked below `int`, a fact of the language on every target; the
// rest asks the ONE semantics rule.
std::optional<::target::IntKind> promoted_kind_of(
        const ::target::TargetInfo& ti, TypePtr t) {
    if (t && t->kind == TypeKind::Int && !t->int_.field_bits
        && !t->int_.has_enum_promotion) {
        switch (t->int_.kind) {
            case ::target::IntKind::Int: case ::target::IntKind::UInt:
            case ::target::IntKind::Long: case ::target::IntKind::ULong:
            case ::target::IntKind::LongLong: case ::target::IntKind::ULongLong:
            case ::target::IntKind::Int128: case ::target::IntKind::UInt128:
                return t->int_.kind;
            default:
                break;
        }
    }
    return promoted_int_kind_of(ti, t);
}

bool promoted_shape(const ::target::TargetInfo& ti, TypePtr t, IntShape& s,
                    ::target::IntKind& k) {
    const std::optional<::target::IntKind> pk = promoted_kind_of(ti, t);
    if (!pk) return false;
    k = *pk;
    s.bits = ti.int_rep(k).width_bits;
    s.sgn = ti.is_signed(k);
    return true;
}

// The shape an arithmetic RESULT of type `result_type` wraps to: its
// promoted kind's (an arithmetic result is never narrower than `int`;
// lowering may hand the operand type straight through). `fallback` when
// the result type is not an integer type.
IntShape result_shape(const ::target::TargetInfo& ti, TypePtr result_type,
                      IntShape fallback) {
    IntShape s;
    ::target::IntKind k;
    if (promoted_shape(ti, peel_reference(result_type), s, k)) return s;
    return fallback;
}

// Does `v` (a value of shape `s`, already wrapped to it) hold exactly
// the mathematical result `exact`? The overflow test of a constant
// evaluation: `exact` is computed where it cannot itself overflow.
bool fits_shape(Wide exact, IntShape s) {
    return wide_wrap(exact, s.bits, s.sgn) == exact;
}

[[noreturn]] void fail_overflow(const FailFn& fail, const char* what,
                                IntShape s) {
    fail(std::string("signed integer overflow in a constant expression: ")
         + what + " does not fit a " + std::to_string(s.bits)
         + "-bit signed integer ([expr.pre]/4, [expr.const]/5.8)");
    throw std::runtime_error("fail_overflow: fail returned");
}

// Signed overflow of `a op b` in shape `s` (s.sgn, a and b wrapped to s).
// For `s.bits <= 64` the 128-bit result is exact; the 128-bit kinds
// decide by the operands' signs (add / sub) or the unsigned product
// (mul).
bool signed_add_overflows(Wide a, Wide b, Wide r, IntShape s, bool sub) {
    if (s.bits < 128) return !fits_shape(r, s);
    const bool an = a.is_negative();
    const bool bn = sub ? !b.is_negative() : b.is_negative();
    if (sub && b == Wide::from_words(0, std::uint64_t{1} << 63))
        return !an;                       // a - INT128_MIN
    return an == bn && r.is_negative() != an;
}
bool signed_mul_overflows(Wide a, Wide b, Wide r, IntShape s) {
    if (s.bits <= 64) return !fits_shape(r, s);
    const bool neg = a.is_negative() != b.is_negative();
    const Wide ma = a.is_negative() ? wide_neg(a) : a;
    const Wide mb = b.is_negative() ? wide_neg(b) : b;
    if (ma.is_zero() || mb.is_zero()) return false;
    if (wide_bit_length(ma) + wide_bit_length(mb) > 129) return true;
    const Wide p = wide_mul(ma, mb);
    Wide q, rem;
    wide_udivmod(p, ma, q, rem);
    if (q != mb || !rem.is_zero()) return true;   // the magnitude wrapped
    const Wide lim = Wide::from_words(0, std::uint64_t{1} << 63);  // 2^127
    if (s.bits == 128) {
        if (neg) return wide_ult(lim, p);
        return !wide_ult(p, lim);
    }
    // 64 < bits < 128: the product's magnitude fits 128 bits; the exact
    // signed result is r when it fits the shape.
    (void)r;
    const Wide exact = neg ? wide_neg(p) : p;
    return !fits_shape(exact, s);
}

// An integer operand read in its STATIC type's shape (#2325): a value a
// lowering gap left in another kind is converted to the operand's type
// here, before the usual arithmetic conversions see it.
Wide operand_int(const ::target::TargetInfo& ti, const Value& v, TypePtr t) {
    const IntShape s = int_shape(ti, t);
    return wide_wrap(to_wide(v), s.bits, s.sgn);
}

// An integer operand: its value read in its own shape, and its promoted
// kind ([conv.prom]).
struct IntOperand {
    Wide v;
    ::target::IntKind promoted = ::target::IntKind::Int;
};

IntShape shape_of_kind(const ::target::TargetInfo& ti, ::target::IntKind k) {
    IntShape s;
    s.bits = ti.int_rep(k).width_bits;
    s.sgn = ti.is_signed(k);
    return s;
}

bool int_operand(const ::target::TargetInfo& ti, const Value& v,
                 TypePtr stat, IntOperand& out) {
    TypePtr t = peel_reference(stat);
    if (!is_int_or_bool(t)) t = peel_reference(v.type);
    if (is_int_or_bool(t)) {
        out.v = operand_int(ti, v, t);
        const std::optional<::target::IntKind> pk = promoted_kind_of(ti, t);
        if (!pk) return false;
        out.promoted = *pk;
        return true;
    }
    // An integer payload under an address type (pointer, function
    // pointer): the address as the target's `uintptr_t`.
    TypePtr at = peel_reference(stat);
    if (!at || at->kind != TypeKind::Pointer) at = peel_reference(v.type);
    if (holds_int_or_bool(v) && at && at->kind == TypeKind::Pointer) {
        const ::target::IntKind k = ti.uintptr_type;
        const IntShape s = shape_of_kind(ti, k);
        out.v = wide_wrap(to_wide(v), s.bits, s.sgn);
        out.promoted = semantics::promoted_int_kind(k, ti);
        return true;
    }
    return false;
}

// The 64-bit fast path of apply_bin_op's integer arm (see there); false
// when the shape is not one it handles (the general path then runs).
bool own_promotion_kind(::target::IntKind k) {
    switch (k) {
        case ::target::IntKind::Int: case ::target::IntKind::UInt:
        case ::target::IntKind::Long: case ::target::IntKind::ULong:
        case ::target::IntKind::LongLong: case ::target::IntKind::ULongLong:
            return true;
        default:
            return false;
    }
}
bool plain_int(TypePtr t) {
    return t && t->kind == TypeKind::Int && !t->int_.field_bits
           && !t->int_.has_enum_promotion && own_promotion_kind(t->int_.kind);
}
std::uint64_t wrap64(std::uint64_t x, unsigned bits, bool sgn) {
    if (bits >= 64) return x;
    const unsigned sh = 64 - bits;
    x <<= sh;
    return sgn ? static_cast<std::uint64_t>(static_cast<std::int64_t>(x) >> sh) : (x >> sh);
}
bool fast_int_bin_op(const ::target::TargetInfo& ti, BinOp op, const Value& l,
                     const Value& r, TypePtr lt_in, TypePtr rt_in,
                     TypePtr result_type, Value& out) {
    const TypePtr lt = peel_reference(lt_in);
    const TypePtr rt = peel_reference(rt_in);
    if (!plain_int(lt) || !plain_int(rt)) return false;
    const Wide* lw = std::get_if<Wide>(&l.payload);
    const Wide* rw = std::get_if<Wide>(&r.payload);
    if (!lw || !rw) return false;
    const ::target::IntKind lk = lt->int_.kind, rk = rt->int_.kind;
    const unsigned lbits = ti.int_rep(lk).width_bits, rbits = ti.int_rep(rk).width_bits;
    if (lbits == 0 || lbits > 64 || rbits == 0 || rbits > 64) return false;
    const bool lsgn = ti.is_signed(lk), rsgn = ti.is_signed(rk);
    const std::uint64_t a0 = wrap64(lw->lo, lbits, lsgn);
    const std::uint64_t b0 = wrap64(rw->lo, rbits, rsgn);
    const bool shift = op == BinOp::BitShl || op == BinOp::BitShr;
    const ::target::IntKind ck = shift ? lk
        : (lk == rk ? lk : semantics::usual_arithmetic_int_kind(lk, rk, ti));
    const bool cmp = op == BinOp::Lt || op == BinOp::Le || op == BinOp::Gt
                     || op == BinOp::Ge || op == BinOp::Eq || op == BinOp::Ne;
    const TypePtr res = peel_reference(result_type);
    if (res) {
        if (cmp) {
            if (res->kind != TypeKind::Bool) return false;
        } else if (res->kind != TypeKind::Int || res->int_.kind != ck || res->int_.field_bits) {
            return false;
        }
    }
    const unsigned bits = ti.int_rep(ck).width_bits;
    if (bits == 0 || bits > 64) return false;
    const bool sgn = ti.is_signed(ck);
    auto put = [&](std::uint64_t x) {
        const std::uint64_t w = wrap64(x, bits, sgn);
        out.payload = sgn ? Wide::from_i64(static_cast<std::int64_t>(w)) : Wide::from_u64(w);
    };
    if (shift) {
        // the count read in its own kind; out of range: the general
        // path's diagnostic
        if ((rsgn && static_cast<std::int64_t>(b0) < 0) || b0 >= lbits) return false;
        const unsigned n = static_cast<unsigned>(b0);
        if (op == BinOp::BitShl) put(a0 << n);
        else put(lsgn ? static_cast<std::uint64_t>(static_cast<std::int64_t>(a0) >> n) : (a0 >> n));
        return true;
    }
    const std::uint64_t a = wrap64(a0, bits, sgn), b = wrap64(b0, bits, sgn);
    const bool lt_ab = sgn ? static_cast<std::int64_t>(a) < static_cast<std::int64_t>(b) : a < b;
    const bool lt_ba = sgn ? static_cast<std::int64_t>(b) < static_cast<std::int64_t>(a) : b < a;
    switch (op) {
        case BinOp::Add: put(a + b); return true;
        case BinOp::Sub: put(a - b); return true;
        case BinOp::Mul: put(a * b); return true;
        case BinOp::BitAnd: put(a & b); return true;
        case BinOp::BitOr: put(a | b); return true;
        case BinOp::BitXor: put(a ^ b); return true;
        case BinOp::Lt: out.payload = lt_ab; return true;
        case BinOp::Le: out.payload = !lt_ba; return true;
        case BinOp::Gt: out.payload = lt_ba; return true;
        case BinOp::Ge: out.payload = !lt_ab; return true;
        case BinOp::Eq: out.payload = (a == b); return true;
        case BinOp::Ne: out.payload = (a != b); return true;
        default: return false;   // division: the general path
    }
}

std::string type_text(TypePtr t) {
    if (!t) return "no type";
    std::ostringstream os;
    dump_type(os, *t);
    return os.str();
}

// ---- floating operations -------------------------------------------------

// A floating operand converted to `fmt` (the common format), from its
// value: an integer operand in its static type's shape ([conv.fpint]/3,
// #2293), a floating one exactly widened / rounded once.
double operand_as_double(const ::target::TargetInfo& ti, const Value& v,
                         TypePtr t) {
    if (holds_int_or_bool(v)) {
        const IntShape s = int_shape(ti, t);
        const bool sgn = s.bits == 0 ? true : s.sgn;
        return wide_to_double(wide_wrap(to_wide(v), s.bits, sgn), sgn);
    }
    return float_as_double(v);
}
float operand_as_float(const ::target::TargetInfo& ti, const Value& v,
                       TypePtr t) {
    if (holds_int_or_bool(v)) {
        const IntShape s = int_shape(ti, t);
        const bool sgn = s.bits == 0 ? true : s.sgn;
        return wide_to_float(wide_wrap(to_wide(v), s.bits, sgn), sgn);
    }
    return float_as_float(v);
}
SoftFloat operand_as_soft(const ::target::TargetInfo& ti, const Value& v,
                          TypePtr t, ::target::FloatFormat f) {
    if (holds_int_or_bool(v)) {
        const IntShape s = int_shape(ti, t);
        const bool sgn = s.bits == 0 ? true : s.sgn;
        return soft_from_wide(f, wide_wrap(to_wide(v), s.bits, sgn), sgn);
    }
    return float_as_soft(v, f);
}

// The format a binary floating operation is EVALUATED in: the common
// type's ([expr.arith.conv]/1.3-1.4, the ONE semantics rule, from the
// operands' static types), widened by the target's FLT_EVAL_METHOD
// ([expr.pre]/6, C 5.2.4.2.2/9: 1 evaluates `float` operations in
// `double`, 2 evaluates `float` and `double` operations in `long
// double` — i386's x87). The value then has that format until a binding
// point or a cast rounds it to its type. Without a static floating type
// the payloads' formats decide (a `double` payload over a `float`).
// False with `refuse_k` set when that format has no implementation.
bool eval_float_format(const ::target::TargetInfo& ti, TypePtr lt,
                       TypePtr rt, const Value& l, const Value& r,
                       ::target::FloatFormat& fmt,
                       ::target::FloatKind& refuse_k) {
    const bool lf = lt && lt->kind == TypeKind::Float;
    const bool rf = rt && rt->kind == TypeKind::Float;
    std::optional<::target::FloatKind> k;
    if (lf && rf) {
        k = semantics::usual_arithmetic_float_kind(lt->float_.kind,
                                                   rt->float_.kind, ti);
    } else if (lf && holds_float(l)) {
        k = lt->float_.kind;
    } else if (rf && holds_float(r)) {
        k = rt->float_.kind;
    }
    if (!k) {
        ::target::FloatFormat a = ::target::FloatFormat::IEEESingle;
        ::target::FloatFormat b = ::target::FloatFormat::IEEESingle;
        const bool ha = float_payload_format(l, a);
        const bool hb = float_payload_format(r, b);
        if (ha && float_carrier(a) == FloatCarrier::Soft) { fmt = a; return true; }
        if (hb && float_carrier(b) == FloatCarrier::Soft) { fmt = b; return true; }
        fmt = (ha && a == ::target::FloatFormat::IEEEDouble)
                      || (hb && b == ::target::FloatFormat::IEEEDouble)
                  ? ::target::FloatFormat::IEEEDouble
                  : ::target::FloatFormat::IEEESingle;
        return true;
    }
    ::target::FloatKind ek = *k;
    if (ti.flt_eval_method == 1 && ek == ::target::FloatKind::Float)
        ek = ::target::FloatKind::Double;
    if (ti.flt_eval_method == 2
        && (ek == ::target::FloatKind::Float
            || ek == ::target::FloatKind::Double))
        ek = ::target::FloatKind::LongDouble;
    fmt = ti.float_format(ek);
    if (float_carrier(fmt) == FloatCarrier::None) {
        refuse_k = ek;
        return false;
    }
    return true;
}

// One floating operation in the host type of the format (`F` = float for
// IEEESingle, double for IEEEDouble): every result is rounded to the
// format by the host's own arithmetic, with no excess precision.
template <typename F>
bool float_bin_op(BinOp op, F a, F b, Value& out, const FailFn& fail,
                  EvalMode mode) {
    switch (op) {
        case BinOp::Add: out.payload = static_cast<F>(a + b); return true;
        case BinOp::Sub: out.payload = static_cast<F>(a - b); return true;
        case BinOp::Mul: out.payload = static_cast<F>(a * b); return true;
        case BinOp::Div:
            // IEC 60559 division yields infinity / NaN at runtime;
            // a core constant expression still rejects division by zero.
            if (mode.constant && b == F(0)) {
                fail("division by zero" + ub_in_constant(mode));
                return true;
            }
            out.payload = static_cast<F>(a / b); return true;
        case BinOp::Lt: out.payload = (a <  b); return true;
        case BinOp::Le: out.payload = (a <= b); return true;
        case BinOp::Gt: out.payload = (a >  b); return true;
        case BinOp::Ge: out.payload = (a >= b); return true;
        case BinOp::Eq: out.payload = (a == b); return true;
        case BinOp::Ne: out.payload = (a != b); return true;
        default: return false;
    }
}

// The same operations in a soft format (ir/softfloat.h).
bool soft_bin_op(BinOp op, ::target::FloatFormat f, const SoftFloat& a,
                 const SoftFloat& b, Value& out, const FailFn& fail,
                 EvalMode mode) {
    switch (op) {
        case BinOp::Add: out.payload = soft_add(f, a, b, false); return true;
        case BinOp::Sub: out.payload = soft_add(f, a, b, true); return true;
        case BinOp::Mul: out.payload = soft_mul(f, a, b); return true;
        case BinOp::Div:
            if (mode.constant && soft_is_zero(b)) {
                fail("division by zero" + ub_in_constant(mode));
                return true;
            }
            out.payload = soft_div(f, a, b); return true;
        default: break;
    }
    const int c = soft_compare(a, b);   // 2: unordered
    switch (op) {
        case BinOp::Lt: out.payload = c == -1; return true;
        case BinOp::Le: out.payload = c == -1 || c == 0; return true;
        case BinOp::Gt: out.payload = c == 1; return true;
        case BinOp::Ge: out.payload = c == 1 || c == 0; return true;
        case BinOp::Eq: out.payload = c == 0; return true;
        case BinOp::Ne: out.payload = c != 0; return true;
        default: return false;
    }
}

}  // namespace

Value apply_bin_op(const ::target::Target& tg, BinOp op, const Value& l,
                   const Value& r, TypePtr lt_in, TypePtr rt_in,
                   TypePtr result_type, EvalMode mode, const FailFn& fail) {
    if (l.is_indeterminate() || r.is_indeterminate())   // #2300 T7c-2b
        indeterminate_use(std::string("an operand of `") + bin_op_text(op) + "`");
    const ::target::TargetInfo& ti = tg.info;
    // #2300 T7c-2a — member-pointer equality ([expr.eq]/4): two null ones
    // are equal; otherwise equal iff they designate the same member (a
    // data member's offset; a member function and its `this` adjustment —
    // the executor's operands are of the composite type already, the
    // lowering converted them). The other operand of a mixed pair is the
    // null pointer constant.
    {
        auto* lm = std::get_if<MemberPtr>(&l.payload);
        auto* rm = std::get_if<MemberPtr>(&r.payload);
        if ((lm || rm) && (op == BinOp::Eq || op == BinOp::Ne)) {
            auto null_constant = [](const Value& v) {
                if (std::holds_alternative<std::monostate>(v.payload)) return true;
                auto* p = std::get_if<Value*>(&v.payload);
                return p && !*p;
            };
            if ((!lm && !null_constant(l)) || (!rm && !null_constant(r)))
                fail("internal: a member pointer compared with a value that is "
                     "neither a member pointer nor the null pointer constant "
                     "(#2300 T7c-2a)");
            const MemberPtr L = lm ? *lm : MemberPtr{};
            const MemberPtr R = rm ? *rm : MemberPtr{};
            const bool eq = (L.is_null() && R.is_null()) || L == R;
            Value out; out.type = result_type;
            out.payload = (op == BinOp::Eq) ? eq : !eq;
            return out;
        }
    }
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
            if (lp && rp) {
                // The difference is a `ptrdiff_t` ([expr.add]/5), the
                // result type lowering stamped.
                const Wide d = Wide::from_i64(ptr_diff(tg, l, r));
                if (result_type && result_type->kind == TypeKind::Int)
                    return make_int_value(ti, result_type, d);
                out.payload = d; return out;
            }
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
    // The operands' static types (#2325): the operand NODES' types, the
    // values' own only where the caller had no node.
    const TypePtr lt = operand_type(lt_in, l);
    const TypePtr rt = operand_type(rt_in, r);
    // Floating-point path: an operand of floating type (or a floating
    // payload a static type does not cover) puts the operation in the
    // common floating format.
    const bool l_fp = holds_float(l) || (lt && lt->kind == TypeKind::Float);
    const bool r_fp = holds_float(r) || (rt && rt->kind == TypeKind::Float);
    if (l_fp || r_fp) {
        ::target::FloatFormat fmt = ::target::FloatFormat::IEEEDouble;
        ::target::FloatKind refuse_k = ::target::FloatKind::Float;
        if (!eval_float_format(ti, lt, rt, l, r, fmt, refuse_k))
            refuse_float_kind(ti, refuse_k, fail);
        bool done;
        if (float_carrier(fmt) == FloatCarrier::Soft) {
            done = soft_bin_op(op, fmt, operand_as_soft(ti, l, lt, fmt),
                               operand_as_soft(ti, r, rt, fmt), out, fail,
                               mode);
        } else if (float_carrier(fmt) == FloatCarrier::Single) {
            done = float_bin_op<float>(op, operand_as_float(ti, l, lt),
                                       operand_as_float(ti, r, rt), out,
                                       fail, mode);
        } else {
            done = float_bin_op<double>(op, operand_as_double(ti, l, lt),
                                        operand_as_double(ti, r, rt), out,
                                        fail, mode);
        }
        if (!done) fail("unhandled binary op on floating-point");
        return out;
    }
    // Integer path. Every operand reads in its OWN integer kind — the
    // static type's, the value's where the caller had no node, the
    // target's `uintptr_t` for an address an integer payload carries
    // (a null pointer constant lowered as `0`); a bare carrier has no
    // width (decision 7) and is refused.
    // Fast path (T5 review round 3, N3): both operands of plain integer
    // kinds of rank >= int (each its own promotion) and at most 64 bits,
    // at run time, the result typed the operation's kind (the common
    // kind; the promoted left one for a shift) or `bool` for a
    // comparison. The general path below answers these identically —
    // each operand read in its own shape, converted to the common kind —
    // on the low 64 bits, without the per-operand kind lookups.
    if (!mode.constant && fast_int_bin_op(ti, op, l, r, lt_in, rt_in, result_type, out))
        return out;
    IntOperand lo, ro;
    if (!int_operand(ti, l, lt_in, lo) || !int_operand(ti, r, rt_in, ro)) {
        fail("integer operation on an operand with no integer type (left "
             + type_text(lt_in) + " holding " + type_text(l.type)
             + ", right " + type_text(rt_in) + " holding "
             + type_text(r.type) + ")");
        return out;
    }
    const Wide li = lo.v;
    const Wide ri = ro.v;
    // [expr.shift]: both operands are promoted, separately; the result
    // has the type of the PROMOTED LEFT operand, so its width and
    // signedness — never the right operand's, never a common type's —
    // decide the shift (`(unsigned char)3 << 30` is -1073741824). A
    // count that is negative or not below that width is undefined: a
    // constant evaluation refuses it, and so does a run (no wrapped
    // answer is "the" answer — x86 masks the count, other machines do
    // not).
    if (op == BinOp::BitShl || op == BinOp::BitShr) {
        const IntShape ls = shape_of_kind(ti, lo.promoted);
        const IntShape rs = shape_of_kind(ti, ro.promoted);
        const Wide lv = wide_wrap(li, ls.bits, ls.sgn);
        const Wide cnt = wide_wrap(ri, rs.bits, rs.sgn);
        if ((rs.sgn && cnt.is_negative())
            || !wide_ult(cnt, Wide::from_u64(ls.bits))) {
            fail(std::string("shift count ")
                 + wide_to_string(cnt, rs.sgn)
                 + " is out of range for a " + std::to_string(ls.bits)
                 + "-bit operand ([expr.shift]/1: undefined behaviour"
                 + ub_in_constant(mode) + ")");
            return out;
        }
        const unsigned n = static_cast<unsigned>(cnt.lo);
        Wide raw;
        if (op == BinOp::BitShl) {
            // C++20 [expr.shift]/2: the unique value congruent to
            // E1 * 2^E2 modulo 2^N — never undefined for a negative E1.
            raw = wide_shl(lv, n);
        } else {
            // /3: floor(E1 / 2^E2) — arithmetic for a signed E1.
            raw = ls.sgn ? wide_ashr(lv, n) : wide_lshr(lv, n);
        }
        const IntShape res = result_shape(ti, result_type, ls);
        out.payload = wide_wrap(raw, res.bits, res.sgn);
        return out;
    }
    // Usual arithmetic conversions: convert BOTH operands to their common
    // type, then let that type decide signed vs. unsigned (#245).
    // [expr.arith.conv]/1.5.1: two operands of one type need no rule.
    const ::target::IntKind ck =
        lo.promoted == ro.promoted
            ? lo.promoted
            : semantics::usual_arithmetic_int_kind(lo.promoted, ro.promoted, ti);
    const IntShape cs = shape_of_kind(ti, ck);
    const Wide lc = wide_wrap(li, cs.bits, cs.sgn);
    const Wide rc = wide_wrap(ri, cs.bits, cs.sgn);
    const IntShape res = result_shape(ti, result_type, cs);
    // A constant evaluation refuses signed overflow (#2319); the result
    // shape is the operation's type, so overflow is judged in it.
    const bool check = mode.constant && res.sgn;
    auto wrap_res = [&](Wide raw) { return wide_wrap(raw, res.bits, res.sgn); };
    switch (op) {
        case BinOp::Add: {
            const Wide raw = wide_add(lc, rc);
            if (check && signed_add_overflows(lc, rc, raw, res, false))
                fail_overflow(fail, "the sum", res);
            out.payload = wrap_res(raw); return out;
        }
        case BinOp::Sub: {
            const Wide raw = wide_sub(lc, rc);
            if (check && signed_add_overflows(lc, rc, raw, res, true))
                fail_overflow(fail, "the difference", res);
            out.payload = wrap_res(raw); return out;
        }
        case BinOp::Mul: {
            const Wide raw = wide_mul(lc, rc);
            if (check && signed_mul_overflows(lc, rc, raw, res))
                fail_overflow(fail, "the product", res);
            out.payload = wrap_res(raw); return out;
        }
        case BinOp::Div:
        case BinOp::Mod: {
            if (rc.is_zero()) {
                fail(std::string(op == BinOp::Div ? "division by zero"
                                                  : "modulo by zero")
                     + ub_in_constant(mode));
                return out;
            }
            Wide q, rem;
            if (cs.sgn) wide_sdivmod(lc, rc, q, rem);
            else        wide_udivmod(lc, rc, q, rem);
            // [expr.mul]/4: when the quotient is not representable (the
            // most negative value divided by -1) both `/` and `%` are
            // undefined.
            if (check && cs.sgn && !fits_shape(q, cs))
                fail_overflow(fail, "the quotient", cs);
            out.payload = wrap_res(op == BinOp::Div ? q : rem);
            return out;
        }
        case BinOp::Lt: out.payload = wide_lt(lc, rc, cs.sgn); return out;
        case BinOp::Le: out.payload = !wide_lt(rc, lc, cs.sgn); return out;
        case BinOp::Gt: out.payload = wide_lt(rc, lc, cs.sgn); return out;
        case BinOp::Ge: out.payload = !wide_lt(lc, rc, cs.sgn); return out;
        // Equality obeys the same conversions: `int(-1) == 4294967295u` is
        // true, because -1 converts to the unsigned common type.
        case BinOp::Eq: out.payload = (lc == rc); return out;
        case BinOp::Ne: out.payload = (lc != rc); return out;
        case BinOp::BitAnd: out.payload = wrap_res(wide_and(lc, rc)); return out;
        case BinOp::BitOr:  out.payload = wrap_res(wide_or(lc, rc)); return out;
        case BinOp::BitXor: out.payload = wrap_res(wide_xor(lc, rc)); return out;
        default: fail("unhandled binary op"); return out;
    }
}

Value apply_unary_op(const ::target::TargetInfo& ti, UnOp op,
                     const Value& operand, TypePtr result_type,
                     EvalMode mode, const FailFn& fail) {
    if (operand.is_indeterminate())   // #2300 T7c-2b
        indeterminate_use("the operand of a unary operator");
    Value v; v.type = result_type;
    switch (op) {
        case UnOp::Neg: {
            const TypePtr rt = peel_reference(result_type);
            // A soft payload is negated in its own format — exact, and
            // it keeps any excess precision an evaluation method left
            // in a `double` (#2300 T5).
            if (auto* x = std::get_if<SoftFloat>(&operand.payload)) {
                v.payload = soft_neg(*x);
                return v;
            }
            if (holds_float(operand) || (rt && rt->kind == TypeKind::Float)) {
                // Negation in the operand's (promoted = result) format:
                // exact in every format, so only the format's own
                // representation matters.
                if (rt && rt->kind == TypeKind::Float) {
                    const FloatCarrier car = float_carrier_of(ti, rt);
                    if (car == FloatCarrier::Single) {
                        v.payload = -operand_as_float(ti, operand, nullptr);
                        return v;
                    }
                    if (car == FloatCarrier::Soft) {
                        v.payload = soft_neg(operand_as_soft(
                            ti, operand, nullptr,
                            ti.float_format(rt->float_.kind)));
                        return v;
                    }
                    if (car == FloatCarrier::None)
                        refuse_float_format(ti, rt, fail);
                    v.payload = -operand_as_double(ti, operand, nullptr);
                    return v;
                }
                if (auto* f = std::get_if<float>(&operand.payload)) {
                    v.payload = -*f; return v;
                }
                if (auto* x = std::get_if<SoftFloat>(&operand.payload)) {
                    v.payload = soft_neg(*x); return v;
                }
                v.payload = -float_as_double(operand);
                return v;
            }
            IntShape s;
            ::target::IntKind k;
            if (!promoted_shape(ti, rt, s, k)
                && !promoted_shape(ti, peel_reference(operand.type), s, k)) {
                fail("negation of an operand with no integer type");
                return v;
            }
            const Wide a = wide_wrap(to_wide(operand), s.bits, s.sgn);
            const Wide raw = wide_neg(a);
            // -INT_MIN overflows (#2319); a 128-bit kind's exact negation
            // overflows only at its most negative value, the one fixed
            // point of the negation.
            if (mode.constant && s.sgn
                && (s.bits < 128 ? !fits_shape(raw, s)
                                 : (!a.is_zero() && raw == a)))
                fail_overflow(fail, "the negation", s);
            // Computed in the 128-bit carrier and normalised to the
            // promoted result type, so -1u is UINT_MAX, never a negative
            // value that a wider consumer would read as such.
            v.payload = wide_wrap(raw, s.bits, s.sgn);
            return v;
        }
        case UnOp::BitNot: {
            IntShape s;
            ::target::IntKind k;
            if (!promoted_shape(ti, peel_reference(result_type), s, k)
                && !promoted_shape(ti, peel_reference(operand.type), s, k)) {
                fail("`~` of an operand with no integer type");
                return v;
            }
            v.payload = wide_wrap(wide_not(to_wide(operand)), s.bits, s.sgn);
            return v;
        }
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
    if (auto* i = std::get_if<Wide>(&args[0].payload)) {
        id = i->low_i64(); have_id = true;
    } else if (auto* vl = get_list_if(&args[0].payload)) {
        if (!vl->empty())
            if (auto* i2 = std::get_if<Wide>(&(*vl)[0].payload)) {
                id = i2->low_i64(); have_id = true;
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
        Value r; r.payload = Wide::from_i64(v); r.type = fn.return_type;
        return r;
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
