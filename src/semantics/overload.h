#pragma once

class SymbolTable;
class InstanceRegistry;
class Diagnostics;
struct Node;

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
void resolve_overloads(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& root);
