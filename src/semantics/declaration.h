#pragma once

#include "lexer/source_location.h"
#include "parser/ast.h"
#include "semantics/module_id.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

struct Node;
struct Scope;
struct TuSet;
struct FunctionUnits;
class SymbolTable;

// What category a declaration falls into for lookup purposes. This is the
// minimum set step 6 needs to populate; the trailing entries are reserved
// so future passes (member-access, templates, concepts) plug in without
// touching the enum's existing values.
enum class DeclKind {
    Variable,         // local, parameter, namespace-scope variable
    Function,         // free function or member function
    Type,             // struct / class / enum / typedef / using-alias
    Namespace,
    // Reserved for future steps. Lookup does not yet produce these.
    Concept,
    TemplateParam,
    TypeAlias,
    Enumerator,
};

// An owning Node pointer that DEEP-COPIES when the owner is copied — the
// one member type that keeps `Declaration`'s implicit copy complete.
// `std::unique_ptr` is move-only, so a Declaration holding one had no copy
// at all, and the one site that needed to duplicate a Declaration (the
// per-instance closure body, `clone_body_scopes` in instantiate_closures.cpp) copied
// a HAND-PICKED field list and silently dropped the rest (`enumerator_value`:
// a local unscoped enum read 0 in every instance lambda). With this type the
// copy is `= default` and complete by construction, exactly as
// `copy_node_payload` is for Node (#472): a field added to Declaration is
// copied without anyone having to remember it. Same interface as
// `std::unique_ptr<Node>` (get / bool / reset / `->` / move-assign from a
// NodePtr), so no consumer changes.
struct OwnedNode : std::unique_ptr<Node> {
    OwnedNode() = default;
    OwnedNode(std::unique_ptr<Node>&& p) noexcept   // NOLINT: implicit
        : std::unique_ptr<Node>(std::move(p)) {}
    OwnedNode(const OwnedNode& o) {
        if (o) reset(deep_copy(*o).release());
    }
    OwnedNode(OwnedNode&&) noexcept = default;
    OwnedNode& operator=(const OwnedNode& o) {
        if (this == &o) return *this;
        if (o) {
            reset(deep_copy(*o).release());
        } else {
            reset();
        }
        return *this;
    }
    OwnedNode& operator=(OwnedNode&&) noexcept = default;
    OwnedNode& operator=(std::unique_ptr<Node>&& p) noexcept {
        reset(p.release());
        return *this;
    }
};

// A declaration's associated constraints ([temp.constr.decl]/3), as the
// roots of its two LIVE clauses: `head` — the template head's `requires`
// clause, which also carries the `C<T>` atoms of its type-constraints
// (or a concept's body) — and `trailing`, the `requires` clause after a
// function declarator. They are conjoined in that order. Either may be
// null; both null means unconstrained. Never conjoin them into a new
// tree: evaluate and normalise them through `evaluate_associated_
// constraints` / `is_more_constrained` (constraint.h), which read both.
struct AssociatedConstraints {
    const Node* head = nullptr;
    const Node* trailing = nullptr;
    explicit operator bool() const { return head || trailing; }
    // The first root, for a diagnostic location.
    const Node* first() const { return head ? head : trailing; }
};

// Canonical record of "what was declared, where, of what kind." The fields
// at the top are the active step-6 surface; the placeholder block at the
// bottom holds the hooks for modules and templates that we want
// pre-positioned but unused for now.
struct Declaration {
    std::string_view name;
    DeclKind kind = DeclKind::Variable;
    Scope* owning_scope = nullptr;        // scope where this name lives
    const Node* ast_node = nullptr;       // back-pointer to the AST
    SourceLocation location{};

    // Scope this declaration *introduces* (namespace body, class body,
    // function body, ...). null for declarations that don't open a scope.
    Scope* introduced_scope = nullptr;

    // #1779 / #1759 — for a NAMESPACE-scope declaration registered by the
    // initial scope build of a `--program` link: the TUs that declare
    // this NAME in this scope (SymbolTable-owned, shared by every
    // Declaration of the bucket). Lookup from TU t hides this
    // declaration when t is not in the set: it then belongs to other TUs
    // only, and reaches TU t at link time, never by name. Null (every
    // single-TU run, every later-synthesised declaration) = no filter.
    const TuSet* ns_name_tus = nullptr;
    // For a function with overloads from several units: which of them declare IT, and where. `ns_name_tus` is its set.
    const FunctionUnits* units = nullptr;

    // #798 — TU-locality under `--program`. Nonzero means "this name is
    // visible ONLY to translation unit N" (N = `NodePayload::tu_index`):
    // an unnamed-namespace member, a namespace-scope `static`, or a
    // namespace alias. `--program` merges every TU's declarations into
    // ONE scope tree, so without this tag TU 2's `helper` and TU 5's
    // `helper` land in the same bucket and overload resolution picks
    // whichever came first — a silent cross-TU miscompile. Lookup drops
    // a tagged Declaration whenever the asking TU is a DIFFERENT nonzero
    // TU; zero on either side means "no TU distinction known", and the
    // filter stands down (single-TU runs never set it at all).
    std::uint32_t tu_local_index = 0;
    // #2612 — the `tu_order` of this entity's FIRST declaration, kept
    // when `ast_node` is re-pointed at a LATER one (scope_builder.cpp:
    // a forward-declared class at its body, an `extern` variable at its
    // definition). The point of declaration is the first declaration's
    // ([basic.scope.pdecl]), so lookup.cpp `declared_in_block_after`
    // reads this before `ast_node->tu_order`. 0 = never re-pointed (or
    // the first declaration was unstamped): `ast_node`'s own order.
    std::uint32_t first_decl_order = 0;

    // #956 — this Declaration came from a pure `extern T g;`, i.e. a
    // declaration that is NOT a definition ([basic.def]/1). Set only
    // at namespace / global scope, and cleared the moment the
    // matching definition is seen: `register_var_decl` re-points this
    // same Declaration's `ast_node` at the defining VarDecl instead
    // of registering a second one, because the two spellings name ONE
    // entity ([basic.link]/6). Without the merge every reference
    // found two candidates and lowered to a Placeholder.
    bool is_extern_decl = false;

    // --- Module-aware placeholders. ---
    // Defaults give the legacy "non-module" behaviour; lookup ignores them
    // until step 8 wires module visibility into the dispatch.
    ModuleId module{};
    bool is_exported = false;
    bool is_imported = false;             // brought in by `import`
    bool is_using_decl = false;           // brought in by `using foo::bar`

    // --- Template-aware placeholders. ---
    // Step 9+ uses these to implement two-phase / dependent-name lookup.
    bool is_dependent = false;
    bool is_template = false;
    // Slice 7: true when this declaration was produced by the
    // instantiator (template specialization, e.g. `identity<int>`).
    // Used by the overload picker to break ties in favour of user-
    // written concrete declarations over auto-generated ones.
    // Written language/storage linkage, recorded by the scope builder.
    // Same-namespace redeclarations may inherit C linkage from this entry.
    bool has_c_language_linkage = false;
    bool has_internal_linkage = false;
    bool is_specialization = false;
    // A static data member or member function of a class template: the
    // declarations that explicitly specialise it for one instance, `template
    // <> const int R<int>::P::n = 9;` (VarDecl and FuncDef nodes). That
    // instance's value is theirs, not the initialiser or the body here.
    std::vector<const Node*> member_specializations;
    // C++ `explicit` specifier on conversion operators / single-arg
    // ctors. When true, this Declaration is excluded from the
    // implicit-conversion overload path (`user_defined_conversion`
    // skips it). It still participates in explicit-cast contexts
    // like `static_cast<T>(obj)` — those don't reach this flag.
    bool is_explicit = false;
    // B5 marker: mirrors `Node::is_noexcept` for the function-shape
    // declaration this Declaration refers to. Set by scope_builder
    // when a non-throwing exception specification was consumed by
    // the parser. Threaded into `ir::Function::is_noexcept` so the
    // tree interpreter can call terminate when a `PendingException`
    // escapes a function marked `noexcept`.
    bool is_noexcept = false;
    // Set on Declarations that scope_builder synthesised for the
    // compiler-builtin prelude (`__builtin_va_list`,
    // `__builtin_va_start`, `__builtin_coro_promise`, etc.). Hidden
    // from `dump_symbols` output so injected names don't bloat
    // golden files; ordinary lookup still finds them.
    bool is_compiler_builtin = false;

    // C++26 reflection — Tier 5 modifier predicates and Tier 14
    // access-context machinery read these. Scope-builder hoists
    // them from `DeclModifierList` siblings (`static`, `virtual`,
    // `inline`, `constexpr`, `consteval`, `constinit`, `mutable`)
    // and from class-body access markers (`public:` / `private:`
    // / `protected:`).
    bool is_virtual = false;
    bool is_pure_virtual = false;           // `= 0` on a virtual method
    // C9 / P2573 — `= delete` or `= delete("reason")` on a function
    // declaration. `is_deleted` is the structural flag; the optional
    // explanatory string is mirrored from `Node::deleted_reason`.
    // The picker (or its caller) surfaces the reason in the
    // "deleted function selected" diagnostic.
    bool is_deleted = false;
    // A template with a specialisation in the program (`SymbolTable::
    // specializations_of`), whose members may be others than the ones here.
    bool has_specialization = false;
    std::string_view deleted_reason;
    bool is_static_member = false;          // `static` member of a class
    bool is_static_local = false;           // `static`/`thread_local` local
                                             // variable, or a block-scope
                                             // `extern` one (function/block
                                             // scope) — outlives the frame:
                                             // NOT automatic storage
    bool is_mutable_member = false;         // `mutable` data member
    bool is_inline = false;
    bool is_constexpr = false;
    bool is_consteval = false;
    bool is_constinit = false;
    bool is_const_method = false;           // cv `const` on a member function
    bool is_final_member = false;           // `final` on a virtual override
    bool is_override = false;               // `override` on a virtual method
    bool is_implicit_instance = false;      // a variable template's object that
                                             // only its uses define ([temp.inst]/7)
    enum class Access {
        Unspecified,     // Not a class member, or no access keyword applies.
        Public,
        Private,
        Protected,
    };
    Access access = Access::Unspecified;

    // Borrowed pointers to `AttributeList` AST nodes attached to
    // this declaration's modifier prefix (`[[deprecated(...)]] int
    // f();`). C++26 reflection Tier 15 (`annotations_of`) reads
    // these to surface attribute / annotation arguments as
    // reflections. The pointers live inside the source AST owned
    // by the parser; valid for the SymbolTable's lifetime.
    std::vector<const Node*> annotations;
    // C++26 / P2900 (C2) — borrowed pointers to `ContractClause` AST
    // children of this Declaration's FuncDef / FuncDecl. Populated by
    // scope-builder. IR lowering reads them at function-entry (`pre`)
    // and at every `return` site (`post`) to emit the violation
    // checks. Pointers stay valid for the SymbolTable's lifetime.
    std::vector<const Node*> contract_clauses;
    // C++26 / P2900 — scope holding the `post(r: cond)` result-name
    // binding(s) for this Declaration. Null unless at least one
    // post clause uses the result-name form. Stored separately from
    // `introduced_scope` because the result-name's lookup window is
    // restricted to the cond expression — not the function body.
    Scope* contract_post_scope = nullptr;
    // For `DeclKind::Enumerator` there is NO stored value (n1, #1607):
    // the one that lived here was filled at scope-build time — before
    // any substitution and before names are pinned — by a literal-only
    // fold, so `enum { K = sizeof(T) }` read 0 in every instance and
    // `enum { A = 1 << 3, B }` read A == 0, B == 1, silently. The value
    // is ASKED of `semantics::enumerator_value` (fold_constants.h), the
    // one folder, which answers "no value" instead of guessing.
    // For `DeclKind::Enumerator`, the EnumDecl node that declares it.
    // Recorded eagerly by scope-builder because an *unscoped* enum
    // drops its enumerators straight into the enclosing scope, so the
    // EnumDecl can't be recovered by walking `owning_scope`: the
    // global scope carries no `ast_node` at all, and a class scope's
    // `ast_node` keeps its members under a ClassBody child rather
    // than as direct children. `type_slot_of_enumerator` needs it to
    // synthesise the enum's own type for template-argument deduction
    // (CB-60).
    const Node* enum_decl_node = nullptr;
    // For `DeclKind::Enumerator`, the enum TYPE's own Declaration —
    // the Type decl scope-builder files for the EnumDecl's name. Same
    // reason as `enum_decl_node` above, one level up: the enum type
    // is not recoverable from `owning_scope` for either flavour (a
    // SCOPED enum's introduced scope carries no `owning_decl`, and an
    // UNSCOPED enumerator's `owning_scope` is the ENCLOSING scope,
    // whose `owning_decl` is a different entity). Null for an
    // unnamed enum, which has no type name to spell. #1192.
    const Declaration* enum_type_decl = nullptr;

    // Monotonic creation index set by `SymbolTable::make_declaration`
    // / `make_specialization`. Used as a deterministic tie-break in
    // dump output when two declarations share the same source
    // location — heap-pointer tie-breaks drift between runs as the
    // allocator's addresses shift.
    std::uint32_t creation_order = 0;
    // The search that has put this one into its result (`append_unseen`, lookup.cpp).
    mutable std::uint32_t found_by_search = 0;
    // When `is_template == true`, back-pointer to the wrapping
    // `TemplateDecl` AST node. The overload picker reads this to
    // run argument deduction without re-traversing the AST. Null
    // for non-templates and for instantiated specializations.
    const Node* template_decl_node = nullptr;

    // For user-written specialisations (explicit `template<> struct
    // Box<int>` / `template<> int f<int>(...)` — or later, partial
    // class specs): back-pointer to the primary template's
    // Declaration. Null for primary templates and for auto-generated
    // instantiation specializations (those use `is_specialization`
    // without `specialization_of`).
    Declaration* specialization_of = nullptr;
    // The TemplateArgList of the specialisation's head (the `<int>`
    // in `Box<int>` / `f<int>`). Used by `select_specialization` to
    // match against requested template arguments. Null for primary
    // templates.
    const Node* specialization_args = nullptr;

    // For declarations whose type doesn't sit on `ast_node`'s
    // children[0] (structured-binding names, future deduced-auto
    // bindings, etc.), this owns a synthesised Type subtree. When
    // set, `type_slot_of` returns it in preference to the ast_node
    // path. The Declaration owns this storage.
    OwnedNode synthesized_type;

    // C++20 concepts: WHERE the constraint expressions attached to
    // this declaration live in the AST — each holder is the node whose
    // child slot holds a root. `constraint_holder` is the HEAD: the
    // template-level `template<…> requires <Expr>` RequiresClause
    // (root = child 0; the scope builder writes the `C<T>` atoms of
    // the type-constraints `template<C T>` / `template<C auto V>` into
    // it, #2715) or the `ConceptDecl` itself (root = child 1, the
    // concept's body). `trailing_constraint_holder` is the trailing
    // RequiresClause after a function declarator (root = child 0). It
    // stays ON the declarator, where name lookup sees the function
    // parameters ([basic.scope.param]: `int f(T x) requires
    // (sizeof(x) > 4)`) — never move or copy it into the head (#2715
    // an earlier draft did: `x` then bound to nothing, or to a global `x`).
    // Either is null when that clause is absent. Nothing owns a
    // constraint COPY: a copy lives outside the tree resolve_names
    // walks, its `T` is never marked dependent, and its non-concept
    // atoms fell open (an earlier draft of #2715).
    //
    // The ROOTS are never cached: `associated_constraints()` reads
    // them out of the holders' slots on every call. Fold passes replace expression
    // nodes in their parent's slot (`fold_variable_templates` turns
    // `std::is_pointer_v<T>` into a fresh node, `fold_intrinsics` a
    // `__is_pointer(int)` call into a literal), and the root of a
    // clause is exactly such an expression; a cached `const Node*` to
    // it dangled the moment a pass freed it (CB-213, and a heap-use-
    // after-free in `pick_best` on a non-template member of a class
    // template whose clause is `std::is_xxx_v<T>`). The holder is a
    // structural node no fold replaces, so reading through it is
    // valid across every rewriting pass by construction — there is
    // nothing to re-bind after one.
    const Node* constraint_holder = nullptr;
    const Node* trailing_constraint_holder = nullptr;

    // The associated constraints — the ONE answer to "what constrains
    // this declaration" (#1052): the head root and the trailing root,
    // read through the two holders. Every consumer conjoins them, head
    // first, through constraint.h's `evaluate_associated_constraints` /
    // `is_more_constrained`; both null = unconstrained.
    AssociatedConstraints associated_constraints() const;

    // Direct base classes for `DeclKind::Type` records that represent
    // class / struct declarations with a `: base, base, ...` clause.
    // Populated by `scope_builder` after the BaseSpec children of the
    // ClassDecl are resolved through ordinary lookup. Unresolvable
    // bases (forward refs, dependent template params, etc.) leave a
    // null entry — callers should skip nulls. Used by
    // `is_derived_from` for B5 catch matching and for
    // derived-to-base argument conversion in overload resolution.
    std::vector<Declaration*> bases;

    // Hidden-friend functions declared inline inside the class body.
    // [class.friend]/9: these are invisible to ordinary lookup and
    // findable only through ADL on a class for which the friend was
    // declared. Populated for `DeclKind::Type` class declarations by
    // scope_builder when it sees `friend <function-decl-or-def>`
    // inside the ClassBody. `adl_lookup_functions` consults this list
    // when an argument's type names this class as an associated
    // class.
    std::vector<Declaration*> hidden_friends;

    // C++17 explicit class-template argument deduction guides
    // attached to a class-template primary. Each entry is the
    // `DeductionGuide` AST node parsed by the `deduction-guide` rule
    // — owned by the AST, so the Declaration only stores back-
    // pointers. `apply_ctad` walks this list when picking template
    // args for `Tmpl name{…}` / `Tmpl name(…)` shapes.
    std::vector<const Node*> deduction_guides;

    // B3 (coroutines): true when this function's body contains any
    // `co_await` / `co_yield` / `co_return` (recursive search, NOT
    // descending into nested lambdas). Set by scope_builder after
    // the body is folded. Coroutine bodies undergo a separate
    // ramp + dispatcher rewrite in `lower_coroutines`.
    bool is_coroutine = false;
    // c6f5 — a closure class `__lambda_N` that `lower_lambdas` hoisted
    // from a lambda inside a template PATTERN, every one of whose
    // instantiations got its own per-instance closure `__lambda_N_M`
    // (`synthesize_pack_capture_closures`), and that no live code
    // constructs any more: it is a [temp.inst]/3 pattern body exactly
    // like the primary it came from, merely not wrapped in a
    // TemplateDecl. Set ONLY by `mark_superseded_pattern_closures`
    // (instantiate_closures.cpp) right before lowering; the lowerer then
    // treats it the way it treats any uninstantiated primary — no
    // `ir::Class`, no member Functions.
    bool superseded_pattern_closure = false;
    // A function that a friend declaration in a class body declares here: with no other
    // declaration in its namespace, only the objects of that class find it.
    bool declared_as_friend = false;
    // Resolved `std::coroutine_traits<R, Args…>::promise_type` for a
    // coroutine function. Owned NodePtr (typically a NameRef /
    // QualifiedName / TemplateId). Null when `is_coroutine` is false
    // or resolution failed (the resolver leaves a diagnostic).
    OwnedNode promise_type_node;
};

inline AssociatedConstraints Declaration::associated_constraints() const {
    AssociatedConstraints out;
    if (constraint_holder) {
        const std::size_t slot =
            constraint_holder->kind == NodeKind::ConceptDecl ? 1 : 0;
        if (constraint_holder->children.size() > slot)
            out.head = constraint_holder->children[slot].get();
    }
    if (trailing_constraint_holder
        && !trailing_constraint_holder->children.empty())
        out.trailing = trailing_constraint_holder->children[0].get();
    return out;
}

// The LINK half of the copy contract (the `OwnedNode` comment above): a
// copied Declaration still points where its source pointed, and a caller
// that duplicates a whole region — a body's Scopes, Declarations and AST
// together (`SymbolTable::clone_declaration`, `clone_body_scopes`) — must
// move every link that points INTO that region onto its twin. This is the
// one list of those links. `node` / `scope` map a pointer into the
// region to its copy and return any other pointer unchanged; `decl` maps
// a Declaration of the region to its twin and answers null for any other
// (the link is then kept as it is). The
// identity fields (`owning_scope`, `ast_node`, `creation_order`) are the
// cloner's, not this function's. The Declaration's OWN owned subtree
// (`synthesized_type`) is copied with it and needs no link.
template <class NodeMap, class DeclMap, class ScopeMap>
void remap_declaration_links(Declaration& d, const Declaration& src,
                             NodeMap&& node, DeclMap&& decl,
                             ScopeMap&& scope) {
    // A field added to Declaration changes this size: if it is a
    // pointer (Node / Declaration / Scope, or a container of them), map
    // it below; either way update the number. The copy itself is
    // already complete (`= default`); only the links need this list.
    // A HOST-toolchain layout check (clang / gcc, LP64 — libc++ and
    // libstdc++ agree on every member type here): cpplet compiling its
    // own src/ lays the struct out over its own std/, so the number
    // means nothing there and the check is compiled out.
#if defined(__clang__) || defined(__GNUC__)
    static_assert(sizeof(void*) != 8 || sizeof(Declaration) == 424,
                  "Declaration changed: map its new link fields in "
                  "remap_declaration_links, then update this size");
#endif
    d.introduced_scope = scope(src.introduced_scope);
    d.contract_post_scope = scope(src.contract_post_scope);
    for (auto& p : d.annotations) p = node(p);
    for (auto& p : d.contract_clauses) p = node(p);
    d.enum_decl_node = node(src.enum_decl_node);
    if (Declaration* t = decl(src.enum_type_decl)) d.enum_type_decl = t;
    d.template_decl_node = node(src.template_decl_node);
    if (Declaration* t = decl(src.specialization_of)) {
        d.specialization_of = t;
    }
    d.specialization_args = node(src.specialization_args);
    d.constraint_holder = node(src.constraint_holder);
    d.trailing_constraint_holder = node(src.trailing_constraint_holder);
    for (auto& p : d.bases) {
        if (Declaration* t = decl(p)) p = t;
    }
    for (auto& p : d.hidden_friends) {
        if (Declaration* t = decl(p)) p = t;
    }
    for (auto& p : d.deduction_guides) p = node(p);
    for (auto& p : d.member_specializations) p = node(p);
}

const char* decl_kind_name(DeclKind kind);

// #798 — may translation unit `tu` see `d`? False only when BOTH sides
// name a TU and they differ: `tu == 0` is "the asker has no TU context"
// (every single-TU run, and any caller that couldn't supply one) and
// `d->tu_local_index == 0` is "not a TU-local declaration". Both are
// deliberate stand-downs — this predicate may hide a name, so it must
// never fire on a guess. Used by name lookup and by every scope_builder
// site that coalesces a declaration with an existing same-named one.
inline bool decl_visible_in_tu(const Declaration* d, std::uint32_t tu) {
    return !d || tu == 0 || d->tu_local_index == 0
           || d->tu_local_index == tu;
}

// The class-key a type Declaration was introduced with. `None` for
// everything that is not a class-head definition: enums, aliases,
// builtin types (whose reflection entry has no Declaration at all),
// and every non-type declaration.
enum class ClassKey : std::uint8_t { None, Class, Struct, Union };

// Semantic query for a declaration's class-key.
//
// This is the ONE place allowed to recover the class-key from the AST
// back-pointer. Consumers must not re-derive it from
// `ast_node->keyword_id`: the two reflection dispatchers (the AST fold
// in intrinsics.cpp and the runtime one in backends/interp_ops.cpp)
// have to agree, and the backend must not read parser AST shape at all
// (#290). Null-safe: a null `d` or a declaration whose `ast_node` is
// not a ClassDecl answers `None`.
ClassKey class_key_of(const Declaration* d);

// Returns true when `derived` is the same class as `base` or
// inherits transitively from it through any path in its `bases`
// chain. Walks the graph defensively (skips nulls, treats cycles as
// non-derivation). Callers pass class Declarations; behaviour on
// non-class Declarations is undefined-but-safe (returns false).
bool is_derived_from(const Declaration* derived, const Declaration* base);
