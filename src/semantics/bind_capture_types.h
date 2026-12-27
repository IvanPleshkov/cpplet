#pragma once

#include <memory>

struct Node;
class SymbolTable;
struct Scope;
struct Declaration;

// B1 Tier 4 — capture-type resolution. The lower-lambdas pass synth'd
// closure-class capture fields with `BuiltinType auto` as a
// placeholder type (or `ReferenceType(auto)` for by-ref captures).
// Plain captures `[x]` (no initializer) can't be resolved by M5's
// resolve_auto because there's no initializer to infer from.
//
// This pass walks the AST post-`build_scopes`, threading the
// enclosing scope through the traversal. For each `LambdaExpr` it
// finds the synthesised closure class (via the `text` tag set by
// lower_lambdas), iterates capture entries, and for plain
// (non-init-capture) ones looks up the captured name in the
// enclosing scope. The outer variable's type is then spliced into
// the capture field — preserving the `&` wrapper for by-ref
// captures.
//
// Init-captures (`[v = expr]`) are left for M5's resolve_auto to
// handle from the initializer.
void bind_capture_types(SymbolTable& st, Node& root);

// #3088 r2 / wave d13 residue — the init-capture initializer `init`
// (written at `enclosing`) names a non-static, non-`mutable`,
// non-reference data member through a `const` implicit object: the
// first enclosing member function is `const`, or a lambda between them
// copies `*this` into a `const` call operator. `root` is the tree the
// closure classes are hoisted into.
bool names_member_of_const_object(const Node& init, const Scope* enclosing,
                                  Node& root);

// True for a hoisted closure ClassDecl (`__lambda_N` from
// `lower_lambdas`, `__lambda_N_M` from the per-instance synthesis).
bool is_closure_class_decl(const Node& cls);

// Sync resolved_decl pins from each LambdaExpr's CaptureList init
// expressions onto the matching closure-class field's init slot. The
// closure class lives at root (hoisted by `lower_lambdas`), so its
// field's init NameRefs can't resolve in their own scope chain —
// names that referenced enclosing-function locals stay unresolved.
// The LambdaExpr's CaptureList init is structurally identical
// (both are deep-copies of the source) and lives at the original
// site, where `mark_dependent_names` resolves NameRefs correctly.
// We walk the two in parallel and copy each NameRef's resolved_decl
// over so `resolve_auto`'s subsequent infer_type pass on the field
// sees the same bindings — needed for `[v = std::move(obj)]`
// shapes where `obj` is an enclosing local.
//
// Run AFTER `mark_dependent_names` so the source pins exist.
void sync_closure_init_resolutions(SymbolTable& st, Node& root);

// #941 — re-splice a PLAIN capture's field type once `resolve_auto`
// has run. `bind_capture_types` above runs at `build_scopes` time,
// roughly 140 passes before `resolve_auto_types#1`: when the captured
// variable was declared `auto`, what it spliced into the closure
// field was the `auto` ANCHOR itself, and nothing ever revisits it —
// resolve_auto works from an INITIALIZER, and a closure capture field
// has none. The field then lowered to `Reference(?)` / `?`, so every
// use through the capture became a `Placeholder` and trapped at run
// time ("expression kind not yet supported: Placeholder").
//
// Same traversal and same pairing as the two passes above; splices
// only when the field's type still carries an `auto` anchor AND the
// outer declaration now has a real type, so it is a no-op for
// everything already bound.
//
// Run AFTER `resolve_auto_types#1` and BEFORE the overload/auto
// fixpoint, so the closure body's member calls resolve against a
// typed field on the first hop — and again after EVERY later
// `resolve_auto_types` hop (#1283 C2 gap 4g): when the captured
// variable's own deduction needs overload resolution first (`auto p =
// std::make_unique<S>();`), the outer declaration is still `auto` on
// that first run, this pass bails by design, and before #1283 nothing
// revisited the field. Returns the number of fields it newly bound so
// the fixpoints can count it as progress; the term is monotone — a
// bind REMOVES the `auto` anchor, so a field can fire at most once.
int resolve_capture_auto_types(SymbolTable& st, Node& root);

// Records on a closure's member `field` what the variable it captures is
// declared as, which `decltype(x)` in the body names (`Node::captured_as`).
// `entity` is that variable, or the member of an enclosing closure for it.
void note_captured_as(Node& field, const Node& declared, const Declaration* entity);

// The type of the variable `entity` declared `decltype(e) y`, asked where that is written: a
// member that keeps `decltype(e)` reads it in the closure, where `int& r` is a member, too, and
// a copy of `y` was a reference. Null for another type and when not known yet; `calls`: `e` may
// hold a call, which is to be resolved by now.
std::unique_ptr<Node> declared_by_decltype(const Node& type, const Declaration* entity, SymbolTable& st, bool calls);

// #870 — the closure `operator()` body rewrite of `resolve_for_lambda`
// (static members → `Cls::m` when `qualify_statics`; with a this-capture
// `m` / `this` / `this->m` → through the `__this` field), exported so the
// PER-INSTANCE closure `synthesize_for_lambda` builds (instantiate_closures.cpp)
// runs the SAME rewriter on its own copy of the body. `site_scope` / `site`:
// the scope the LambdaExpr `site` was written in — the enclosing function's
// names declared before it hide members too. See the definition.
void rewrite_closure_member_refs(const Scope* outer_class_scope,
                                 const Node* params,
                                 const Node& classbody,
                                 std::unique_ptr<Node>& body,
                                 bool qualify_statics, bool has_this_cap,
                                 bool star_this,
                                 const Declaration* this_field_decl,
                                 const Scope* site_scope,
                                 const Node& site,
                                 SymbolTable& st);
