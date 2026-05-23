#pragma once

#include <vector>

class SymbolTable;
class InstanceRegistry;
class Diagnostics;
struct Node;
struct Scope;

// Slice-5 overload-resolution pass.
//
// Walks the AST, finds every `CallExpr(callee, ArgList)`, runs the
// existing `lookup()` against the callee's name from the surrounding
// scope, and annotates `callee.resolved_decl` with the picked
// declaration.
//
// Picking rule (slice 5 — argument count only):
//   - Filter candidates to `DeclKind::Function`.
//   - Deduplicate by `Declaration::ast_node` so the bare-name shadow
//     decl that `register_declaration` creates for an instance
//     doesn't double-count against its mangled-name twin.
//   - Match by `ParamList::children.size()`.
//   - If exactly one match → annotate.
//   - If a non-template candidate exists alongside template (`is_template`)
//     candidates of the same arity, prefer the non-template (slice-4
//     mangled instances win over their original is_template Decl).
//   - Otherwise leave `resolved_decl = nullptr`; the dump renders the
//     callee with an `overloads(N)` chip.
//
// Single-candidate calls are also annotated so dumps show the link.
// Slices 6-7 extend the picker with substitution / type matching;
// slice 5's interface stays the same.
// Returns true if at least one CallExpr / BinaryOp / etc had its
// `resolved_decl` newly set during this pass, OR a new instance was
// appended to the registry. The caller (compiler.cpp) chains
// several (resolve_overloads, resolve_auto_types) pairs to settle
// auto-deduction chains and can short-circuit the chain once a
// pass returns false — the fixed-point is reached and subsequent
// passes would re-walk the AST without producing new bindings.
bool resolve_overloads(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& root);

// SFINAE-style constructibility probe: `bool` answer to "is the
// expression `T(declval<Args>()...)` well-formed?". Used by the
// `__is_constructible(T, Args...)` family of intrinsics and their
// `_trivially` / `_nothrow` variants.
//
// Semantics:
//   * Built-in `T`: empty args → `true` (default-init). Single arg →
//     true iff `conversion_rank(arg, T)` is not `kRankIncompat`. Two
//     or more args → `false`.
//   * Class `T`: walks the class's introduced scope for ctors and
//     reports `true` if any one ctor's parameter list ranks
//     compatibly against `arg_types`. Aggregates with no user-written
//     ctor and an empty arg list also report `true` (aggregate-init).
//   * Pointer `T`: empty args → `true` (zero-init); single arg →
//     conversion-rank check.
//
// `require_trivial` constrains the matched ctor to one with no
// user-written body / no member-init list (a stand-in for "trivial"
// since cpplet doesn't yet track triviality precisely).
// `require_nothrow` constrains the matched ctor to one with
// `Node::is_noexcept` set.
bool can_construct_type(const Node& target_type,
                        const std::vector<const Node*>& arg_types,
                        SymbolTable& st,
                        const Scope* scope,
                        bool require_trivial = false,
                        bool require_nothrow = false);

// SFINAE-style assignability probe: `bool` answer to
// "is `declval<T>() = declval<U>()` well-formed?". Used by the
// `__is_assignable(T, U)` family.
//
// Built-in `T`: convertible-from-`U` via `conversion_rank`.
// Class `T`: walks for a member `operator=` whose param accepts `U`.
// References / pointers: source-to-target conversion-rank.
bool can_assign_type(const Node& target_type,
                     const Node& source_type,
                     SymbolTable& st,
                     const Scope* scope,
                     bool require_trivial = false,
                     bool require_nothrow = false);
