#pragma once

#include "parser/node_link.h"
#include "target/target.h"
#include "semantics/module_id.h"

#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct Declaration;
struct Node;

// #1779 / #1759 — which translation units DECLARE a name under
// `--program`. The link step merges every TU's namespace-scope
// declarations into ONE scope tree, but lookup from TU i may only find
// what TU i itself declares ([basic.lookup]/1, [basic.scope.declarative]):
// another TU's definition of `::k` is the linkage-time definition of a
// `k` TU i declares, never a declaration IN TU i. `all` is the
// stand-down ("every TU", or "not known") — a node with no TU stamp,
// anything registered outside the initial scope build — so the set can
// only ever HIDE a declaration that provably came from other TUs alone.
// A header entity the merger deduplicated across TUs is NOT a
// stand-down: it is declared by exactly the TUs that held a copy
// (`SharedNodeTus`).
struct TuSet {
    // A bitset indexed by TU ordinal (`NodePayload::tu_index`, 1-based):
    // `has` is O(1). A name a header declares in N TUs has a bucket of
    // N Declarations sharing ONE set, and every lookup tests each of
    // them — a linear `has` made that O(N^2) per lookup (w1 review).
    bool all = false;
    std::vector<std::uint64_t> bits;
    bool has(std::uint32_t tu) const {
        if (all) return true;
        const std::size_t w = tu >> 6;
        return w < bits.size() && ((bits[w] >> (tu & 63u)) & 1u) != 0;
    }
    void add(std::uint32_t tu) {
        if (all) return;
        if (tu == 0) {
            all = true;
            bits.clear();
            return;
        }
        const std::size_t w = tu >> 6;
        if (bits.size() <= w) bits.resize(w + 1, 0);
        bits[w] |= std::uint64_t{1} << (tu & 63u);
    }
    void remove(std::uint32_t tu) {
        const std::size_t w = tu >> 6;
        const std::uint64_t one = 1;
        if (w < bits.size()) bits[w] &= ~(one << (tu & 63u));
    }
};

// The units that declare a function which has overloads in other units, and the `tu_order` of the first declaration in
// each (declared_units.h).
struct FunctionUnits {
    TuSet declaring;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> first;   // unit, order
    std::uint32_t order_in(std::uint32_t unit) const {            // 0: not declared there
        for (const auto& [u, order] : first)
            if (u == unit) return order;
        return 0;
    }
    void add(std::uint32_t unit, std::uint32_t order) {
        declaring.add(unit);
        for (auto& [u, known] : first)
            if (u == unit) {
                if (order < known) known = order;
                return;
            }
        first.emplace_back(unit, order);
    }
    // `one`: it is the same function. Otherwise that is not known, and no more is said than that a unit may declare it.
    void add(const FunctionUnits& other, bool one) {
        for (const auto& [unit, order] : other.first)
            if (one) add(unit, order);
            else declaring.add(unit);
    }
};

// #1779 / #1759 — the merged tree's nodes that stand for SEVERAL TUs'
// copies of one entity: the ProgramMerger kept one TU's node and
// dropped the identical copies the LATER TUs brought (a header included
// by several TUs). A name registered from such a node is declared by
// the kept node's own TU (`tu_index`) and by exactly the TUs whose copy
// was dropped — never by a TU that did not contain the entity at all
// (the header's `enum { RED }` is not a declaration in a TU that never
// included the header, whose own `RED` must win).
struct SharedNodeTus {
    // Node -> index into `dropped`: the kept node and its declaring
    // descendants (wrappers, declarator, enumerators) share one group.
    std::unordered_map<const Node*, std::uint32_t> group;
    // Per group, the dropped TUs' `tu_index` values (1-based), ascending.
    std::vector<std::vector<std::uint32_t>> dropped;
    const std::vector<std::uint32_t>* find(const Node* n) const {
        auto it = group.find(n);
        return it == group.end() ? nullptr : &dropped[it->second];
    }
    void clear() {
        group.clear();
        dropped.clear();
    }
};

// Kinds of lexical scope we recognise. Step 6 actively builds Global,
// Namespace, Function, and Block; Class is created (empty) for struct
// bodies so future member-access lookup has a place to populate fields.
// TemplateParams / ModulePurview are reserved for the steps where they
// matter.
enum class ScopeKind {
    Global,
    Namespace,
    Class,
    Function,
    Block,
    // Reserved.
    TemplateParams,
    ModulePurview,
};

// A node in the scope tree. Mirrors the AST's nesting of namespace /
// function / block but does not embed in the AST itself: the AST stays
// pure-syntax, scopes are owned by `SymbolTable`.
struct Scope {
    ScopeKind kind = ScopeKind::Global;
    Scope* parent = nullptr;
    // T2 (#2300) — the target of the SymbolTable this scope belongs to,
    // stamped by `SymbolTable` at creation (never null for a scope the
    // table made). Code that holds only a Declaration or a Scope — the
    // lookup walk, the instance-scope speller — asks the target through
    // it (`target_of`): the table, not a process-wide binding, is the
    // context. A region copy keeps it (one table, one target).
    const target::TargetInfo* target_info = nullptr;
    NodeLink ast_node;                     // back-pointer (NamespaceDecl, FuncDef, ...)
    std::vector<Scope*> children;          // sub-scopes

    // For `ScopeKind::Class` scopes, the Declaration that introduces
    // this class. Used by `walk_chain` to reach the class's `bases`
    // when extending an unqualified lookup with inherited members
    // ([class.member.lookup] / [class.derived]). Populated by
    // scope_builder at the same time as `introduced_scope` on the
    // class's Declaration. Null for non-class scopes.
    Declaration* owning_decl = nullptr;

    // Names declared *directly* in this scope. A name may have multiple
    // declarations (overload set or — for namespaces — re-opens). Lookup
    // returns the whole vector; overload resolution narrows later.
    std::unordered_map<std::string_view,
                       std::vector<Declaration*>> by_name;
    // The names before a `<` in the names of the classes filed here: of `X` when `X<int>` is made. Whoever looks for
    // an instance of a template that has none need not write out the arguments, which can mean to infer types.
    std::unordered_set<std::string_view> instantiated;
    void note_instance(std::string_view name) {
        std::size_t from = 0;
        for (std::size_t i = 0; i < name.size(); ++i) {
            const char c = name[i];
            if (c == '<' && i > from) instantiated.insert(name.substr(from, i - from));
            if (!(c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c & 0x80)))
                from = i + 1;
        }
    }

    // C-linkage declarations remain entity-family evidence even when a
    // hidden friend is removed from ordinary lookup's by_name buckets.
    std::vector<Declaration*> c_linkage_declarations;

    // `using namespace foo;` adds `foo`'s scope here. Unqualified
    // lookup unions names from the current scope's `by_name` with the
    // direct names of each scope in `using_directives` — see
    // `walk_chain` in lookup.cpp. Populated by scope_builder when it
    // visits a `UsingDirective` (`using namespace X;`); a
    // using-DECLARATION is a `UsingDecl` and never lands here.
    std::vector<Scope*> using_directives;
    // Position of each explicit import, independently of the imported
    // declaration's own position. Repeated imports may come from distinct
    // TUs. Exactly one target is set; implicit namespace visibility has no
    // record and remains unrestricted.
    struct UsingOrigin {
        Declaration* declaration = nullptr;
        Scope* nominated = nullptr;
        std::uint32_t tu = 0;
        std::uint32_t order = 0;
    };
    std::vector<UsingOrigin> using_origins;
    void note_using_origin(Declaration* declaration, Scope* nominated,
                           std::uint32_t tu, std::uint32_t order) {
        for (const auto& origin : using_origins)
            if (origin.declaration == declaration && origin.nominated == nominated
                && origin.tu == tu && origin.order == order) return;
        using_origins.push_back({declaration, nominated, tu, order});
    }

    // #1759 — parallel to `using_directives`: the TUs that WROTE each
    // directive, when this is a namespace / global scope that `--program`
    // shares between TUs. `using namespace a;` in TU 1's file scope
    // nominates `a` for TU 1's lookups only. An entry past the end of
    // this vector (a directive filed by a site that does not stamp it)
    // reads as "every TU" — the pre-#1759 behaviour.
    std::vector<TuSet> using_directive_tus;
    // `inline namespace Foo { … }` — names declared inside `Foo` are
    // visible from the enclosing namespace as if they had been
    // declared there directly ([namespace.def]/8). scope_builder
    // sets this on the inline body scope; lookup folds an inline
    // child's `by_name` into its parent's direct-find result.
    bool is_inline_namespace = false;
    // The inline-namespace (and unnamed-namespace) children of this
    // scope, in declaration order — what `find_direct_inline_children`
    // walks. It used to be a bool gate over a scan of ALL `children`:
    // `std::` hosts `inline namespace literals` and thousands of class
    // and function scopes, and the global scope hosts every TU's
    // `namespace { … }`, so every lookup MISS in either scanned
    // thousands of scopes testing a flag — 54 % of the whole compile of
    // src/compiler.cpp under `resolve_overloads` (perf, 2026-09-26).
    // scope_builder appends here where it sets `is_inline_namespace`;
    // a Scope* link, so `remap_scope_links` maps it.
    std::vector<Scope*> inline_namespace_children;
    // The namespaces with a name that are written in this scope, one entry each (an alias is none). Whoever
    // looks through all namespaces of the program walks these, not the names: a program of 200 units has
    // tens of thousands of them.
    std::vector<Scope*> nested_namespaces;
    // [namespace.unnamed]/1 — the unnamed namespace of a given enclosing
    // scope is ONE namespace: every `namespace { … }` block written in
    // this scope RE-OPENS it, exactly as a named namespace is re-opened.
    // scope_builder caches that single body scope here so the second and
    // later blocks reuse it instead of each starting a fresh scope.
    // Splitting them used to split a function's declaration from its
    // out-of-line definition — a call in the later block then saw only
    // the definition and lost the default arguments spelled on the
    // earlier declaration (#763).
    Scope* anon_namespace_scope = nullptr;
    // #798 — true for the body scope of an unnamed namespace. Under
    // `--program` ONE such scope holds the unnamed-namespace members of
    // EVERY TU that opened one in this enclosing scope (the merge makes
    // them siblings), so each Declaration registered here carries its
    // own `tu_local_index` and lookup filters by it.
    bool is_unnamed_namespace = false;
    // The body of a specialization whose template has external linkage: the names it depends on are
    // also looked up where it is used, in any translation unit ([temp.dep.candidate]).
    bool is_shared_instance = false;
    // #798 — the TU whose source text this scope's body was written in
    // (`NodePayload::tu_index`), 0 when unknown or shared. Namespace /
    // Global scopes deliberately keep 0: under `--program` they are
    // shared by every TU, so a lookup starting there has no TU context
    // and must not filter. Function / Block / Class scopes inherit the
    // stamp of the node they were built from, which is what gives an
    // ordinary lookup inside a function body its "asking TU".
    std::uint32_t tu_index = 0;
    // #989 — for `ScopeKind::Namespace` scopes opened by a NAMED
    // `namespace N { … }`, the namespace's own name. Empty for the
    // global scope, for an unnamed namespace, and for every non-
    // namespace scope kind. Canonical spelling reads it to qualify a
    // class's registry key with its enclosing namespaces
    // (`driver::Token`), which is what keeps two same-named classes
    // from different namespaces out of ONE template instance under
    // `--program`. Re-opening a namespace reuses the same scope, so
    // the name is written once and never changes.
    std::string_view name;
    // #1397 — for the Class scope of a HOISTED lambda closure
    // (`__lambda_N`), the BLOCK scope the lambda was written in.
    // `lower_lambdas` parks the closure class at namespace scope before
    // `build_scopes` runs, so the closure's `parent` chain skips every
    // block the lambda body is lexically inside; [expr.prim.lambda]/…
    // says the body IS in the enclosing block's scope, so unqualified
    // lookup continues HERE instead of at `parent` once the closure's
    // own class scope has been consulted (the block chain re-joins the
    // same namespace further out, so nothing is skipped). Names that
    // would need a CAPTURE are filtered out on the way — see
    // `crossing_needs_no_capture` in lookup.cpp. Null everywhere else.
    Scope* lambda_enclosing = nullptr;
    // The same for a closure that is written in no block, in the initializer of a member or of a variable of a
    // namespace, or in a default argument: the scope it is written in. It says what the body has access to
    // (validate_member_access.cpp); no lookup goes there.
    Scope* lambda_site = nullptr;
    // Module attachment of this scope (typically inherited from parent).
    ModuleId module{};

    // Iterate every declaration with `name` reachable in this scope
    // (direct map lookup; using-directives are not yet consulted).
    const std::vector<Declaration*>* find_direct(std::string_view name) const;
    // The inline / unnamed-namespace half of `find_direct`, without
    // this scope's OWN bucket (#1498). `find_direct` consults the own
    // bucket first and returns it whole, so a name declared BOTH here
    // and in an inline child answers with the own entry; when that
    // entry turns out to be invisible (another TU's TU-local
    // declaration, #798), the caller doing the strip asks for the
    // children alone — the answer the fold would have given had the
    // foreign declaration never been written.
    const std::vector<Declaration*>* find_direct_inline_children(
        std::string_view name) const;
};

// The target a scope's table compiles for (`Scope::target_info`). A
// scope no SymbolTable made has none — an internal error, never a
// default target.
const target::TargetInfo& target_of(const Scope& s);

// The LINK half of the Scope copy contract — the twin of
// `remap_declaration_links` (declaration.h). `SymbolTable::clone_scope`
// copies the WHOLE struct (every flag, the module, the TU stamp) and
// resets its identity (`parent`, `ast_node`, `children`, `by_name`);
// what is left pointing at the source's world are these links, which a
// region copy moves onto their twins. `scope` maps a pointer into the
// copied region to its copy and returns any other pointer unchanged;
// `decl` answers a region Declaration's twin, null for any other.
template <class DeclMap, class ScopeMap>
void remap_scope_links(Scope& s, const Scope& src, DeclMap&& decl,
                       ScopeMap&& scope) {
    // A field added to Scope changes this size (the members whose size
    // is library-dependent are subtracted): if it is a link, map it below.
    // Host-toolchain only, as in `remap_declaration_links`.
#if defined(__clang__) || defined(__GNUC__)
    static_assert(sizeof(void*) != 8
                      || sizeof(Scope) - sizeof(decltype(Scope::by_name))
                             - sizeof(decltype(Scope::instantiated)) == 304,
                  "Scope changed: map its new link fields in "
                  "remap_scope_links, then update this size");
#endif
    if (Declaration* t = decl(src.owning_decl)) s.owning_decl = t;
    for (auto& p : s.c_linkage_declarations)
        if (Declaration* d = decl(p)) p = d;
    for (auto& p : s.using_directives) p = scope(p);
    for (auto& origin : s.using_origins) {
        if (Declaration* d = decl(origin.declaration)) origin.declaration = d;
        origin.nominated = scope(origin.nominated);
    }
    for (auto& p : s.inline_namespace_children) p = scope(p);
    for (auto& p : s.nested_namespaces) p = scope(p);
    s.anon_namespace_scope = scope(src.anon_namespace_scope);
    s.lambda_enclosing = scope(src.lambda_enclosing);
    s.lambda_site = scope(src.lambda_site);
}

const char* scope_kind_name(ScopeKind kind);

// C-2 (docs/design/consolidation/instance-aliases.md) — true when `s`
// is, or is nested inside, a template's parameter scope. Everything
// declared there is part of a TEMPLATE, so its meaning is per instance:
// `substitute` refuses to carry a pin to such a declaration across the
// template boundary, and `mark_dependent_aliases` (C-1a) uses the same
// question to decide which aliases are dependent. ONE predicate, so the
// two cannot drift.
inline bool scope_inside_template(const Scope* s) {
    for (; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams) return true;
    }
    return false;
}

// The declarations in `scope`, or those whose name starts with `prefix`, in the order of their making. `by_name` is a
// hash map, and its order is another one with each standard library: a walk that takes the first match or makes or
// reports something for each asks here.
std::vector<Declaration*> declarations_in_order(const Scope& scope, std::string_view prefix = {});
void sort_by_declaration(std::vector<Declaration*>& found);

// #3071 r2 — the scope an UNQUALIFIED walk from `from` found `name` in:
// the first scope on the walk (the parent edge, or a closure's
// `lambda_enclosing`) whose own bucket holds the name — for a
// using-declaration that is ITS scope, not the named declaration's own —
// or, for a member a class inherits (`class_member_hit`), the first class
// on the walk. nullptr when no bucket on the walk holds it (a
// using-directive's nominee). The walk past a non-type an elaborated-
// type-specifier ignores ([basic.lookup.elab]/1) resumes AFTER this scope.
inline const Scope* scope_where_found(const Scope* from,
                                      std::string_view name,
                                      bool class_member_hit) {
    for (const Scope* s = from; s;
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        const auto* bucket = s->find_direct(name);
        if (bucket && !bucket->empty()) return s;
        if (class_member_hit && s->kind == ScopeKind::Class) return s;
    }
    return nullptr;
}

// The hop an UNQUALIFIED lookup takes after a scope (the `lambda_enclosing`
// edge of a closure class, else `parent`) is NOT offered here on its own:
// the edge carries three rules (template stop, capture filter,
// declared-after) and a walker that took the hop without them answered
// a LATER local class (round 2 of the #1361 family). The hop and its
// rules are one object, lookup.h `LambdaEdgeWalk`.
