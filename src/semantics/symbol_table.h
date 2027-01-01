#pragma once

#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "target/target.h"

#include <functional>
#include <iosfwd>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Owns the scope tree and every declaration. Constructed and populated by
// `ScopeBuilder`; consulted by `lookup()` and `Resolver`. Callers should
// not poke at the `scopes_` / `decls_` vectors directly — they exist for
// ownership, not as a public API.
class InstanceRegistry;
struct ObjectCallRequestQueue;
namespace semantics { class AstLayoutCache; class FoldMapCache; }

// Which scope a node opens. Every walk over the tree asks at every scope of the program, so the table is one array
// searched from the place its key names (`std::unordered_map` read three cache lines for one answer).
// CB-215: the key is address AND serial: a freed Node leaves its entry behind, and a new Node at the same address has
// another serial. An entry is never taken out: `scope == nullptr` says that nothing is bound.
class NodeScopeTable {
public:
    Scope* find(const Node* n) const {
        if (!n) return of_null_;
        if (entries_.empty()) return nullptr;
        const Entry& e = entries_[place(n)];
        return e.node ? e.scope : nullptr;
    }
    void set(const Node* n, Scope* s) {
        if (!n) { of_null_ = s; return; }
        if (used_ * 2 >= entries_.size()) grow();
        Entry& e = entries_[place(n)];
        if (!e.node) {
            e.node = n;
            e.serial = n->serial;
            ++used_;
        }
        e.scope = s;
    }

private:
    struct Entry {
        const Node* node = nullptr;
        std::uint64_t serial = 0;
        Scope* scope = nullptr;
    };
    static std::size_t start(std::uint64_t serial) {
        return static_cast<std::size_t>((serial * 0x9E3779B97F4A7C15ull) >> 32);
    }
    // The entry of `n`, or the empty one where it belongs. At least half of the entries are empty.
    std::size_t place(const Node* n) const {
        const std::size_t mask = entries_.size() - 1;
        std::size_t i = start(n->serial) & mask;
        while (entries_[i].node && (entries_[i].serial != n->serial || entries_[i].node != n)) i = (i + 1) & mask;
        return i;
    }
    void grow();

    std::vector<Entry> entries_;   // a power of two, or none
    std::size_t used_ = 0;
    Scope* of_null_ = nullptr;
};

class SymbolTable {
public:
    // T2 (#2300) — a SymbolTable is the semantics compilation context, so
    // it is built FROM the compilation's target (no default: an embedder
    // names `target::default_target()` itself, as it does for
    // `lower_to_ir`), and every semantic pass reads the target from here
    // (or from a context the pass built from here) — there is no
    // process-wide target. Neither copyable nor movable.
    explicit SymbolTable(const target::Target& t);
    SymbolTable(const SymbolTable&) = delete;
    SymbolTable& operator=(const SymbolTable&) = delete;

    // Not `target()`: a member named like the namespace `target` is what
    // cpplet's own qualified lookup still trips on (a nested-name-specifier
    // `target::` inside the class finds the member function), and this TU
    // is self-interpreted.
    const target::TargetInfo& target_info() const { return target_.info; }
    // Does the program declare a function with an explicit object parameter
    // (`int f(this X& self)`)? Asked before each call is read for one.
    bool has_explicit_object_functions() const { return has_explicit_object_functions_; }
    void note_explicit_object_function() { has_explicit_object_functions_ = true; }
    // Is there a generic lambda whose closure converts to a pointer to a function?
    bool has_generic_closures_as_pointers() const { return has_generic_closures_as_pointers_; }
    void note_generic_closure_as_pointer() { has_generic_closures_as_pointers_ = true; }
    // The names of static member functions that the program reads through an object without a call
    // (`name_functions_of_objects`, overload.h); hardly ever one.
    std::unordered_set<std::string_view> functions_of_objects;
    // #2300 T4 — the target's C++ ABI: the ONE record layout engine and
    // the member-pointer representation (target/cxx_abi.h).
    const target::CXXABI& cxx_abi() const { return target_.cxx_abi(); }
    // #2300 T4 — the AST's record descriptions and their ABI layouts for
    // this table's target, keyed by class Declaration
    // (semantics/ast_layout.cpp; built on first use).
    semantics::AstLayoutCache& ast_layout_cache() const;

    // c6f4b — the pipeline's instance registry, READ-ONLY and
    // non-owning, for the one inference path that has no registry
    // parameter of its own: the registry-key reduction of a `decltype`
    // template argument (instantiate_aliases.cpp `try_reduce_decltype_arg`,
    // reached through the key hook). A call through an object of class
    // type there (`decltype(ranges::begin(declval<V&>()))`) is typed by
    // the `operator()` specialisation the resolver ALREADY filed
    // (`find_existing_instance`) — a lookup, never a request, so the
    // key engine still has no door through which it could file one
    // (C-5a). Installed by `Compiler::run_pipeline` for the registry's
    // lifetime; null everywhere else (the answer is then "untyped").
    const InstanceRegistry* instance_registry() const {
        return instance_registry_;
    }
    void set_instance_registry(const InstanceRegistry* r) {
        instance_registry_ = r;
    }

    // The functions a walk of `resolve_overloads` left with nothing open, by the serial of
    // their node, and the fingerprint of the tree then.
    std::unordered_map<std::uint64_t, std::uint64_t>& settled_functions() { return settled_functions_; }

    // #3296 — the TU root's collected fold maps
    // (fold_variable_templates.h `FoldMapWindow`), held only while a pass
    // that opened a window runs. Null until the first window.
    std::shared_ptr<semantics::FoldMapCache>& fold_map_cache() {
        return fold_map_cache_;
    }

    // #1618 — the DEFERRED request door of the object-call inference
    // arm (overload_selection.cpp `call_operator_for_object_call`): a call
    // through an object of class type whose `operator()` winner is a
    // member TEMPLATE with a fully concrete deduced key and no filed
    // instance (`decltype(ranges::begin(declval<vector<int>&>()))`
    // reached through an alias template nothing else calls) is
    // RECORDED here, never materialised by inference; the resolve
    // fixpoint files it through the ONE request path
    // (`drain_object_call_requests` -> `instantiate_on_demand`) at a
    // point where no walk is iterating the registry. Owned here so its
    // lifetime is the table's (shared_ptr: the type is complete only
    // in overload_selection.cpp).
    std::shared_ptr<ObjectCallRequestQueue>& object_call_requests() {
        return object_call_requests_;
    }

    Scope& root() { return *root_; }
    const Scope& root() const { return *root_; }

    // #3138 — the translation unit's AST root `build_scopes` built this
    // table from (the root SCOPE has no `ast_node`: binding one would
    // change every walk that reads a scope's back-pointer). Read by
    // instantiate_members.cpp's member-class-specialisation guard, which can be
    // asked before any pass that is handed the root has run.
    const Node* tu_root() const { return tu_root_; }
    void set_tu_root(const Node* r) { tu_root_ = r; }

    // Used by the builder. The returned pointer stays valid for the
    // lifetime of the SymbolTable; we never resize-without-warning.
    Scope* make_scope(ScopeKind kind, Scope* parent, const Node* ast_node);
    Declaration* make_declaration(std::string_view name,
                                  DeclKind kind,
                                  Scope* owning_scope,
                                  const Node* ast_node);
    // A region copy's duplicates (the per-instance closure body,
    // instantiate_closures.cpp `clone_body_scopes`): the WHOLE struct is copied —
    // complete by construction, never a field list — and only the
    // identity is new: `parent` / `owning_scope`, `ast_node`, a fresh
    // `creation_order`, empty `children` / `by_name` on a scope, and the
    // Declaration filed in its owning scope's bucket as
    // `make_declaration` files it. The source's LINKS still point into
    // the source region; the caller moves them with
    // `remap_scope_links` / `remap_declaration_links` once every twin
    // exists.
    // #1779 / #1759 — TU-scoped namespace names under `--program`. On
    // only while build_scopes registers the merged tree of a multi-TU
    // link (compiler.cpp): every namespace-scope registration then notes
    // which TU declared the name (`Declaration::ns_name_tus`), and lookup
    // hides a declaration from a TU that does not declare its name.
    // `shared` are the merged tree's nodes that stand for SEVERAL TUs'
    // definitions (the ProgramMerger dropped the other TUs' identical
    // copies): a name registered from one of them is declared by the
    // node's own TU and by every TU whose copy was dropped.
    // `dropped` is the merger's other record: `<namespace path>::<name>`
    // -> the TUs whose copy of such a definition the merge dropped.
    void begin_tu_name_tracking(
        SharedNodeTus shared,
        std::unordered_map<std::string, std::vector<std::uint32_t>> dropped) {
        track_tu_names_ = true;
        tu_shared_nodes_ = std::move(shared);
        tu_dropped_names_ = std::move(dropped);
    }
    // The units whose copy of `n` the merge dropped, or null.
    const std::vector<std::uint32_t>* units_sharing(const Node* n) const { return tu_shared_nodes_.find(n); }
    FunctionUnits* new_function_units() {
        function_units_.push_back(std::make_unique<FunctionUnits>());
        return function_units_.back().get();
    }
    void end_tu_name_tracking() {
        track_tu_names_ = false;
        tu_shared_nodes_.clear();
        tu_dropped_names_.clear();
    }
    // Note that `node`'s TU declares `name` in `s`; returns the name's
    // TU set, or null when `s` is not a tracked (shared namespace)
    // scope or tracking is off. Called by `make_declaration` and by
    // every scope_builder site that folds a redeclaration into an
    // existing Declaration instead of making one.
    // The classes with a base the scope builder could not name
    // (`struct A : pick<true>::type`): `name_bases_of_instances` does, once the
    // instance exists.
    std::vector<Declaration*> classes_with_unnamed_base;
    // The aliases that nothing can name (`aliases_nobody_names`), once the instantiator has asked.
    std::optional<std::unordered_set<const Node*>> unnamed_aliases;

    const TuSet* note_tu_declares(Scope* s, std::string_view name,
                                  const Node* node);
    // `d` turned out TU-LOCAL after `make_declaration` noted it (a
    // namespace-scope `static`, a namespace alias): an internal-linkage
    // entity declares nothing another TU's same-named entity could be,
    // so its TU no longer declares the NAME through it. Lookup keeps
    // `d` itself visible to its own TU through `tu_local_index`.
    void unnote_tu_declares(Declaration* d);
    const std::vector<std::uint32_t>* tus_dropping(const Scope& s, std::string_view name) const;
    // #1837 — true when `n` stands for SEVERAL TUs' definitions: the
    // ProgramMerger kept it and dropped another TU's identical copy
    // (`shared_nodes`, handed over by `begin_tu_name_tracking`). False
    // outside tracking. A node that is not shared belongs to its own
    // TU's definition alone; a shared one is declared by exactly the TUs
    // that held a copy of it (`note_tu_declares`), never by every TU.
    bool tu_node_is_shared(const Node* n) const {
        return tu_shared_nodes_.find(n) != nullptr;
    }
    // Stamp directive `index` of `s->using_directives` with `node`'s TU.
    void note_tu_directive(Scope* s, std::size_t index, const Node* node);

    Scope* clone_scope(const Scope& src, Scope* parent,
                       const Node* ast_node);
    Declaration* clone_declaration(const Declaration& src,
                                   Scope* owning_scope,
                                   const Node* ast_node);

    // Index that lets the resolver navigate "this scope-introducing AST
    // node corresponds to that Scope". Used to keep the resolver's
    // scope-stack walk fast (no AST search).
    void bind_node_scope(const Node* ast_node, Scope* scope);
    Scope* scope_for(const Node* ast_node) const {
        // Asked for every node each walk visits: a node never bound has no entry.
        return ast_node && !ast_node->scope_bound ? nullptr : node_scopes_.find(ast_node);
    }
    // Erase any prior binding. Use right after allocating a Node to
    // defend against Apple's libmalloc-style address reuse leaving
    // stale `scope_for` entries from a freed Node at the same
    // address. CB-215.
    void unbind_node_scope(const Node* ast_node);
    // #2244 — the caller is about to free every node in `freed` (a
    // discarded `if constexpr` arm): unbind each one's scope (which nulls
    // a Scope's `ast_node` bound to it), and drop every Node link of every
    // Declaration pointing into it. One sweep over all declarations: call it
    // once for everything a pass frees.
    void forget_freed_nodes(const std::unordered_set<const Node*>& freed);

    // Intern a string into a per-table pool. Returns a `string_view`
    // backed by storage owned by the table — valid for the
    // SymbolTable's lifetime. Equal strings return the same view
    // (cheap dedup via unordered_set).
    //
    // Used by callers that need a stable name for a synthesized
    // declaration: conversion operators with composite/user types,
    // user-defined literal operators, future mangled-name aliases.
    std::string_view intern(std::string_view s);

    // Park an AST `Node` whose ownership we can't bury inside the
    // user's parse tree — typically scope_builder's compiler-builtin
    // injections (`__builtin_va_list`, etc.). The Node lives for the
    // SymbolTable's lifetime; callers receive a stable raw pointer.
    Node* adopt_synth_node(NodePtr node);
    // Measurement (the memory census): every node parked here.
    const std::vector<NodePtr>& synth_nodes() const { return synth_nodes_; }

    // #2791 — the definitions of variable-template SPECIALISATIONS that
    // name an OBJECT (`template<class T> int vt = 5;` — neither
    // `constexpr` nor `const`: `vt<int>` is an lvalue with one address,
    // [temp.pre]/1). `fold_variable_templates` declares each one when a
    // concrete use first meets it and parks its namespace-scope
    // `VarDecl` here, next to the TemplateDecl it belongs after
    // (`anchor`); `drain_var_template_objects` moves it into the tree at
    // a point where no walk is iterating the container.
    struct PendingVarTemplateObject {
        const Node* anchor = nullptr;
        NodePtr var_decl;
    };
    std::vector<PendingVarTemplateObject>& pending_var_template_objects() {
        return pending_var_template_objects_;
    }
    // Lowering has collected the tree's globals when it instantiates its own
    // templates; it asks to be told of an object declared after that (#2819).
    void set_late_object_sink(std::function<void(const Node& decl, Scope* scope)> f) {
        late_object_sink_ = std::move(f);
    }
    const std::function<void(const Node&, Scope*)>& late_object_sink() const {
        return late_object_sink_;
    }
    // True while `ir::lower_to_ir` runs: without a sink no new object may be
    // declared, so a use whose object does not exist yet keeps the value fold.
    bool var_template_objects_closed() const {
        return var_template_objects_closed_;
    }
    void set_var_template_objects_closed(bool v) {
        var_template_objects_closed_ = v;
    }
    // True once the resolve fixpoint has converged: every operator
    // expression the resolver will ever pin is pinned, so one that is
    // still unpinned is the BUILT-IN operator (deduce_operators.cpp
    // `enum_operands_reading` then answers the built-in reading).
    bool operator_pins_final() const { return operator_pins_final_; }
    void set_operator_pins_final(bool v) { operator_pins_final_ = v; }
    // True once some operator expression was left untyped for a user
    // `operator@` the resolver had not pinned yet: the fixpoint then runs
    // one more round under `operator_pins_final`, so an expression the
    // resolver gave the built-in operator after all is typed by it while
    // its uses can still be resolved.
    bool operator_typing_deferred() const { return operator_typing_deferred_; }
    void note_operator_typing_deferred() { operator_typing_deferred_ = true; }

    // A closure built for an instance captures an `auto` variable whose type
    // is not known yet: `resolve_capture_auto_types` walks the instances too.
    bool has_untyped_instance_capture() const { return untyped_instance_capture_; }
    void note_untyped_instance_capture() { untyped_instance_capture_ = true; }

    // #1397 — `lower_lambdas` records, for each closure class it hoists
    // out of a function body, the innermost Block node the lambda was
    // written in. `build_scopes` runs afterwards and turns each pair
    // into `Scope::lambda_enclosing` on the closure's class scope, which
    // is what lets an unqualified lookup from the hoisted `operator()`
    // body reach the enclosing block's declarations (a local enum's
    // enumerators, a local type, a `static`/`constexpr` local).
    void note_closure_block(const Node* closure_class, const Node* block) {
        closure_blocks_.emplace_back(closure_class, block);
    }
    // (Links: `expand_template_for` puts copies in the place of a block before the scopes are built.)
    const std::vector<std::pair<NodeLink, NodeLink>>&
    closure_blocks() const { return closure_blocks_; }

    // The scope that the lambda with the closure class `closure` is written in, as `build_scopes` met
    // it; null when that is not known. A lambda in a member initializer or a default argument is in no
    // block.
    void note_lambda_site(std::string_view closure, Scope* scope) { lambda_sites_[closure] = scope; }
    const std::unordered_map<std::string_view, Scope*>& lambda_sites() const { return lambda_sites_; }
    Scope* lambda_site(std::string_view closure) const {
        const auto site = lambda_sites_.find(closure);
        return site == lambda_sites_.end() ? nullptr : site->second;
    }

    // Make a Declaration for a template specialisation. Like
    // `make_declaration` but does NOT add the Decl to the owning
    // scope's name map — specialisations are looked up only through
    // their primary template's spec-list, never through ordinary
    // name lookup. The Decl is owned here.
    Declaration* make_specialization(std::string_view name,
                                      DeclKind kind,
                                      Scope* owning_scope,
                                      const Node* ast_node,
                                      Declaration* primary);

    // Specialisations registered against a primary template. Empty
    // vector if none. Callers walking this list typically need to
    // match each spec's `specialization_args` against a requested
    // template-arg list.
    const std::vector<Declaration*>& specializations_of(
        const Declaration* primary) const;

    // #2150 r3 — two kinds of declaration the scope builder SEES but
    // binds to no Declaration, recorded by their leaf name so a
    // completeness proof can tell its list is partial:
    //   - an out-of-line function definition (`int A::f(long a, int b
    //     = 2) { … }`, `int N::f(…) { … }`): [dcl.fct.default]/4,6 —
    //     its defaults ADD to the declaration's; nothing merges them;
    //   - a class-template specialisation whose head is QUALIFIED and
    //     joins no primary: since #3165 a qualifier naming a namespace or
    //     a class places the spec in that scope (`template<> struct
    //     N::X<int> { … };` is in `specializations_of(N::X)`), so this
    //     records one with a TemplateId among its qualifiers
    //     (`template<class T> struct A<T>::in<false, T> { … };`) or
    //     whose owner declares no matching primary.
    // `owner` is the scope the qualifier names (null when the scope
    // builder could not resolve it — then it may be any).
    struct OutOfLineFunction {
        const Node* fn = nullptr;
        const Scope* owner = nullptr;
    };
    void note_out_of_line_function(std::string_view leaf, const Node* fn,
                                   const Scope* owner);
    const std::vector<OutOfLineFunction>& out_of_line_functions_named(
        std::string_view leaf) const;
    const std::unordered_map<std::string, std::vector<OutOfLineFunction>>&
    out_of_line_functions() const { return out_of_line_functions_; }
    // The specialisation's argument list (`TemplateArgList`; null when
    // unreadable) is kept per leaf name.
    void note_qualified_specialization(std::string_view leaf,
                                       const Node* args, const Node* head);
    // The class name with its qualifier, `O<int>::M<char>`, that `args`, one of
    // `qualified_specializations_named`, is the argument list of.
    const Node* qualified_specialization_head(const Node* args) const;
    const std::vector<const Node*>& qualified_specializations_named(
        std::string_view leaf) const;

    // CB-211: instances of a class template, indexed by primary
    // Declaration. Separate from `specializations_of` because
    // user-written partial / explicit specs and implicit
    // instantiator instances serve different roles in the
    // resolver — only ADL (hidden-friend walk) needs the latter,
    // and the partial-spec picker would mis-match against an
    // instance's spelling. `register_instance` dedupes per
    // (primary, instance) pair; `instances_of` returns empty if
    // none.
    void register_instance(Declaration* primary, Declaration* instance);
    const std::vector<Declaration*>& instances_of(
        const Declaration* primary) const;

    // #1940 r2 — [temp.dep]/3: "In the definition of a class or class
    // template, the scope of a dependent base class is not examined
    // during unqualified name lookup". An instance's BaseSpec is
    // concrete (`B<int>`), so the fact lives on the PATTERN; the
    // instantiator records, per instance BaseSpec node, that the
    // pattern's base-specifier was dependent. The lowerer reads it
    // into `ir::Class::base_is_dependent`.
    void mark_dependent_base_spec(const Node* instance_base_spec);
    bool base_spec_was_dependent(const Node* base_spec) const;

    // #2188: scope building merges inherited template defaults into the
    // newest declaration. Record duplicate written defaults before that
    // provenance is lost; validate_redefinitions owns the diagnostic.
    void note_redefined_template_default(SourceLocation location) {
        redefined_template_defaults_.push_back(location);
    }
    const std::vector<SourceLocation>& redefined_template_defaults() const {
        return redefined_template_defaults_;
    }

    struct ConstraintLayoutRefusal {
        SourceLocation location;
        std::uint32_t tu_index = 0;
        std::string reason;
    };
    void note_constraint_layout_refusal(SourceLocation location, std::string reason, std::uint32_t tu_index) {
        for (const auto& old : constraint_layout_refusals_)
            if (old.location.line == location.line && old.location.column == location.column
                && old.tu_index == tu_index && old.reason == reason) return;
        constraint_layout_refusals_.push_back({location, tu_index, std::move(reason)});
    }
    const std::vector<ConstraintLayoutRefusal>& constraint_layout_refusals() const {
        return constraint_layout_refusals_;
    }
    void note_incompatible_template_parameters(SourceLocation location) {
        incompatible_template_parameters_.push_back(location);
    }
    const std::vector<SourceLocation>& incompatible_template_parameters() const {
        return incompatible_template_parameters_;
    }

    // What the scope builder finds wrong with the declaration of a template: a second definition, a
    // specialization in front of the template. validate_redefinitions says it.
    void note_ill_formed_template(SourceLocation location, std::string what) {
        ill_formed_templates_.emplace_back(location, std::move(what));
    }
    const std::vector<std::pair<SourceLocation, std::string>>& ill_formed_templates() const { return ill_formed_templates_; }

    // Bind / look up the primary template Declaration that owns a
    // given TemplateDecl AST node. Used by the instantiator to
    // locate the primary Declaration when given only the AST (e.g.
    // when a TemplateId reference is being materialised).
    void bind_template_decl(const Node* template_decl_ast,
                            Declaration* primary);
    Declaration* primary_for_template_decl(const Node* template_decl_ast) const;

    // C++26 reflection — per-module registry of `^^X` sites. Each
    // ReflectionExpr in the AST is assigned a unique int id; the
    // id indexes into `reflection_registry_` to recover the
    // reflected `Declaration*`. Used as the runtime payload of
    // `std::meta::info` when metafunctions need to dispatch on a
    // non-literal info (info passed through a variable / function
    // result). Compile-time folds still read `Node::resolved_decl`
    // off the source ReflectionExpr directly; the registry is
    // consulted only when the AST-fold path can't reach the
    // origin entity.
    //
    // `register_reflection(decl)` returns the id (0-based,
    // monotonic). Repeated registrations of the same Declaration
    // are deduped — same id returned.
    //
    // `reflection_lookup(id)` returns the Declaration* (or
    // nullptr for the "null reflection" id 0, used by sentinels).
    std::uint32_t register_reflection(const Declaration* decl);
    const Declaration* reflection_lookup(std::uint32_t id) const;
    std::size_t reflection_count() const { return reflection_registry_.size(); }

    // Builtin-type reflections (`^^int`, `^^bool`, …) don't carry a
    // `Declaration*`, so the registry maps them by a structural key
    // instead. The key composes the BuiltinType's KeywordId with its
    // `type_modifiers` bitmask (so `unsigned int` and plain `int` get
    // distinct ids). Returned ids share the same id space as
    // Declaration-backed reflections — `reflection_lookup` returns
    // `nullptr` for builtins, and downstream comparisons rely solely
    // on id equality.
    std::uint32_t register_builtin_reflection(std::uint32_t kw_id,
                                                std::uint32_t modifiers);

    // Pretty-print the scope tree as an indented S-expression — used by
    // `--dump-symbols` golden tests.
    void dump(std::ostream& out) const;

    // All Declarations owned by this table. Stable across calls —
    // new decls are appended via `make_decl` / `register_*` paths
    // and the underlying vector never shrinks. Used by post-pass
    // refreshers (CB-213 constraint_expr rebind after
    // `fold_variable_templates`) that need to iterate every
    // Declaration without going through the scope hierarchy.
    const std::vector<std::unique_ptr<Declaration>>& all_decls() const {
        return decls_;
    }

    // Those named `name`, `operator==` for one, in the same order. A program of 200 units has
    // hundreds of thousands of declarations and asks at every comparison of two enumerators.
    const std::vector<const Declaration*>& operators_named(std::string_view name) const;

    // Is a function named `name`, of any scope, declared with `auto` or `decltype(auto)` for its return type?
    bool has_function_of_deduced_type(std::string_view name) const;

    // #3152 — a `static` / `thread_local` VarDecl written directly in a
    // lambda's body -> its copy in the closure's `operator()`
    // (`lower_lambdas` copies the body, and only the copy is lowered).
    // A lambda nested in that body that names the variable without
    // capturing it ([expr.prim.lambda.capture]/7) holds the ORIGINAL's
    // Declaration; the lowering follows this map to the object the copy
    // declares.
    std::unordered_map<const Node*, const Node*> lambda_static_copy;

    // #1400 — the FuncDefs whose `auto` return `resolve_auto_types` replaced
    // by the deduced type. The deduction can drop the const a member takes
    // from its object (`auto& f(const H& h) { return h.a; }`), so a deduced
    // `C&` is no proof of a non-const referent.
    std::unordered_set<const Node*> deduced_returns;

    // The names that some class of the program declares `private` or `protected`, itself or by a
    // using-declaration, or inherits through a base that is not public: a member of any other
    // name is accessible everywhere. Only ever grows; written by `register_class_decl`'s walk.
    void note_non_public_member(std::string_view name) { non_public_names_.insert(name); }
    void note_unread_non_public_base() { unread_non_public_base_ = true; }
    bool may_be_inaccessible(std::string_view name) const {
        return !name.empty() && (unread_non_public_base_ || non_public_names_.count(name) != 0);
    }

    // The variable templates a specialisation of which is used as an object
    // somewhere (`&v<int>`, `const int& r = v<int>;`): their TemplateDecls, and
    // the names of those declared in a class or named by a head not looked up.
    std::unordered_set<const Node*> addressed_variable_templates;
    std::unordered_set<std::string_view> addressed_variable_template_names;

    // #3128 — the names of the variable templates declared in classes, and
    // how many reads of one through an object the resolver has re-spelled.
    std::unordered_set<std::string_view> member_variable_template_names;
    std::size_t member_variable_template_reads = 0;
    // `C<n>` with `std::integral_constant<int, 3> n;`: the constant is a member of a class that was
    // not made yet when `fold_template_arg_constants` asked. `instantiate_all` asks again.
    bool constants_wait_for_classes = false;
    // The names of the enumerators that are members of classes.
    std::unordered_set<std::string_view> member_enumerator_names;
    // The names of the members declared with an array type.
    std::unordered_set<std::string_view> member_array_names;
    // What `try_reduce_alias_template_id` answered, by the structure of the id,
    // while the number of instances stays the same.
    std::unordered_map<std::string, NodePtr> reduced_alias_ids;
    std::size_t reduced_alias_ids_instances = 0;
    // The same for `try_reduce_qname_member`, `typename X<A>::m`; with a question, for it alone: an answer that waits
    // for a class or rests on an undecided pick, "no type yet" included.
    struct ReducedMemberName { NodePtr type; unsigned long question = 0; bool waits = false, guesses = false; };
    std::unordered_map<std::string, ReducedMemberName> reduced_member_names;
    std::size_t reduced_member_names_instances = 0;
    // The types that `type_behind_alias_template` has given out, by their structure.
    std::unordered_map<std::string, NodePtr> types_behind_alias_templates;
    // Which of them an id of an alias template stands for, or null, while there are so many instances.
    std::unordered_map<std::string, const Node*> types_of_alias_ids;
    std::size_t types_of_alias_ids_instances = 0;
    // The operators with an enumeration, and no class, for an operand that no function of the program can be
    // (`select_nonmember_operator`), by the types of the operands. An instance declares friends for its own objects only.
    std::unordered_set<std::string> built_in_operators;
    // The same for `class_for_access` (constraint.cpp), by the scope and the structure of the type.
    std::unordered_map<std::string, const Declaration*> classes_for_access;
    std::size_t classes_for_access_instances = 0;
    // The same for `is_more_constrained`, by the two constraints and their mappings; with a question, for it alone.
    struct ConstraintOrder { bool more = false; unsigned long question = 0; };
    std::unordered_map<std::string, ConstraintOrder> constraint_orders;
    std::size_t constraint_orders_instances = 0;
    // #3152 — the tags of the lambda-expressions a discarded `if
    // constexpr` arm took with it (fold_constants.cpp): their closures
    // are candidates for `mark_superseded_pattern_closures`, dead unless
    // lowered code still builds them (a closure an instance whose arm is
    // live shares).
    std::unordered_set<std::string> discarded_lambda_tags;
    // #3152 — the declared type of a block-scope `static` /
    // `thread_local` variable whose declaration a discarded `if
    // constexpr` statement freed (`forget_freed_nodes`): a closure of a
    // lambda in the same statement — outside a template still lowered,
    // never built — names the variable through it.
    std::unordered_map<const Declaration*, NodePtr> freed_static_types;

private:
    const target::Target& target_;
    bool has_explicit_object_functions_ = false;
    bool has_generic_closures_as_pointers_ = false;
    mutable std::shared_ptr<semantics::AstLayoutCache> ast_layout_cache_;
    std::vector<std::unique_ptr<Scope>> scopes_;
    std::vector<std::unique_ptr<Declaration>> decls_;
    // `operators_named` and `has_function_of_deduced_type` for the first `names_read_` of them.
    void read_new_names() const;
    mutable std::unordered_map<std::string_view, std::vector<const Declaration*>> operators_;
    mutable std::unordered_set<std::string_view> functions_of_deduced_type_;
    mutable std::size_t names_read_ = 0;
    Scope* root_ = nullptr;
    NodeScopeTable node_scopes_;
    // Owns synthesised AST nodes registered through
    // `adopt_synth_node` — compiler-builtin declarations
    // (`__builtin_va_list`, etc.) that don't live in the parsed AST.
    std::vector<NodePtr> synth_nodes_;
    std::vector<PendingVarTemplateObject> pending_var_template_objects_;
    std::function<void(const Node&, Scope*)> late_object_sink_;
    bool var_template_objects_closed_ = false;
    bool operator_pins_final_ = false;
    bool operator_typing_deferred_ = false;
    bool untyped_instance_capture_ = false;
    // #1397 — (hoisted closure ClassDecl, enclosing Block) pairs; see
    // `note_closure_block`.
    std::vector<std::pair<NodeLink, NodeLink>> closure_blocks_;
    std::unordered_map<std::string_view, Scope*> lambda_sites_;
    // Monotonic counter for `Declaration::creation_order`. Provides a
    // deterministic tie-break for dump output when two decls share
    // the same source location (instances synthesised at the same
    // call site, etc.).
    std::uint32_t next_creation_order_ = 0;
    // #1779 / #1759 — see `begin_tu_name_tracking`. The TuSets are
    // node-stable (unordered_map), so a Declaration can point at one.
    bool track_tu_names_ = false;
    SharedNodeTus tu_shared_nodes_;
    std::unordered_map<std::string, std::vector<std::uint32_t>>
        tu_dropped_names_;
    std::unordered_map<const Scope*, std::unordered_map<std::string, TuSet>>
        ns_name_tus_;
    std::vector<std::unique_ptr<FunctionUnits>> function_units_;
    // Each interned string lives in its own heap allocation so the
    // string_view returned from `intern` stays valid even as the pool
    // grows. The set keys reference the same storage.
    std::vector<std::unique_ptr<std::string>> interned_storage_;
    std::unordered_set<std::string_view> interned_set_;
    std::unordered_set<std::string_view> non_public_names_;
    bool unread_non_public_base_ = false;
    // Specialisations are kept in a side table so name lookup never
    // surfaces them — only paths going through the primary template
    // (which IS in the scope by_name map) reach them.
    std::unordered_map<const Declaration*, std::vector<Declaration*>>
        specializations_;
    // #2150 r3 — see `note_out_of_line_function`.
    std::unordered_map<std::string, std::vector<OutOfLineFunction>>
        out_of_line_functions_;
    std::unordered_map<std::string, std::vector<const Node*>>
        qualified_specializations_;
    std::unordered_map<const Node*, const Node*> qualified_specialization_heads_;
    // CB-211: implicit instantiator instances of class templates,
    // indexed by primary Declaration. Kept SEPARATE from
    // `specializations_` so the partial-spec picker keeps seeing
    // only user-written declarations.
    std::unordered_map<const Declaration*, std::vector<Declaration*>>
        instances_;
    // #1940 r2 — instance BaseSpec nodes whose pattern base was
    // dependent (see `mark_dependent_base_spec`).
    std::unordered_set<NodeKey, NodeKeyHash> dependent_base_specs_;
    // Reverse map: TemplateDecl AST node → primary Declaration.
    // Populated by `register_template_decl`. Used by the instantiator
    // to recover the primary Declaration from an AST pointer.
    // CB-215: composite NodeKey — see NodeScopeTable above.
    NodeKeyMap<Declaration*> template_ast_to_primary_;
    std::vector<SourceLocation> redefined_template_defaults_;
    std::vector<SourceLocation> incompatible_template_parameters_;
    std::vector<std::pair<SourceLocation, std::string>> ill_formed_templates_;
    std::vector<ConstraintLayoutRefusal> constraint_layout_refusals_;

    // C++26 reflection registry. id 0 is reserved for the "null"
    // reflection (used by sentinels like out-of-range
    // `nonstatic_data_member_at`). Real Declarations get ids ≥ 1.
    std::vector<const Declaration*> reflection_registry_{nullptr};
    const InstanceRegistry* instance_registry_ = nullptr;
    std::shared_ptr<semantics::FoldMapCache> fold_map_cache_;
    std::unordered_map<std::uint64_t, std::uint64_t> settled_functions_;
    const Node* tu_root_ = nullptr;
    std::shared_ptr<ObjectCallRequestQueue> object_call_requests_;
    std::unordered_map<const Declaration*, std::uint32_t>
        reflection_index_;
    // Side-index for builtin-type reflections — `^^int` / `^^bool` /
    // `^^unsigned long` etc. have no `Declaration*` so they can't key
    // into `reflection_index_`. The composite key packs the
    // BuiltinType's KeywordId in the low 16 bits and its
    // `type_modifiers` mask in the high bits, so each canonical
    // builtin shape gets exactly one registry slot.
    std::unordered_map<std::uint64_t, std::uint32_t>
        builtin_reflection_index_;
};
