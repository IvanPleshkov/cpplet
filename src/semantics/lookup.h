#pragma once

#include "semantics/declaration.h"
#include "small_vector.h"

#include <string_view>
#include <vector>

class SymbolTable;
struct Scope;

// What the asker wants. `lookup` does not read it: every request gets all the declarations of the name, and the asker
// takes those it can use (`is_type_only()`, `is_value_only()`, `discard_hidden_tags`, `function_decls_of`). A request
// with `TypeOnly` therefore finds a variable too.
enum class LookupKind {
    Ordinary,         // value, type, namespace, all together
    TypeOnly,         // after `typename`, in elaborated-type-specifier
    NamespaceOnly,    // after `namespace foo = ...`
    TagOnly,          // after `class`/`struct`/`enum` tag
    MemberAccess,     // after `.` / `->`; starts in a class scope
    ADL,              // argument-dependent lookup
};

// The instantiator made `instance` of the class template `primary` for the template-id `written`: a base written so is
// that class, whether or not its arguments can be spelled without an evaluation.
void remember_class_of_template_id(const Node& written, const Declaration* primary, const Declaration* instance);

struct LookupRequest {
    SmallVec<std::string_view, 4> path;   // 1 entry = unqualified
    Scope* from_scope = nullptr;
    LookupKind kind = LookupKind::Ordinary;
    // Unqualified lookup in a definition does not examine bases that
    // were dependent in its class pattern. Qualified suffixes do.
    bool definition_context = false;
    bool global_qualified = false;
    // #798 — which translation unit is asking (`NodePayload::tu_index`
    // of the node being resolved), so that TU-local names (unnamed
    // namespace members, file-scope `static`, namespace aliases) merged
    // from OTHER TUs under `--program` stay invisible. Leave 0 and the
    // starting scope answers instead (`Scope::tu_index`); 0 on both
    // sides means "no TU distinction" and nothing is filtered, which is
    // exactly what every single-TU run gets.
    std::uint32_t tu = 0;
    // Opt-in point-of-declaration cut at a stamped TU position (lookup.cpp
    // `visible_before`): a using-declaration / using-directive recorded in
    // `Scope::using_origins` at or after this order (#2638), and a block /
    // function-scope declaration made after it (#2612), are skipped. Plain
    // `lookup` keeps its historical policy; `lookup_declared_before`
    // supplies its `at_order` here when the caller left it 0.
    std::uint32_t declared_before_order = 0;
    // #1708 — rule 1 of the `lambda_enclosing` edge (`LambdaEdgeWalk`
    // below): past the edge, a scope inside a TEMPLATE is skipped. Set
    // false ONLY to ask "is this name declared in the lexical context of
    // the lambda" (validate_undeclared_names): a hoisted primary closure
    // of a lambda written in a template is never re-substituted, so a
    // BINDING through the edge into the template stays wrong, but the
    // template parameters and block names ARE in scope there
    // ([expr.prim.lambda.closure]/2). Rules 2 and 3 still apply.
    bool lambda_template_stop = true;
    // #3073 — the name is in an UNEVALUATED operand (`sizeof(x)`,
    // `decltype(x)`, `noexcept(…)`): naming an enclosing automatic
    // variable there is no odr-use, so a lambda need not capture it
    // ([basic.def.odr]/4, [expr.prim.lambda.capture]/7-8). Drops rule 2
    // (the capture filter) of the `lambda_enclosing` edge; rules 1 and 3
    // still apply.
    bool unevaluated_operand = false;
};

struct LookupResult {
    std::vector<const Declaration*> candidates;
    bool is_ambiguous = false;
    // A definition-context miss that ordinary member lookup would find
    // only in an excluded dependent base. Calls still require ADL.
    bool dependent_base_only = false;

    bool found_any() const { return !candidates.empty(); }
    // Predicates the Ambiguous-resolver uses to pick an interpretation.
    // "Type-only" means every candidate names a type (or type alias).
    // "Value-only" means every candidate names a variable, function, or
    // enumerator. A mixed result is, well, mixed — no resolution.
    bool is_type_only() const;
    bool is_value_only() const;
    bool is_namespace_only() const;
    // #2442 — every candidate names a FUNCTION (one function, an
    // overload set, function templates): what a parenthesised callee
    // `(f)` / `(a.f)` must denote to be the call of `f` itself rather
    // than an indirect call or an object call.
    bool is_function_only() const;
};

// The single entry point. All semantic phases query lookup through this
// — module visibility, ADL, and dependent-name handling will become
// internal details rather than caller surface.
LookupResult lookup(const SymbolTable& st, const LookupRequest& req);

// Does translation unit `tu` declare `d`, or its name in that scope? 0 stands for no unit in
// particular, which sees each declaration.
bool visible_in_tu(const Declaration* d, std::uint32_t tu);

// #1601 r2 — UNQUALIFIED lookup as seen from a point in the TU
// (`at_order` = the asking node's `NodePayload::tu_order`, #682): when
// every candidate the ordinary walk finds is a namespace-scope
// declaration made AFTER that point, all in one scope on the walk's
// own chain, the name is not declared there YET ([basic.scope.pdecl],
// [basic.lookup.unqual]/1) and the walk goes on from the enclosing
// scope: `char h(int); namespace D { using X = decltype(h(0)); long
// h(int); }` — at the alias only `::h` exists. One-sided like #682:
// an exempt candidate (class member, builtin, unpositioned), an
// ambiguous or empty answer, or nothing visible anywhere keeps the
// ordinary result. A mix of earlier and later candidates is returned
// whole; `drop_declarations_after` (overload_candidates.cpp) filters that case.
// #2638 / #2612 — the walk also skips a using-declaration / using-
// directive written after `at_order` and a block-scope declaration made
// after it: it starts from `lookup_declared_before`.
LookupResult lookup_visible_at(const SymbolTable& st,
                               const LookupRequest& req,
                               std::uint32_t at_order);

// `struct S {…}; int S;`: a name that is no elaborated-type-specifier is that of the variable or enumerator, and the class
// or enumeration of its scope is discarded ([basic.lookup.general]/4).
void discard_hidden_tags(LookupResult& found);

// Is `s` the namespace `std` or a scope in it?
bool is_of_std(const Scope* s);

// [basic.scope.pdecl]: plain `lookup` as seen from `at_order` (the
// asking node's `tu_order`), leaving out what is not declared there yet:
// a using-declaration / using-directive written after it
// ([namespace.udecl]/1, [namespace.udir]/2, #2638) and a block or
// function-scope declaration made after it (#2612: `int r = x; long x;`
// — the use sees the OUTER `x`). Either neither contributes to nor hides
// the name; the walk goes on outward. Class scopes are never cut (a
// complete-class context), nor namespace-scope declarations (#682 and
// `lookup_visible_at` judge those). One-sided (#682 KeepAll): if the cut
// leaves NOTHING, the unfiltered result is returned. A caller-set
// `declared_before_order`, a qualified path or `at_order == 0` is plain
// `lookup`. The ONE predicate for "what is declared at this point"
// (lookup.cpp `visible_before`): `lookup_visible_at` starts from it —
// and the resolver's phase-1 binding (resolver.cpp) asks
// `lookup_visible_at`, so a later NAMESPACE member is not pinned either —
// and validate_ambiguous_calls asks it, so a pin, the picker's candidate
// set and the validator agree.
LookupResult lookup_declared_before(const SymbolTable& st,
                                    const LookupRequest& req,
                                    std::uint32_t at_order);

// w10 (#1788 #1791) — a class's OWN lookup set for `name` ([class.member.
// lookup]/4, the set before the bases are consulted), built by the ONE
// producer unqualified lookup uses (lookup.cpp `append_class_own_entries`):
// the class's own declarations ahead of using-declaration-introduced
// member functions ([namespace.udecl]/15 — the set is read by position,
// overload_candidates.cpp's same-signature dedup keeps the first), each entry as the
// entity it denotes, and a class-template base's using-declared functions
// as the base INSTANCE's overload set. Appends to `out`; empty when the
// class scope declares nothing of that name. Member ACCESS reads this
// instead of the raw bucket so `d.f(7)` and `f(7)` in a member body see
// one set.
void class_own_member_set(const Scope* class_scope, std::string_view name,
                          std::vector<Declaration*>& out);

// #2133 — true when a CONCRETE class (a plain class or an instance, never
// a template pattern) has a using-declaration of the member FUNCTION
// `name` whose base instance this layer cannot determine (a template
// that is a base more than once with no qualifier telling them apart, a
// qualifier naming nothing filed). The class's own set then still holds
// the base template's PRIMARY entry, which no instance can execute and
// which the IR's name-only fallback would silently replace by a hiding
// derived overload — callers must make the use LOUD instead.
bool class_using_set_undecided(const Scope* class_scope,
                               std::string_view name);

// The inherited half of [class.member.lookup], for a caller that has
// already resolved the class `Declaration` itself (so the scope-chain
// walk `lookup()` performs would be redundant) but must still see
// members contributed by the transitive public bases. Appends to `out`
// in declaration order, dedupes across a diamond, and sets `ambiguous`
// when two distinct base paths contribute different declarations.
//
// A class's OWN members hide inherited ones, so this is a fallback:
// call it only after `class_scope->find_direct(name)` has missed.
//
// `undecided` (H6 r2), when given, is set when the walk met a base it
// cannot read (a null `bases` slot, a spec list out of line with
// `bases`): an `ambiguous` verdict is then NOT proven — a reader may
// give up on it but must not diagnose it.
//
// `inspect_primary_members` (#2678) also contributes the DATA members of
// a class-template base that is not instantiated yet (`struct X :
// integral_constant<size_t, 2>` read before that instance exists), whose
// body is otherwise read for functions only (#543). Only a caller asking
// whether a member of that NAME exists may set it — such a declaration
// is the primary's, its initialiser still dependent.
//
// `definition_st`: the name is unqualified and in the definition of `cls`,
// whose dependent bases are not examined then ([temp.dep]/3).
void collect_class_base_members(const Declaration* cls,
                                std::string_view name,
                                std::vector<Declaration*>& out,
                                bool& ambiguous,
                                bool* undecided = nullptr,
                                bool inspect_primary_members = false,
                                const SymbolTable* definition_st = nullptr);

// The member `name` of a base of `cls` that is a specialization not
// instantiated yet, as its template declares it; null when there is none. `unknown` is set
// when a base of that template is a type of its arguments, `struct A : If<T::v, B, C>::type`.
// `unqualified`: a dependent base of the template that `cls` is an instance of is not searched either.
const Declaration* uninstantiated_base_member(SymbolTable& st, const Declaration* cls,
                                              std::string_view name, bool* unknown = nullptr,
                                              bool unqualified = false);

// The scope with the members of the class or class template `named` when `cls` is
// it or is derived from it; null when it is neither.
Scope* own_or_base_scope(const Declaration* cls, const Declaration* named);

// Is `name`, a template parameter, a base of `cls` as written: `struct S : T`,
// `struct S : Ts...`?
bool has_base_written(const Declaration* cls, std::string_view name);

// #3222 — does `using T::name;` in a class around `from`, inside the scope of
// `found`, bring a value that hides `found`? In no scope while `T` is dependent.
bool using_declaration_hides(const Scope* from, const Declaration& found,
                             std::string_view name);

// Lookup of `name` from `from` found the namespace member `found`. May a base
// class of a class between the two hide it with a member that no scope holds
// yet, the base being a specialization that is not instantiated?
bool uninstantiated_base_may_hide(SymbolTable& st, const Scope* from,
                                  const Declaration& found, std::string_view name);

// Is `from` in the body of `template <> int C<int>::f() {...}`, which is read in the template `C`,
// and may the instance have a member that hides `found`, declared outside, and that the template does
// not have: one of a base that depends on a parameter, or of a specialization of `C`? `found` is null
// when there is none.
bool member_of_instance_may_hide(const Scope* from, const Declaration* found);

// One base class on the way from a class to a member's: the type the base
// specifier writes, in the scope `at`, and, for an instance not made yet, its
// template.
struct BaseStep {
    const Node* type = nullptr;
    const Declaration* tmpl = nullptr;
    const Scope* at = nullptr;
    // The arguments may choose a specialization of it, not the one read.
    bool undecided = false;
};

// Pins the names of `n`, written in `at`, that denote one type: `n` is about to
// be read from another scope.
void pin_type_names(SymbolTable& st, Node& n, const Scope* at);

// `type`, written in the template `of`, for the instance `instance` of it: the
// base `TT<T *>` of `UU<int>` as `TT<int *>`. Null when the parameters are not
// bound one for one. `in_body`: it is written in the class, where the name of `of` is that of the instance.
NodePtr type_in_instance(const Node& type, const Node& instance, const Declaration& of,
                         const target::TargetInfo& ti, bool in_body = false);

// Is `cls` one of `classes`, or is one of them among its bases?
bool is_or_derives_from(const Declaration& cls, const std::vector<Declaration*>& classes);

// Is `name` a variable or a function of the object in a base of `cls` that has no declaration yet, as `Wrap<long>::type`?
// `of_this_class`: also in one that depended on a parameter.
bool is_object_member_of_base_by_type(SymbolTable& st, const Declaration& cls, std::string_view name, bool of_this_class);

// The base of `cls` with no instance yet that declares a type `name`, a
// template of one included, as a specifier writes it: `TT<char>` for `It` in
// `struct D : TT<char>`. Null when there is none. `instance`: the template-id of
// the class template `cls` that is asked, its arguments not dependent. `or_alias`:
// also for the name of a type or a template declared by an alias.
NodePtr uninstantiated_base_with_type(SymbolTable& st, const Declaration* cls,
                                      std::string_view name,
                                      const Node* instance = nullptr, bool or_alias = false);
// The same for the classes around `from`, inside the scope of `found`; for all of them where nothing is found.
NodePtr uninstantiated_base_hiding(SymbolTable& st, const Scope* from,
                                   const Declaration* found, std::string_view name);
// The base `base<long>` of the class around `from` whose injected-class-name hides the class template `tmpl`, found for
// `base` in `base::width<short>`. Null when there is none.
NodePtr base_of_template(SymbolTable& st, const Scope* from, const Declaration& tmpl);

// #2589 — [dcl.struct.bind]/5: a structured binding to a class E names
// E's non-static data members, which must ALL be direct members of E or
// of the SAME base class of E, an unambiguous one (a single subobject).
// This answers which class that is for the class Declaration `e`:
//   Found     — `cls` declares them (E itself, a base, or E when no
//               class in the hierarchy has a data member at all);
//   Split     — two classes contribute members (ill-formed);
//   Ambiguous — the one class holding them is more than one base
//               subobject of E (a non-virtual diamond; ill-formed);
//   Unknown   — a class on the way cannot be read (a null `bases` slot,
//               a not-yet-instantiated template base, a declaration
//               with no ClassDecl): nothing may be concluded.
// When E declares members itself and a base it cannot read hides
// more, the verdict is E's, as it always was — the members a reader
// can see are E's own. Access is the CALLER's question
// (`base_access_provably_invalid`, validate_member_access.h): it
// depends on where the binding is declared.
struct StructuredBindingMemberClass {
    enum Verdict { Found, Split, Ambiguous, Unknown };
    Verdict verdict = Unknown;
    const Declaration* cls = nullptr;
};
StructuredBindingMemberClass structured_binding_member_class(
    const Declaration* e);
// How many members that are, unnamed bit-fields aside; -1: not known, or ill-formed.
int decomposed_member_count(const Declaration* e);

// #2127 — the Class scopes of EVERY registered instance of the class
// template `base` among `derived`'s direct bases (`struct D : TB<int>`
// records the PRIMARY `TB` in `derived->bases`, CB-211; each instance
// is re-spelled from D's own BaseSpec). Appended to `out`, distinct;
// nothing for a base not yet instantiated or not written as a
// template-id. ALL of them, not the first: `D : TB<char>, TB<long>`
// has two, and which one a member belongs to is the caller's question
// to answer — or to refuse — never the BaseSpec order's.
void class_template_base_instance_scopes(const Declaration* derived,
                                         const Declaration* base,
                                         std::vector<Scope*>& out);

// #2127 — the Class scopes of the registered instances of the class
// template `primary` that the using-declarations of `derived` name for
// `member` (`using B<long>::operator+=;` in `DT<long>`: `B<long>`;
// `using Two::f;` with `struct Two : B<long>`: the same).
// Such a declaration makes `member` a member of `derived`, hiding every
// base's ([class.member.lookup]/4). Appended to `out`, distinct; an
// alias, a different base or an instance not filed yet contributes nothing.
void using_declared_instance_scopes(SymbolTable& st,
                                    const Declaration* derived,
                                    std::string_view member,
                                    const Declaration* primary,
                                    std::vector<Scope*>& out);

// #1397 — THE crossing rule of the `Scope::lambda_enclosing` edge, in
// ONE place. A closure class is parked at namespace scope (its `parent`)
// but its `operator()` body is lexically inside the scope the lambda was
// WRITTEN in ([expr.prim.lambda.closure]/2 + [basic.lookup.unqual]), so
// an unqualified walk leaves a closure's class scope through that edge
// (the primary closure: scope_builder; the per-instance closure of a
// template instance: instantiate_closures.cpp `synthesize_for_lambda`). The edge
// carries THREE rules and a walker that crosses it must apply all three,
// which is why the hop is not available without them:
//   1. template stop — past the edge a scope inside a TEMPLATE is
//      skipped: a hoisted primary closure is one class outside the
//      template, never re-substituted (`scope_inside_template`, C-2);
//   2. capture filter — in a block / function scope past the edge, an
//      automatic local or a parameter is not reachable: only a capture
//      FIELD (one scope earlier, in the closure class) can name it;
//   3. [basic.scope.pdecl] — in the same scopes, a declaration written
//      AFTER the lambda is not visible (a block's `by_name` holds every
//      name the block EVER declares, with no position in it).
// Its users are every by-name walker that crosses the edge: lookup.cpp
// `walk_chain` (every kind of name) and lower_type.cpp
// `resolve_class_decl` (the class-type walk, which must skip NON-type
// hits and coalesce forward/defining declarations, so it cannot simply
// take `walk_chain`'s first bucket) — plus instantiate_closures.cpp
// `clone_body_scopes`, which checks a pin it did not make
// (`pin_declared_after`). One object per walk:
//
//     LambdaEdgeWalk edge;
//     for (const Scope* s = from; s; s = edge.next(s)) {
//         if (edge.skips(s)) continue;
//         … a Declaration d found in s is invisible iff edge.hides(s, d)
//     }
class LambdaEdgeWalk {
public:
    // `template_stop = false` drops rule 1 alone (#1708,
    // `LookupRequest::lambda_template_stop`).
    explicit LambdaEdgeWalk(bool template_stop = true,
                            bool capture_filter = true)
        : template_stop_(template_stop), capture_filter_(capture_filter) {}
    // The scope an unqualified lookup consults after `s`: its parent,
    // or — for a closure's class scope — the scope the lambda was
    // written in. Crossing records the lambda's position; innermost
    // crossing wins (a nested closure's lambda sits inside the outer
    // one's body, so its position is the tighter bound on both blocks).
    const Scope* next(const Scope* s);
    // Rule 1: the whole scope is skipped.
    bool skips(const Scope* s) const;
    // Rules 2 and 3 apply in `s` at all (a fast path: false means no
    // declaration found in `s` is hidden).
    bool filters(const Scope* s) const;
    // Rules 2 and 3 for one declaration found in `s`.
    bool hides(const Scope* s, const Declaration* d) const;
    // Rule 2 alone: `d`, declared before the lambda, is a variable that it has to capture.
    bool waits_for_capture(const Declaration* d) const;
    // Rule 3 for a PIN made without this walk: true when walking from
    // `from` crosses an edge, then reaches `d`'s own scope, and `d` is a
    // block / function declaration written AFTER that lambda. The
    // instance resolver resolves an inline LambdaExpr's body through
    // plain parents (no edge), so the per-instance closure's copied body
    // can carry a pin to a LATER local (`[]{ Node n; }; struct Node {…};`
    // pinned `Node` to the later class). Rule 2 is deliberately not
    // asked: a pin to a CAPTURED entity names the right entity
    // ([expr.prim.lambda.capture]/11 — the capture machinery maps it to
    // the member); a pin to a later declaration names a different one.
    // Consumes the walk (use a fresh object).
    bool pin_declared_after(const Scope* from, const Declaration* d);

private:
    bool template_stop_ = true;
    // #3073 — false for a name in an unevaluated operand (rule 2 off).
    bool capture_filter_ = true;
    bool crossed_ = false;
    SourceLocation at_{};
};

// Is `d` a `const` variable with an initializer, whatever its type is written
// as? Where a constant is required it is one, or the program is ill-formed.
bool const_with_initializer(const Declaration& d);
bool const_with_initializer(const Node& var);

// The variable captured by the member `member` of a closure (or by a Capture)
// when naming it where a constant is required is no odr-use ([basic.def.odr]/5,
// [expr.prim.lambda.capture]/7): a constexpr one, or a const integral one with
// an initializer. Null for any other declaration, an init-capture included.
const Declaration* constant_behind_capture(SymbolTable& st, const Declaration& member,
                                           std::uint32_t tu_order);

// The local variable, parameter or structured binding that the member `member`
// of a closure (or a Capture) captures, through any number of nested lambdas;
// `member` itself when it is one. Null for an init-capture and when the name
// is not found.
const Declaration* entity_behind_capture(SymbolTable& st, const Declaration& member,
                                         std::uint32_t tu_order);

// The init-capture `[v = e]` of an enclosing lambda that `member` captures in
// the same way; `member` itself when it is one. Null when it captures a variable.
const Declaration* init_capture_behind(SymbolTable& st, const Declaration& member, std::uint32_t tu_order);

// Is `d` a variable of a template that a lambda reads without a capture
// (`constexpr int k = B<2>::v;`)?
bool constant_of_template(const Declaration& d);

// Is the type of the variable (or what the alias) `d`, declared inside a
// template, one type in all instances? With `depth` > 0, its value too.
// `Unknown` for a structured binding, a closure and a class declared there.
enum class AcrossInstances { Same, Differs, Unknown };
AcrossInstances across_instances(SymbolTable& st, const Declaration& d, int depth = 0);

// #1242 — [basic.lookup.qual]/1: a name introduced by a LEADING `::`
// is looked up in the GLOBAL namespace and nowhere else. The parser's
// `global-qualifier` rule strips the token and stamps
// `NodePayload::is_global_qualified` on the surviving name instead, so
// this is the one place that turns that flag into a lookup start
// point: re-root `req.from_scope` at the global scope, which has no
// parent, so `walk_chain` can neither reach the enclosing class nor a
// block scope. It also PINS `req.tu = name_node.tu_index` — the use
// site's TU, kept, not cleared: `req.tu = 0` switched OFF #798's
// TU-local filtering, so under `--program` a `::f` could bind to
// ANOTHER TU's file-static `f` (round 2; pinned by
// tests/unit/program/global_qualified_static_other_tu).
// Callers pass the NAME node (the one the rule stamped), and the call is
// safe to place unconditionally at every request-building site.
//
// A name whose first component came with a template argument starts where
// that is declared: `In` of `S` in `struct D<S::In> : In` or `In::f()` is no
// name of the scope around the template, or another class there.
// #1242 — does this name node ask for the GLOBAL namespace? True for the
// stamped NameRef / QualifiedName and for a TemplateId whose HEAD is
// stamped (`::tmpl<int>`): the parser marks the name the `::` introduced,
// the composer wraps it later. Every consumer asks THIS, never the bit.
bool is_global_qualified_name(const Node& n);

// Is `scope` the one of a concept's template parameters?
bool scope_of_a_concept(const Scope* scope);
void apply_global_qualifier(const SymbolTable& st, const Node& name_node,
                            LookupRequest& req);

// Resolve a written class-template-id by the primary's registry frame,
// including defaults and enclosing instance identity for member templates.
const Declaration* class_template_instance_decl(const Node& written,
                                                const Declaration* primary);

// The type `written` names, through aliases and through alias templates with
// arguments: `bool_constant<true>` is `integral_constant<bool, true>`. `keep` owns
// what the expansion of an alias template makes.
const Node* written_class(const Node& written, NodePtr& keep);
