// The ONE aggregate predicate — [dcl.init.aggr]/1 over a resolved
// class Declaration (#911, #882).
//
// This is the compiler's single answer to "is this class an
// aggregate". Consumers, by design (#882): the `__is_aggregate` trait
// arm in intrinsics.cpp, the lowerer's stamp on `ir::Class`
// (`Lowerer::stamp_aggregate_verdicts`), and — later — a `validate_*`
// pass. Do NOT re-derive any leg of aggregate-ness elsewhere; the
// string-speller landmine has a sibling here (two predicates WILL
// drift, and a drifted aggregate answer turns brace-init into silent
// positional field writes — the exact #882 failure).
//
// The four legs, each verified against clang++ 16
// (tests/unit/tree_interp/is_aggregate_predicate.in pins all of them):
//   1. no user-declared or inherited constructors,
//   2. no private/protected DIRECT non-static data members,
//   3. no virtual/private/protected base classes,
//   4. no virtual functions — the ONE leg that propagates through the
//      hierarchy (#579); the other three are direct-only.
// A destructor is on none of the lists (#911).

#pragma once

#include "parser/ast.h"

class SymbolTable;
struct Declaration;  // declaration.h — global scope, like Node

namespace semantics {

// ---- shared class-shape helpers -----------------------------------
// These used to be private to intrinsics.cpp; they are exported so the
// trait family and this predicate read the SAME member-walk spelling.

// Peel a wrapping DeclModifierList off a class-body member, so callers
// see the `CtorDecl` inside `explicit S();` rather than the modifier
// list.
const Node* peel_member(const Node* member);

bool is_ctor_node(const Node& n);

// True when this TemplateDecl wraps a constructor (`template<class U>
// S(U);`, nested template heads included) — a constructor template is a
// user-declared constructor ([dcl.init.aggr]/1). The one predicate for
// that question (#2768): the aggregate verdict and the brace-init arity
// validator both ask it.
bool template_wraps_ctor(const Node& template_decl);

// Does the member `using_decl` of the class `cls` inherit constructors? Either the parser says
// so (`using A::A;`, ast_helpers::using_names_constructors) or the last name is the
// injected-class-name of a base that the qualifier names by an alias ([class.qual]/2.1:
// `using str = BS<int>; struct A : str { using str::BS; };`).
bool inherits_constructors(const Declaration& cls, const Node& using_decl);

// The ClassBody AST node of a class Declaration, or null (forward
// declaration, non-class, no AST).
const Node* class_body_of(const Declaration* d);

// True when the class body contains any `virtual`-marked member
// function, declaration, or destructor. Walks the immediate children
// of the ClassBody — `virtual` is a member-level modifier in cpplet
// (stored on the wrapping DeclModifierList).
bool has_virtual_member(const Node& class_body);

// Lift a body-only member-property predicate to the whole class
// hierarchy: true if `pred` holds for the class's own body or for any
// transitive base.
bool any_in_hierarchy(const Declaration* d, bool (*pred)(const Node&));

// Default member access of a class body: `private` for `class`,
// `public` for `struct` and `union` ([class.access]/2). `ClassBody`
// carries the introducing keyword in `keyword_id`.
KeywordId default_member_access(const Node& class_body);

// Ordered direct non-static fields, shared by reflection and list initialization.
std::vector<const Declaration*> own_data_members(
    const Declaration* cls);
inline std::vector<const Declaration*> own_data_members(
    const Declaration* cls, const SymbolTable&) { return own_data_members(cls); }

// ---- the predicate ------------------------------------------------

// Why a class is not an aggregate — one value per [dcl.init.aggr]/1
// leg, so instrumentation (#882) can bucket by leg rather than
// collapse to a bool. Values are stable small ints: `ir::Class`
// stores the verdict as an int8_t without including this header's
// consumers back into ir.h.
enum class AggregateVerdict : signed char {
    NotAClass = 0,           // input was not a resolved class decl
    Aggregate = 1,
    DeclaredCtor = 2,        // leg 1
    NonPublicData = 3,       // leg 2
    BadBase = 4,             // leg 3 (virtual/private/protected base)
    VirtualFn = 5,           // leg 4, in the class's own body
    InheritedVirtualFn = 6,  // leg 4, from a base (#579)
};

// Short stable name for traces and diagnostics.
const char* aggregate_verdict_name(AggregateVerdict v);

// Classify `d` against the four legs. A class with no body (forward
// declaration only) answers Aggregate — matching what the trait arm
// always answered; nothing downstream can brace-init an incomplete
// type anyway. Non-class input answers NotAClass.
AggregateVerdict classify_aggregate(const Declaration* d);

inline bool is_aggregate_class(const Declaration* d) {
    return classify_aggregate(d) == AggregateVerdict::Aggregate;
}

}  // namespace semantics
