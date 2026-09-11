// require_typed.h — the ONE place that decides "this operand has no
// usable type, and why", and the ONE three-valued answer to "is this
// operand a class?".  Step C1 of the consolidation wave
// (docs/design/consolidation-wave.md §2C, inventory and migration in
// docs/design/consolidation/untyped.md).
//
// Two things live here because they are two halves of the same
// decision:
//
//   `type_unusable` / `untyped_reason` / `require_typed` — the funnel
//   #1023 introduced inside lower_byval.cpp's anonymous namespace and
//   #1000/#1004/#1044 then needed at three different consumers. A
//   consumer's migration is now two lines: ask, and return what comes
//   back.
//
//   `class_of_operand` — the replacement for `Lowerer::class_of`. A
//   `Class*` return cannot say "I do not know", so every caller of the
//   old member folded "unknown" into "not a class"; that fold IS the
//   debt this wave is paying off, and it cannot even be counted while
//   it is invisible. `ClassAnswer::Unknown` makes it a value, so C5
//   can flip the 51 class-deciding consumers ONE AT A TIME instead of
//   in one unreviewable commit.
//
// C1 itself changes NO behaviour: every caller maps `Unknown` back to
// the old answer explicitly, at the call site, where the next step can
// see it.
#pragma once

#include <string>
#include <string_view>

#include "ir/ir.h"

struct Node;

namespace ir {
namespace detail {

class Lowerer;

// Where an operand sits in its consumer. Shared by the
// `CPPLET_DBG_UNTYPED` census (`verify_typed_operands`, which walks
// the finished IR and attributes each untyped operand to a position)
// and by `require_typed` (which is called at the moment of lowering).
// ONE enum on purpose: the census's row names and the funnel's
// positions have to be the same vocabulary, or a "non-exempt = 0"
// claim in C6 would be about a different set than the one the funnels
// guard.
enum class TypePos {
    // Census positions — read off the lowered tree.
    CallArg, MemberBase, SubscriptBase, BinaryOperand, AssignOperand,
    ReturnValue, InitValue, UnaryOperand, ConvertOperand, Condition,
    ValueRead, DiscardedValue,
    // Funnel positions — asked at lowering time, before a node exists.
    ByValueParam, AggregateElement, ConditionalArm, ThrowOperand,
    Count
};

const char* pos_name(TypePos p);

// "This operand cannot be classified at all." Only a MISSING type
// qualifies: a KNOWN type that is simply not the class wanted is the
// "conversion declined" row of lower_byval.cpp and keeps its own
// behaviour. A reference is peeled first — `(Reference ?)`, the
// half-type C2 will stop minting, is exactly the shape that reaches
// these funnels from an unresolved `auto&`.
bool type_unusable(const IrNode& operand);

// The reason text of the Placeholder such an operand becomes. Kept
// byte-identical to #1023's original spelling: `tree_ir` goldens and
// `tools/placeholder-census.sh` both cluster on this string.
std::string untyped_reason(std::string_view what, const Class* cls,
                           const Node& src);

// The whole consumer-side migration: null means "the operand is
// usable, carry on"; non-null is the Placeholder to return in place of
// the value. `what` is the position's prose prefix ("by-value
// parameter of "), `cls` the class whose object was expected.
// Under `CPPLET_DBG_UNTYPED=1` every firing is tallied per position
// and printed by `verify_typed_operands`.
IrNodePtr require_typed(Lowerer& lo, const IrNode& operand, TypePos pos,
                        std::string_view what, const Class* cls,
                        const Node& src);

// The ownership funnel's whole entry guard, asked as ONE question:
// "is `val` an untyped operand standing at a slot of a class that is
// passed BY ADDRESS?" — and, when it is, the Placeholder to hand back
// in the value's place. Null means "carry on": every other shape,
// including a non-class slot and a class copied bitwise, has an honest
// value image and is not this guard's business.
//
// D4 of #1052. Before B2 each of `init_by_value_param`,
// `own_aggregate_element` and `own_conditional_arm` asked this in its
// own words — and `own_conditional_arm` did not ask it at all (#1044).
// `own_into` now asks it once, here, so a consumer that joins the
// funnel later inherits the guard by CALLING one function rather than
// by copying three lines and forgetting one.
IrNodePtr reject_if_untyped_by_address(Lowerer& lo, const IrNode& val,
                                       TypePtr target, TypePos pos,
                                       std::string_view what,
                                       const Node& src);

// Per-position tally of `require_typed` firings (the census reads it).
const std::size_t* require_typed_counts();

// ---------------------------------------------------------------- C2 (b)
// #1283 — "this DECLARATION is a REFERENCE", read off the AST.
//
// Before C2 a reference whose pointee did not lower still minted a
// `(Reference ?)` half-type, and the four declaration routes — a
// `VarDecl`'s initializer, a `Param`, a closure capture `Field` and a
// `Returns` — read the reference bit off THAT type. With the half-type
// gone (C2 (c): `lower_type`'s Pointer/Reference arms return an honest
// null, like the Array arm always did) the type is null, and the bit
// read off it answers "not a reference" — which silently turns a
// reference BINDING into a by-value COPY (`AddrOf` becomes
// `LValueToRValue`; #1283 measured one test go 42 -> 50 with no
// message at all). A reference is BOUND or REFUSED, never copied: so
// the bit comes from the declaration itself, and a declaration that is
// a reference whose type did not lower becomes a Placeholder here,
// loud at lowering and a trap with #980's backtrace if reached.

// The declaration's `ReferenceType` node, or null when the declaration
// is not a reference. Peels `QualifiedType` (cv) exactly as
// `lower_type` does, so `const T& r` answers the same as `T& r`.
const ::Node* declared_reference_type(const ::Node* type_ast);

// The core. `declared_reference` is the bit (from a `ReferenceType`
// node, or from a by-ref lambda capture's own marker, which has no
// type node at all); `lowered` is what `lower_type` produced; `what`
// names the reference in the reason text. Null means "carry on".
IrNodePtr refuse_unlowered_reference(Lowerer& lo, bool declared_reference,
                                     TypePtr lowered,
                                     const std::string& what,
                                     const ::Node& src);

// The AST form: reads the bit off `type_ast`, spells `what` from it,
// and EXEMPTS a type that still contains a dependent name — that is an
// uninstantiated primary's body scan, where nothing is expected to
// lower and a refusal would be pure noise (the same ground the
// `CPPLET_DBG_UNTYPED` census calls `PrimaryBody`).
IrNodePtr refuse_unlowered_reference_type(Lowerer& lo,
                                          const ::Node* type_ast,
                                          TypePtr lowered,
                                          const ::Node& src);

// How many declarations the two above refused (the census prints it).
std::size_t unlowered_reference_refusals();

// Three-valued class-ness. `No` = a KNOWN type that is not a class;
// `Yes` = a class, `cls` non-null; `Unknown` = no usable type, so the
// question was not answered at all. `cls` is null unless `Yes`.
enum class ClassAnswer { No, Yes, Unknown };

struct ClassOf {
    ClassAnswer answer = ClassAnswer::No;
    Class* cls = nullptr;

    // The pre-C1 reading of `Lowerer::class_of`, spelled out: a null
    // `Class*` meant BOTH "not a class" and "no idea". Call sites that
    // still want the old behaviour say so with this, so a grep for it
    // is the exact list of what C5 has left to do.
    Class* class_or_null_folding_unknown() const {
        return answer == ClassAnswer::Yes ? cls : nullptr;
    }
};

ClassOf class_of_operand(const IrNode& expr);

// #1140 — the MEMBER-ACCESS OBJECT contract. `class_of_operand` peels
// ONE Pointer *or* Reference level, which is what a subscript base or
// an argument slot wants; a member-access OBJECT is not that. By
// [expr.ref]/1 `E1->E2` is defined as `(*E1).E2`, so by the time a
// receiver reaches the class test the pointer has ALREADY been
// dereferenced — peeling a second one reads `S**` as an `S` object and
// runs `S`'s members (and its DESTRUCTOR, via `p->~T()` with `T = S*`
// inside `allocator_traits::construct`) on a pointer-sized value. This
// answers the same three ways for a Reference and a direct Struct, and
// `No` for a Pointer: a pointer is never an object of the pointee's
// class. Same family as #1125 / lower_expr.cpp's conversion-operator
// guard, hoisted out of the two receiver sites that need it.
ClassOf class_of_object_operand(const IrNode& expr);

// #1140 — the result type of a `*`, explicit or the one `->` emits.
// `*` takes a POINTER, so the operand's lvalue-to-rvalue peel comes
// FIRST and the pointer deref second. Peeling ONE level of "Pointer or
// Reference" is one short for the `T*&` any reference-returning
// accessor hands back (`operator[]`, `front()`, `*it`): `*v[0]` typed
// `T*` instead of `T`, so a second `*` over it picked the BUILT-IN
// deref instead of `T::operator*` (a null read at run time), a
// built-in `==` over it saw the pointee's class ("no implicit
// conversion from 'T' to a built-in operand type"), and `v[0]->m`
// indexed `T`'s fields out of a pointer. Returns null when the operand
// is not a pointer after that peel, so a caller keeps its own
// fallback.
TypePtr deref_result_type(TypePtr operand_type);

}  // namespace detail
}  // namespace ir
