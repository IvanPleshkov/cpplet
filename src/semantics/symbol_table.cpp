#include "semantics/symbol_table.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"

#include <algorithm>
#include <ostream>
#include <string_view>
#include <unordered_set>
#include <vector>

SymbolTable::SymbolTable(const target::Target& t)
    : target_(t) {
    auto root = std::make_unique<Scope>();
    root->kind = ScopeKind::Global;
    root->target_info = &t.info;
    root_ = root.get();
    scopes_.push_back(std::move(root));
}

Scope* SymbolTable::make_scope(ScopeKind kind, Scope* parent, const Node* ast_node) {
    auto s = std::make_unique<Scope>();
    s->kind = kind;
    s->parent = parent;
    s->target_info = &target_.info;
    s->ast_node = ast_node;
    Scope* raw = s.get();
    if (parent) {
        parent->children.push_back(raw);
        raw->module = parent->module;
    }
    // #798: give the scope the TU stamp of the code inside it, so an
    // ordinary lookup starting here knows which TU is asking. Namespace
    // and Global scopes are SHARED by every TU under `--program` (a
    // named namespace is re-opened by each TU into one body scope), so
    // they stay 0 = "no TU context"; a synthesized node with no stamp
    // inherits its parent's.
    if (kind != ScopeKind::Namespace && kind != ScopeKind::Global) {
        raw->tu_index = (ast_node && ast_node->tu_index != 0)
                            ? ast_node->tu_index
                            : (parent ? parent->tu_index : 0);
    }
    scopes_.push_back(std::move(s));
    return raw;
}

// #1026 — [namespace.unnamed]/1 makes every entity declared INSIDE an
// unnamed namespace TU-local, not only its immediate members. #798
// tested the IMMEDIATE owning scope only, so a named namespace nested
// in one (`namespace { namespace inner { struct Tok; } }`) escaped the
// tag — and under `--program` that inner namespace is re-opened into
// ONE merged scope by every TU exactly like the unnamed one is, so both
// TUs' `inner::Tok` landed in a single bucket with nothing to tell them
// apart. The walk stops at the first NON-namespace scope on purpose: a
// member of a TU-local CLASS is already separated by that class's own
// per-TU scope, and its key gets the TU marker from the owner-class
// chain in `canonical::spell_owner_class_prefix` instead, so tagging it
// here would only widen the visibility filter over names no other TU
// can reach anyway.
static bool scope_inside_unnamed_namespace(const Scope* s) {
    for (; s && s->kind == ScopeKind::Namespace; s = s->parent) {
        if (s->is_unnamed_namespace) return true;
    }
    return false;
}

Declaration* SymbolTable::make_declaration(std::string_view name,
                                           DeclKind kind,
                                           Scope* owning_scope,
                                           const Node* ast_node) {
    auto d = std::make_unique<Declaration>();
    d->name = name;
    d->kind = kind;
    d->owning_scope = owning_scope;
    d->ast_node = ast_node;
    d->creation_order = next_creation_order_++;
    if (owning_scope) {
        d->module = owning_scope->module;
        // #798: every member of an unnamed namespace is TU-local by
        // [namespace.unnamed]/1. One merged body scope holds every TU's
        // members, so the tag has to ride the Declaration, not the
        // scope. Zero (single-TU runs, synthesized nodes) = untagged.
        if (ast_node && scope_inside_unnamed_namespace(owning_scope)) {
            d->tu_local_index = ast_node->tu_index;
        }
        // A NAMESPACE name is tracked like any other: every opening of
        // `namespace N {` is its own Declaration of its own TU, so TU
        // i's `N::x` never reaches a namespace only other TUs open — a
        // header's `namespace hz = hq;` in TU i next to another TU's
        // own `namespace hz { }` was an ambiguous `hz::`.
        if (track_tu_names_ && d->tu_local_index == 0) {
            d->ns_name_tus = note_tu_declares(owning_scope, name, ast_node);
        }
    }
    Declaration* raw = d.get();
    if (owning_scope) {
        owning_scope->by_name[name].push_back(raw);
        if (kind == DeclKind::Type) owning_scope->note_instance(name);
    }
    decls_.push_back(std::move(d));
    return raw;
}

// The TUs whose copy of a declaration of `name` in `s` the merge dropped.
const std::vector<std::uint32_t>* SymbolTable::tus_dropping(const Scope& s,
                                                            std::string_view name) const {
    if (tu_dropped_names_.empty()) return nullptr;
    // The key spells the scope the way the merger's walk does
    // (`a::b::` + name).
    std::vector<std::string_view> path;
    for (const Scope* p = &s; p && p->kind == ScopeKind::Namespace; p = p->parent) {
        path.push_back(p->name);
    }
    std::string key;
    for (auto it = path.rbegin(); it != path.rend(); ++it) {
        key += *it;
        key += "::";
    }
    key += name;
    auto d = tu_dropped_names_.find(key);
    return d == tu_dropped_names_.end() ? nullptr : &d->second;
}

const TuSet* SymbolTable::note_tu_declares(Scope* s, std::string_view name,
                                          const Node* node) {
    if (!track_tu_names_ || !s) return nullptr;
    if (s->kind != ScopeKind::Global && s->kind != ScopeKind::Namespace) {
        return nullptr;
    }
    // An unnamed namespace's members are TU-local already (#798's
    // `tu_local_index`); their scope is never shared by name.
    if (scope_inside_unnamed_namespace(s)) return nullptr;
    auto& names = ns_name_tus_[s];
    auto found = names.find(std::string(name));
    if (found == names.end()) {
        found = names.emplace(std::string(name), TuSet{}).first;
        // First sight of the name here: fold in the TUs whose copy of a
        // declaration of it the merge dropped.
        if (const std::vector<std::uint32_t>* dropped = tus_dropping(*s, name)) {
            for (std::uint32_t tu : *dropped) found->second.add(tu);
        }
    }
    TuSet& set = found->second;
    if (!node) {
        set.add(0);  // no stamp: "every TU"
        return &set;
    }
    set.add(node->tu_index);
    // A node the merge kept for several TUs declares the name in each of
    // them, and in no other.
    if (const std::vector<std::uint32_t>* dropped =
            tu_shared_nodes_.find(node)) {
        for (std::uint32_t tu : *dropped) set.add(tu);
    }
    return &set;
}

void SymbolTable::unnote_tu_declares(Declaration* d) {
    if (!d || !d->ns_name_tus || !d->ast_node) return;
    const std::uint32_t tu = d->ast_node->tu_index;
    // The TU may declare the name a second time, in a copy the merge
    // dropped (a header's `int f(long);` beside its own `static int f(int)`).
    const std::vector<std::uint32_t>* dropped =
        d->owning_scope ? tus_dropping(*d->owning_scope, d->name) : nullptr;
    if (!dropped || std::find(dropped->begin(), dropped->end(), tu) == dropped->end()) {
        // The set lives in `ns_name_tus_`, which this table owns.
        const_cast<TuSet*>(d->ns_name_tus)->remove(tu);
    }
    d->ns_name_tus = nullptr;
}

void SymbolTable::note_tu_directive(Scope* s, std::size_t index,
                                    const Node* node) {
    if (!track_tu_names_ || !s || index >= s->using_directives.size()) return;
    if (s->kind != ScopeKind::Global && s->kind != ScopeKind::Namespace) {
        return;
    }
    // Earlier directives filed without a stamp (tracking was off) read
    // as "every TU" — pad them explicitly so `index` lines up.
    while (s->using_directive_tus.size() <= index) {
        TuSet every;
        every.all = s->using_directive_tus.size() < index;
        s->using_directive_tus.push_back(std::move(every));
    }
    s->using_directive_tus[index].add(node ? node->tu_index : 0);
}

void sort_by_declaration(std::vector<Declaration*>& found) {
    std::stable_sort(found.begin(), found.end(), [](const Declaration* a, const Declaration* b) {
        return a->creation_order < b->creation_order;
    });
}

std::vector<Declaration*> declarations_in_order(const Scope& scope, std::string_view prefix) {
    std::vector<Declaration*> out;
    for (const auto& [name, declared] : scope.by_name)
        if (name.substr(0, prefix.size()) == prefix)
            for (Declaration* d : declared)
                if (d) out.push_back(d);
    sort_by_declaration(out);
    return out;
}

Scope* SymbolTable::clone_scope(const Scope& src, Scope* parent,
                                const Node* ast_node) {
    auto s = std::make_unique<Scope>(src);
    s->parent = parent;
    s->ast_node = ast_node;
    s->children.clear();
    s->by_name.clear();
    s->instantiated.clear();
    Scope* raw = s.get();
    if (parent) parent->children.push_back(raw);
    scopes_.push_back(std::move(s));
    return raw;
}

Declaration* SymbolTable::clone_declaration(const Declaration& src,
                                            Scope* owning_scope,
                                            const Node* ast_node) {
    auto d = std::make_unique<Declaration>(src);
    d->owning_scope = owning_scope;
    d->ast_node = ast_node;
    d->creation_order = next_creation_order_++;
    Declaration* raw = d.get();
    if (owning_scope) {
        owning_scope->by_name[raw->name].push_back(raw);
        if (raw->kind == DeclKind::Type) owning_scope->note_instance(raw->name);
    }
    decls_.push_back(std::move(d));
    return raw;
}

void NodeScopeTable::grow() {
    std::vector<Entry> old = std::move(entries_);
    entries_.assign(old.empty() ? 1024 : old.size() * 2, Entry{});
    const std::size_t mask = entries_.size() - 1;
    for (const Entry& e : old) {   // the node of an old entry may be gone: only its key is read
        if (!e.node) continue;
        std::size_t i = start(e.serial) & mask;
        while (entries_[i].node) i = (i + 1) & mask;
        entries_[i] = e;
    }
}

void SymbolTable::bind_node_scope(const Node* ast_node, Scope* scope) {
    node_scopes_.set(ast_node, scope);
    if (ast_node) ast_node->scope_bound = true;
}

void SymbolTable::unbind_node_scope(const Node* ast_node) {
    // #1781 — the caller is about to FREE `ast_node` (the `if constexpr`
    // fold's discarded arm, CB-215): a Scope that keeps the pointer is
    // the dangling half of the same hazard — c8's owner walk read the
    // freed node's serial through `scope_for(s->ast_node)`. Null it, so
    // "the fold freed this scope's node" is a null test, never a read.
    Scope* bound = node_scopes_.find(ast_node);
    if (!bound) return;
    if (bound->ast_node == ast_node) bound->ast_node = nullptr;
    node_scopes_.set(ast_node, nullptr);
}

void SymbolTable::read_new_names() const {
    for (; names_read_ < decls_.size(); ++names_read_) {
        const Declaration* const d = decls_[names_read_].get();
        if (!d) continue;
        if (d->name.substr(0, 8) == "operator") operators_[d->name].push_back(d);
        if (d->kind != DeclKind::Function || !d->ast_node) continue;
        const Node& function = *d->ast_node;
        if (function.kind != NodeKind::FuncDecl || function.children.empty() || !function.children[0]
            || ast_helpers::is_deduced_return_type(*function.children[0])) functions_of_deduced_type_.insert(d->name);
    }
}

bool SymbolTable::has_function_of_deduced_type(std::string_view name) const {
    read_new_names();
    return functions_of_deduced_type_.count(name) != 0;
}

const std::vector<const Declaration*>& SymbolTable::operators_named(std::string_view name) const {
    read_new_names();
    static const std::vector<const Declaration*> none;
    const auto named = operators_.find(name);
    return named == operators_.end() ? none : named->second;
}

void SymbolTable::forget_freed_nodes(
        const std::unordered_set<const Node*>& freed) {
    for (const Node* n : freed) unbind_node_scope(n);
    // Every Node link of a Declaration (the list `remap_declaration_links`
    // keeps, declaration.h): a single link is nulled, a list loses the
    // entry.
    auto gone = [&](const Node* p) { return p && freed.count(p) != 0; };
    auto drop = [&](std::vector<NodeLink>& v) {
        v.erase(std::remove_if(v.begin(), v.end(), gone), v.end());
    };
    for (const auto& up : decls_) {
        Declaration* d = up.get();
        if (!d) continue;
        if (gone(d->ast_node)) {
            if (d->kind == DeclKind::Variable && d->is_static_local
                && d->ast_node->kind == NodeKind::VarDecl
                && !d->ast_node->children.empty()
                && d->ast_node->children[0]) {
                freed_static_types[d] = deep_copy(*d->ast_node->children[0]);
            }
            d->ast_node = nullptr;
        }
        if (gone(d->enum_decl_node)) d->enum_decl_node = nullptr;
        if (gone(d->template_decl_node)) d->template_decl_node = nullptr;
        if (gone(d->specialization_args)) d->specialization_args = nullptr;
        if (gone(d->constraint_holder)) d->constraint_holder = nullptr;
        if (gone(d->trailing_constraint_holder))
            d->trailing_constraint_holder = nullptr;
        drop(d->annotations);
        drop(d->contract_clauses);
        drop(d->deduction_guides);
        drop(d->member_specializations);
    }
    // #3152 — a freed lambda-body static, or a freed copy of one.
    for (auto it = lambda_static_copy.begin(); it != lambda_static_copy.end();) {
        if (gone(it->first) || gone(it->second)) it = lambda_static_copy.erase(it);
        else ++it;
    }
}

Node* SymbolTable::adopt_synth_node(NodePtr node) {
    Node* raw = node.get();
    synth_nodes_.push_back(std::move(node));
    return raw;
}

Declaration* SymbolTable::make_specialization(std::string_view name,
                                                DeclKind kind,
                                                Scope* owning_scope,
                                                const Node* ast_node,
                                                Declaration* primary) {
    auto d = std::make_unique<Declaration>();
    d->name = name;
    d->kind = kind;
    d->owning_scope = owning_scope;
    d->ast_node = ast_node;
    d->is_specialization = true;
    d->specialization_of = primary;
    d->creation_order = next_creation_order_++;
    if (owning_scope) d->module = owning_scope->module;
    // #798: a specialization of a TU-local template is TU-local too.
    // Specializations are reached through their primary's spec list
    // rather than by name lookup, so this tag is what keeps a later
    // consumer from crossing the boundary the primary already respects.
    if (primary && primary->tu_local_index != 0) {
        d->tu_local_index = primary->tu_local_index;
    } else if (ast_node && scope_inside_unnamed_namespace(owning_scope)) {
        d->tu_local_index = ast_node->tu_index;
    }
    Declaration* raw = d.get();
    decls_.push_back(std::move(d));
    if (primary) {
        specializations_[primary].push_back(raw);
        primary->has_specialization = true;
    }
    return raw;
}

const std::vector<Declaration*>& SymbolTable::specializations_of(
    const Declaration* primary) const {
    static const std::vector<Declaration*> empty;
    auto it = specializations_.find(primary);
    if (it == specializations_.end()) return empty;
    return it->second;
}

void SymbolTable::note_out_of_line_function(std::string_view leaf,
                                            const Node* fn,
                                            const Scope* owner) {
    if (leaf.empty() || !fn) return;
    auto& v = out_of_line_functions_[std::string(leaf)];
    for (const OutOfLineFunction& e : v) {
        if (e.fn == fn) return;
    }
    v.push_back({fn, owner});
}

const std::vector<SymbolTable::OutOfLineFunction>&
SymbolTable::out_of_line_functions_named(std::string_view leaf) const {
    static const std::vector<OutOfLineFunction> empty;
    auto it = out_of_line_functions_.find(std::string(leaf));
    if (it == out_of_line_functions_.end()) return empty;
    return it->second;
}

void SymbolTable::note_qualified_specialization(std::string_view leaf,
                                                const Node* args, const Node* head) {
    if (leaf.empty()) return;
    if (args) qualified_specialization_heads_[args] = head;
    auto& v = qualified_specializations_[std::string(leaf)];
    for (const Node* e : v) {
        if (e == args) return;
    }
    v.push_back(args);
}

const Node* SymbolTable::qualified_specialization_head(const Node* args) const {
    auto it = qualified_specialization_heads_.find(args);
    return it == qualified_specialization_heads_.end() ? nullptr : it->second;
}

const std::vector<const Node*>& SymbolTable::qualified_specializations_named(
    std::string_view leaf) const {
    static const std::vector<const Node*> empty;
    auto it = qualified_specializations_.find(std::string(leaf));
    if (it == qualified_specializations_.end()) return empty;
    return it->second;
}

void SymbolTable::register_instance(Declaration* primary,
                                    Declaration* instance) {
    if (!primary || !instance) return;
    auto& v = instances_[primary];
    for (Declaration* e : v) {
        if (e == instance) return;
    }
    v.push_back(instance);
}

void SymbolTable::mark_dependent_base_spec(const Node* bs) {
    if (bs) dependent_base_specs_.insert(NodeKey{bs, bs->serial});
}

bool SymbolTable::base_spec_was_dependent(const Node* bs) const {
    return bs
        && dependent_base_specs_.count(NodeKey{bs, bs->serial}) != 0;
}

const std::vector<Declaration*>& SymbolTable::instances_of(
    const Declaration* primary) const {
    static const std::vector<Declaration*> empty;
    auto it = instances_.find(primary);
    if (it == instances_.end()) return empty;
    return it->second;
}

void SymbolTable::bind_template_decl(const Node* template_decl_ast,
                                      Declaration* primary) {
    template_ast_to_primary_[NodeKey{template_decl_ast}] = primary;
}

Declaration* SymbolTable::primary_for_template_decl(
    const Node* template_decl_ast) const {
    auto it = template_ast_to_primary_.find(NodeKey{template_decl_ast});
    return it == template_ast_to_primary_.end() ? nullptr : it->second;
}

std::uint32_t SymbolTable::register_reflection(const Declaration* decl) {
    if (decl == nullptr) return 0;
    auto it = reflection_index_.find(decl);
    if (it != reflection_index_.end()) return it->second;
    const auto id = static_cast<std::uint32_t>(reflection_registry_.size());
    reflection_registry_.push_back(decl);
    reflection_index_[decl] = id;
    return id;
}

const Declaration* SymbolTable::reflection_lookup(std::uint32_t id) const {
    if (id >= reflection_registry_.size()) return nullptr;
    return reflection_registry_[id];
}

std::uint32_t SymbolTable::register_builtin_reflection(std::uint32_t kw_id,
                                                         std::uint32_t modifiers) {
    const std::uint64_t key =
        (static_cast<std::uint64_t>(modifiers) << 32) | kw_id;
    auto it = builtin_reflection_index_.find(key);
    if (it != builtin_reflection_index_.end()) return it->second;
    const auto id = static_cast<std::uint32_t>(reflection_registry_.size());
    reflection_registry_.push_back(nullptr);
    builtin_reflection_index_[key] = id;
    return id;
}

std::string_view SymbolTable::intern(std::string_view s) {
    if (auto it = interned_set_.find(s); it != interned_set_.end()) {
        return *it;
    }
    auto stored = std::make_unique<std::string>(s);
    std::string_view view(*stored);
    interned_storage_.push_back(std::move(stored));
    interned_set_.insert(view);
    return view;
}

namespace {

// #830 — scopes reached from more than one Declaration print ONCE.
// A namespace re-opened N times (and a class declared then defined)
// yields N Declarations whose `introduced_scope` is the SAME unified
// scope; printing the full scope under every one of them made the dump
// size multiplicative down the nesting — ~30 `namespace std` re-openings
// per std/ header set put a single-TU dump at 112MB and a 6-TU
// `--program` dump at 9.7GB, which is where the "superlinear --program
// blow-up" actually lived (the pipeline itself was ~24s). The first
// Declaration to reach a scope prints its body; later ones print the
// `reopen` marker instead.
void print_scope(std::ostream& out, const Scope& scope, int indent,
                 std::unordered_set<const Scope*>& printed);

// Brief text rendering of a type node's leaf identifier for dump
// purposes. NameRef → its text. QualifiedName / TemplateId → head's
// rendering. Anything else → empty (caller falls back).
std::string_view type_leaf_name(const Node* n) {
    if (!n) return {};
    if (n->kind == NodeKind::NameRef) return n->text;
    if ((n->kind == NodeKind::QualifiedName
         || n->kind == NodeKind::TemplateId)
        && !n->children.empty()) {
        return type_leaf_name(n->children[0].get());
    }
    return {};
}

void print_decl(std::ostream& out, const Declaration& d, int indent,
                std::unordered_set<const Scope*>& printed) {
    for (int i = 0; i < indent; ++i) out.put(' ');
    out << "(Decl " << decl_kind_name(d.kind) << ' ' << d.name;
    if (d.is_template) out << " template";
    if (d.is_specialization) out << " specialization";
    if (d.is_dependent) out << " dependent";
    if (d.is_coroutine) {
        out << " coroutine";
        if (d.promise_type_node
            && d.promise_type_node->kind == NodeKind::QualifiedName
            && !d.promise_type_node->children.empty()) {
            std::string_view head = type_leaf_name(
                d.promise_type_node->children[0].get());
            if (!head.empty()) {
                out << " promise=" << head << "::promise_type";
            }
        }
    }
    if (d.introduced_scope) {
        if (printed.insert(d.introduced_scope).second) {
            out << '\n';
            print_scope(out, *d.introduced_scope, indent + 2, printed);
        } else {
            out << " reopen";
        }
    }
    out << ')';
}

void print_scope(std::ostream& out, const Scope& scope, int indent,
                 std::unordered_set<const Scope*>& printed) {
    for (int i = 0; i < indent; ++i) out.put(' ');
    out << "(Scope " << scope_kind_name(scope.kind);

    // Declarations directly in this scope, deterministically ordered by
    // source location so the golden output is stable across runs of an
    // unordered map.
    std::vector<const Declaration*> direct_decls;
    for (const auto& [name, vec] : scope.by_name) {
        for (const Declaration* d : vec) {
            if (d->is_compiler_builtin) continue;
            direct_decls.push_back(d);
        }
    }
    // Stable sort so multiple Decls sharing one source location keep
    // a deterministic order based on `name` (and `Declaration*` as
    // final tie-break) regardless of the unordered_map iteration
    // order, which can shift when the scope's bucket count changes
    // (e.g. the compiler-builtin injection grows `by_name`).
    std::sort(direct_decls.begin(), direct_decls.end(),
              [](const Declaration* a, const Declaration* b) {
                  if (a->location.line != b->location.line)
                      return a->location.line < b->location.line;
                  if (a->location.column != b->location.column)
                      return a->location.column < b->location.column;
                  if (a->name != b->name) return a->name < b->name;
                  return a->creation_order < b->creation_order;
              });

    // Anonymous sub-scopes — Block scopes inside a function body, for
    // example, have no representing Declaration. Show them inline after
    // the named decls so locals declared in nested blocks aren't lost
    // from the dump.
    std::vector<const Scope*> anon_subs;
    for (const Scope* c : scope.children) {
        bool referenced = false;
        for (const Declaration* d : direct_decls) {
            if (d->introduced_scope == c) { referenced = true; break; }
        }
        if (!referenced) anon_subs.push_back(c);
    }

    const bool has_body = !direct_decls.empty() || !anon_subs.empty();
    if (has_body) out << '\n';

    bool first = true;
    for (const Declaration* d : direct_decls) {
        if (!first) out << '\n';
        first = false;
        print_decl(out, *d, indent + 2, printed);
    }
    for (const Scope* sub : anon_subs) {
        if (!first) out << '\n';
        first = false;
        print_scope(out, *sub, indent + 2, printed);
    }
    out << ')';
}

}  // namespace

void SymbolTable::dump(std::ostream& out) const {
    std::unordered_set<const Scope*> printed;
    printed.insert(root_);
    print_scope(out, *root_, 0, printed);
    out << '\n';
}
