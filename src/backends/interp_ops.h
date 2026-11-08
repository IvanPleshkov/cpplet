#pragma once

// Backend-agnostic leaf operations over `ir::Value`. Used by the one
// interpreter (`cps_interp`) that drives both compile-time constexpr and
// runtime `--execute` (plan/concurrency.md — the unified-interpreter
// property). Each helper is a pure value-on-value compute that the CEK
// trampoline calls once its inputs are settled.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ir/ir.h"

class SymbolTable;

namespace ir {

// `fail` must be [[noreturn]] (it throws). Callers wrap their own
// diagnostic-emitting throw.
using FailFn = std::function<void(const std::string&)>;

// ---- scalar register values (#2300 T5, design §6) -------------------------
//
// An integer is a `Wide` (ir/wide.h) under its representation invariant;
// a floating value is `{FloatFormat, bits}`, the format spelled by the
// payload alternative (`float` = IEEESingle, `double` = IEEEDouble). The
// width and signedness of every integer operation, and the format of
// every floating one, come from the IR TYPE the operation is typed with —
// the operand nodes' static types, the node's result type, a Convert's
// destination — never from the host and never from a value's incidental
// runtime `Value::type` while a static type is at hand (#2325).

// ---- #2300 T7c-2b — the indeterminate register value ([basic.indet]/2) ----
// Reading an indeterminate value is undefined except for the narrow
// character exceptions: a glvalue of an UNSIGNED ORDINARY CHARACTER type
// (`unsigned char`, and `char` where the target's `char` is unsigned) or of
// `std::byte` — which is its underlying `unsigned char` in the IR — may be
// read and copied: the register is then indeterminate
// (`Value::is_indeterminate()`, a zero payload nobody may read), and it may
// only initialise or be assigned to an object of such a type (whose bytes
// become uninitialised again), be an arm of `?:`, the right operand of `,`,
// be converted to such a type, or be discarded. Every other use of it —
// the readings below, every arithmetic / comparison / conversion, a store
// into an object of another type — traps.
bool indeterminate_copyable(const ::target::TargetInfo& ti, TypePtr t);
// The register of an indeterminate value of type `t`.
Value indeterminate_value(TypePtr t);
// Trap a use of an indeterminate register: `what` names the use. The
// executor installs its diagnostic (`set_indeterminate_use_handler`: its
// message gets the source location and the frame stack); before that a
// bare `std::runtime_error` is thrown.
[[noreturn]] void indeterminate_use(const std::string& what);
void set_indeterminate_use_handler(const FailFn* h);

// Each of these READS the register, so an indeterminate one traps.
bool to_bool(const Value& v);
// A HOST-side integer reading (an index, a count, a handle): the low 64
// bits of an integer, `bool` as 0 / 1, a floating value truncated when it
// fits (0 otherwise). Never the value of a guest integer operation —
// those read `to_wide` and wrap at their kind.
std::int64_t to_int(const Value& v);
// The integer reading of an integer or `bool` payload (a floating one
// truncated when it fits 128 bits, else 0).
Wide to_wide(const Value& v);

// The value shape of an integer (or `bool`) IR type on the target: its
// value bits (`int_value_bits` — a bit-field's own width) and signedness.
// `bits == 0` for a type that is not an integer.
struct IntShape {
    unsigned bits = 0;
    bool sgn = false;
};
IntShape int_shape(const ::target::TargetInfo& ti, TypePtr t);

// A Value of integer type `t` holding `v` wrapped to `t`'s shape (the
// representation invariant's one producer). `t` must be an Int type.
Value make_int_value(const ::target::TargetInfo& ti, TypePtr t, Wide v);

// The carrier that implements a floating FORMAT exactly: IEEESingle is
// the host `float`, IEEEDouble the host `double`, the soft formats the
// integer engine of ir/softfloat.h; `None` is a format
// the executor refuses loudly. Every floating operation asks this ONE
// function, so the formats an implementation covers are decided here.
// `Soft`: the soft engine of ir/softfloat.h (x87 double-extended,
// binary16, bfloat16), a `SoftFloat` payload.
enum class FloatCarrier : std::uint8_t { None, Single, Double, Soft };
FloatCarrier float_carrier(::target::FloatFormat f);
FloatCarrier float_carrier_of(const ::target::TargetInfo& ti, TypePtr t);

// Is the payload a floating value, and of which format?
bool float_payload_format(const Value& v, ::target::FloatFormat& fmt);

// The loud refusal of a floating format the executor does not implement
// (decision 5: never a silent substitution). `fail` throws.
[[noreturn]] void refuse_float_format(const ::target::TargetInfo& ti,
                                      TypePtr t, const FailFn& fail);
[[noreturn]] void refuse_float_kind(const ::target::TargetInfo& ti,
                                    ::target::FloatKind k,
                                    const FailFn& fail);

// A Value of floating type `t` holding `d` rounded ONCE to `t`'s format
// (exact when `d` is already representable in it). Refuses a format with
// no implementation.
Value make_float_value(const ::target::TargetInfo& ti, TypePtr t, double d,
                       const FailFn& fail);

// The soft-format view of a floating payload, and back (#2300 T5 review
// B1 — the <cmath> and text intrinsics compute in the operand's own
// format through ir/softmath.h on every carrier): `x` in format `f`
// (exact when `f` is at least as wide, else rounded once), and a Value of
// floating type `t` holding `x` rounded once to `t`'s format.
SoftFloat float_value_as_soft(const Value& v, ::target::FloatFormat f);
Value make_float_from_soft(const ::target::TargetInfo& ti, TypePtr t,
                           const SoftFloat& x, const FailFn& fail);

// How strict an evaluation is about undefined behaviour that has an
// obvious wrapped answer: a CONSTANT evaluation ([expr.const]/5.8) must
// refuse signed overflow and an out-of-range shift (#2319); a run time
// one wraps signed overflow as two's complement (the interpreter's
// documented convention) and traps an out-of-range shift. Every
// undefined operation the executor traps (division by zero, a float ->
// int conversion out of range, an out-of-range shift, signed overflow)
// says "undefined behaviour in a constant expression" under a constant
// evaluation, which evaluate_static_asserts reports as a non-constant
// condition (#2319, T5 review N9).
struct EvalMode {
    bool constant = false;
};

// The standard conversions between arithmetic types ([conv.integral],
// [conv.bool], [conv.fpint], [conv.double]) of scalar value `v` to the
// arithmetic type `to` (Int, Bool or Float). `from` is the static type
// of the source expression (null: the value's own type); an integer
// source is read in ITS shape, so the source's signedness decides an
// int -> float conversion (#2293). A floating value whose truncation
// does not fit `to` is undefined behaviour ([conv.fpint]/1) and `fail`s
// — the interpreter's convention for an operation with no defined result
// (division by zero, an out-of-bounds pointer). Returns false when `v`
// carries no arithmetic payload (the caller keeps it as is).
bool convert_scalar(const ::target::TargetInfo& ti, const Value& v,
                    TypePtr from, TypePtr to, Value& out,
                    const FailFn& fail, EvalMode mode = EvalMode{});

// Pure binary-op compute over two already-evaluated operands. Handles
// the function-pointer equality shape, data-pointer arithmetic /
// comparison, the floating-point path, and the integer path (with
// signed/unsigned-aware division / comparison / shifts). `result_type`
// is stamped onto the produced Value. `lt` / `rt` are the operand
// NODES' static types (null: fall back to the value's own type); they
// decide the usual arithmetic conversions and a shift's promoted left
// operand, `result_type` the width the result wraps to (#2325).
// `tg`: the module's target — a pointer step is `sizeof` of the pointee,
// which for a class is the target C++ ABI's layout (#2300 T4).
Value apply_bin_op(const ::target::Target& tg, BinOp op, const Value& l,
                   const Value& r, TypePtr lt, TypePtr rt,
                   TypePtr result_type, EvalMode mode, const FailFn& fail);

// Issue #452 — reject a guest pointer computation that would leave the
// block the pointer came from ([expr.add]/4). `carrier` is the pointer
// VALUE (it holds the provenance, see `Value::prov_base()`), `p` its
// current cell and `idx` the element offset about to be applied.
//
// Three deliberately permissive gaps, so a legal program can never
// trap: a carrier with no provenance is not checked at all; a pointer
// that has been mangled outside its own block (by a cast, say) is not
// checked either, since the offset would be meaningless; and
// one-past-the-end is accepted, because `&p[n]` / `p + n` are
// well-formed and the place formed by a Subscript may only ever be
// address-taken.
void check_ptr_bounds(const Value& carrier, Value* p, std::int64_t idx,
                      const char* what, const FailFn& fail);

// Issue #645 — byte size of what a pointer/reference type points at,
// -1 when `t` isn't one or the pointee has no computable layout
// (`void*`, an incomplete class). The step size for shifting a
// pointer's `Value::obj_off()` anchor.
std::int64_t ptr_elem_bytes(const ::target::Target& tg, TypePtr t);

// Pure unary-op compute for the VALUE-operand operators (`-`, `!`, `~`,
// unary `+`). Place-based unary ops (`++`/`--`/`&`/`*`) stay in each
// backend's lvalue path since they need slot access. `result_type` (the
// promoted operand type lowering stamped) is the shape the result wraps
// to and the format a floating negation is computed in.
Value apply_unary_op(const ::target::TargetInfo& ti, UnOp op,
                     const Value& operand, TypePtr result_type,
                     EvalMode mode, const FailFn& fail);

// C14 / P2741 — runtime dispatch for `std::meta` consteval predicates
// when the AST fold path couldn't reduce the call (info stored in a
// variable / returned from a function survives as a bodyless `Call`).
// Returns true + fills `out` when handled; false to fall through to the
// caller's "no body" error.
// #2300 T7c — trap a `char*` / `unsigned char*` view of a class object
// still held as host cells (it has no bytes to show before T7c-2 / T7d).
void refuse_char_view_of_cell(const Value& carrier, const Value* p,
                              const FailFn& fail);

bool try_dispatch_meta(const Function& fn, const std::vector<Value>& args,
                       const ::SymbolTable& symbols, Value& out);

}  // namespace ir
