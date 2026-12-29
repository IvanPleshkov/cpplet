#include "semantics/abbreviated_templates.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using ast_helpers::is_auto_builtin;   // #1052 D1 — one definition

bool is_constrained_auto(const Node& n) {
    return n.kind == NodeKind::ConstrainedAutoType;
}

bool is_auto_param_type(const Node& n) {
    return is_auto_builtin(n) || is_constrained_auto(n);
}

// `auto` in a parameter type may sit under any stack of pointer /
// reference / cv wrappers (`const auto&`, `auto*`, `auto&&`,
// `const auto* const&`, …). Walk down to the slot holding the `auto`
// (or `Concept auto`) node so the wrappers survive the rewrite and
// only the core gets replaced by the invented parameter name.
// Returns null when the parameter's type is not auto-based.
template<class Slot>
Slot* find_auto_slot(Slot& slot) {
    if (!slot) return nullptr;
    if (is_auto_param_type(*slot)) return &slot;
    const bool is_wrapper = slot->kind == NodeKind::PointerType
        || slot->kind == NodeKind::ReferenceType
        || slot->kind == NodeKind::QualifiedType;
    if (is_wrapper && !slot->children.empty()) {
        return find_auto_slot<Slot>(slot->children[0]);
    }
    return nullptr;
}

// Per-TU pool of synth names. Strings are interned in the
// SymbolTable so the returned `string_view`s stay valid for the
// SymbolTable's lifetime (well past the AST walk).
struct SynthNamePool {
    SymbolTable& st;
    int next = 0;
    std::string_view alloc() {
        std::string raw = "__auto_" + std::to_string(next++);
        return st.intern(raw);
    }
};

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::NameRef;
    n->text = text;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->is_dependent = true;
    return n;
}

NodePtr make_type_param(std::string_view text, const Node& src,
                        bool is_pack = false) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::TemplateTypeParam;
    n->keyword_id = KeywordId::Typename;
    // #737 — `auto... xs` invents a template parameter PACK
    // (`template<class... __auto_N>`), the same `is_pack` mark the
    // parser puts on `class... Ts`. Without it the closure's
    // `operator()` deduced ONE type against three arguments and the
    // call stayed unresolved.
    n->is_pack = is_pack;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = text;
    name->start_loc = src.start_loc;
    name->end_loc = src.end_loc;
    n->children.push_back(std::move(name));
    return n;
}

// Build a `Concept<NameRef synth_name>` TemplateId atom for a
// `Concept auto` parameter.
NodePtr make_concept_atom(std::string_view concept_name,
                            std::string_view synth_name,
                            const Node& src) {
    auto cname = std::make_unique<Node>();
    cname->kind = NodeKind::NameRef;
    cname->text = concept_name;
    cname->start_loc = src.start_loc;
    cname->end_loc = src.end_loc;

    auto arg = make_name_ref(synth_name, src);

    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = src.start_loc;
    args->end_loc = src.end_loc;
    args->children.push_back(std::move(arg));

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = src.start_loc;
    tid->end_loc = src.end_loc;
    tid->children.push_back(std::move(cname));
    tid->children.push_back(std::move(args));
    return tid;
}

NodePtr make_logical_and(NodePtr lhs, NodePtr rhs) {
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::BinaryOp;
    out->punct_id = PunctuatorId::LogicalAnd;
    out->start_loc = lhs->start_loc;
    out->end_loc = rhs->end_loc;
    out->children.push_back(std::move(lhs));
    out->children.push_back(std::move(rhs));
    return out;
}

NodePtr make_requires_clause(NodePtr expr) {
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::RequiresClause;
    out->start_loc = expr->start_loc;
    out->end_loc = expr->end_loc;
    out->children.push_back(std::move(expr));
    return out;
}

NodePtr make_template_param_list(std::vector<NodePtr> params,
                                  const Node& src) {
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::TemplateParamList;
    out->start_loc = src.start_loc;
    out->end_loc = src.end_loc;
    for (auto& p : params) out->children.push_back(std::move(p));
    return out;
}

// In-place rewrite of one FuncDef / FuncDecl with auto params.
// Returns the synth'd TemplateParamList entries + any new constraint
// atoms. Mutates `fn` so each `auto` param-type becomes a
// `NameRef(__auto_N)`.
struct AbbrevHarvest {
    std::vector<NodePtr> new_type_params;
    NodePtr extra_constraint;   // BinaryOp `&&`-conjunction of all
                                //   `Concept<__auto_N>` atoms, or null
                                //   when no constrained-auto params.
};

// #2936 — a constructor is abbreviated exactly as a function is
// ([dcl.fct]/22 names any function declaration with a placeholder
// parameter): `S(auto x)` is `template<class __auto_0> S(__auto_0 x)`.
// Its ParamList is children[1] (ast.h `CtorDef` / `CtorDecl`), not the
// children[2] of a FuncDef / FuncDecl behind the return type.
bool is_constructor(const Node& n) {
    return n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl;
}

bool is_abbreviable(const Node& n) {
    return n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl
        || is_constructor(n);
}

// The function or constructor a modifier list (`explicit`, `static`,
// `friend`, `constexpr`, …) wraps, else null. An abbreviated
// declaration is wrapped modifiers and all —
// TemplateDecl(DeclModifierList(mods, decl)) — because that is the
// shape the parser gives the spelled-out `template<class T> explicit
// S(T)` / `template<class T> static R f(T)` / `template<class T> friend
// R f(X, T)`, and the only order in which the scope builder applies the
// modifiers to the template's Declaration: it matches the modifier
// list's DIRECT child. Wrapped modifiers-outside,
// DeclModifierList(mods, TemplateDecl(…)), `explicit` was dropped
// (#2936), a `static` member template took a `this` parameter so
// `X::sg(41)` bound 41 to `this` and read `k` uninitialised, and a
// `friend` stayed a MEMBER template that `get(x, 2)` never found
// (wave d08). The closure builders wrap a static call operator the
// same way (lower_lambdas.cpp `build_closure_class`).
Node* modified_function(Node& n) {
    if (n.kind != NodeKind::DeclModifierList || n.children.empty()
        || !n.children.back() || !is_abbreviable(*n.children.back())) {
        return nullptr;
    }
    return n.children.back().get();
}

// Does `n` name a parameter of `params`?
bool names_function_parameter(const Node& n, const Node& params) {
    if (n.kind == NodeKind::NameRef
        && std::any_of(params.children.begin(), params.children.end(), [&](const NodePtr& p) {
               return p && p->kind == NodeKind::ParamDecl && p->children.size() >= 2
                   && p->children[1] && p->children[1]->kind == NodeKind::NameRef
                   && !n.text.empty() && p->children[1]->text == n.text;
           })) return true;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_function_parameter(*c, params);
    });
}

// Conjoins `atom` with the trailing requires-clause of `fn`, before what is there.
void add_trailing_constraint(Node& fn, NodePtr atom) {
    for (auto& c : fn.children) {
        if (!c || c->kind != NodeKind::RequiresClause || c->children.empty()) continue;
        c->children[0] = make_logical_and(std::move(atom), std::move(c->children[0]));
        return;
    }
    fn.children.push_back(make_requires_clause(std::move(atom)));
}

AbbrevHarvest harvest_auto_params(Node& fn, SynthNamePool& pool) {
    AbbrevHarvest out;
    const std::size_t params_idx = is_constructor(fn) ? 1 : 2;
    if (fn.children.size() <= params_idx || !fn.children[params_idx]) return out;
    Node& param_list = *fn.children[params_idx];
    if (param_list.kind != NodeKind::ParamList) return out;
    for (auto& pd_ptr : param_list.children) {
        Node& pd = *pd_ptr;
        if (pd.kind != NodeKind::ParamDecl) continue;
        if (pd.children.empty()) continue;
        NodePtr* auto_slot = find_auto_slot(pd.children[0]);
        if (!auto_slot) continue;
        Node& type_slot = **auto_slot;

        std::string_view synth = pool.alloc();
        if (is_constrained_auto(type_slot)) {
            if (type_slot.children.empty() || !type_slot.children[0]) continue;
            // #2707 — the concept is a bare `C`, a qualified `ns::C`,
            // or either with written arguments (`C<X> auto`: the
            // constraint is `C<__auto_N, X>`). Reading `->text` of a
            // QualifiedName / TemplateId spelled an EMPTY concept name,
            // and the empty-named atom constrained nothing.
            const Node& cnode = *type_slot.children[0];
            NodePtr atom = make_concept_atom({}, synth, type_slot);
            if (cnode.kind == NodeKind::TemplateId && cnode.children.size() == 2
                && cnode.children[0] && cnode.children[1]
                && cnode.children[1]->kind == NodeKind::TemplateArgList) {
                atom->children[0] = deep_copy(*cnode.children[0]);
                for (const auto& arg : cnode.children[1]->children)
                    if (arg) atom->children[1]->children.push_back(deep_copy(*arg));
            } else {
                atom->children[0] = deep_copy(cnode);
            }
            // `C auto... xs` constrains every element of the invented
            // pack: the constraint is the fold `(C<__auto_N> && ...)`,
            // [temp.param]/4 — an unexpanded `C<__auto_N>` decided
            // nothing.
            if (pd.is_pack) {
                auto fold = std::make_unique<Node>();
                fold->kind = NodeKind::FoldExpr;
                fold->punct_id = PunctuatorId::LogicalAnd;
                fold->start_loc = atom->start_loc;
                fold->end_loc = atom->end_loc;
                fold->children.push_back(std::move(atom));
                atom = std::move(fold);
            }
            // `same_as<decltype(x)> auto y`: the head does not see `x`.
            if (names_function_parameter(*atom, param_list)) {
                add_trailing_constraint(fn, std::move(atom));
            } else if (out.extra_constraint) {
                out.extra_constraint = make_logical_and(
                    std::move(out.extra_constraint), std::move(atom));
            } else {
                out.extra_constraint = std::move(atom);
            }
        }
        out.new_type_params.push_back(
            make_type_param(synth, type_slot, pd.is_pack));
        // Build the replacement before the assignment: it reads
        // locations out of the node the assignment destroys.
        NodePtr replacement = make_name_ref(synth, type_slot);
        *auto_slot = std::move(replacement);
    }
    return out;
}

// Wrap `fn_owner` (which currently holds a FuncDef / FuncDecl) in a
// fresh TemplateDecl. After this call, `fn_owner` owns the new
// TemplateDecl and the original FuncDef sits as its wrapped child.
NodePtr wrap_in_template_decl(NodePtr fn,
                                std::vector<NodePtr> type_params,
                                NodePtr requires_clause) {
    auto pl = make_template_param_list(std::move(type_params), *fn);
    auto td = std::make_unique<Node>();
    td->kind = NodeKind::TemplateDecl;
    td->start_loc = pl->start_loc;
    td->end_loc = fn->end_loc;
    td->children.push_back(std::move(pl));
    if (requires_clause) {
        td->children.push_back(std::move(requires_clause));
    }
    td->children.push_back(std::move(fn));
    return td;
}

// Extend an existing TemplateDecl's TemplateParamList with the
// synth'd type params and conjoin the synth'd constraint into its
// RequiresClause.
void extend_template_decl(Node& td,
                            std::vector<NodePtr> type_params,
                            NodePtr extra_constraint) {
    if (td.children.empty()) return;
    Node& pl = *td.children[0];
    if (pl.kind != NodeKind::TemplateParamList) return;
    for (auto& tp : type_params) pl.children.push_back(std::move(tp));
    if (!extra_constraint) return;
    // Locate existing RequiresClause (children[1] when present)
    // and AND-conjoin; otherwise insert a fresh RequiresClause.
    if (td.children.size() >= 3
        && td.children[1]->kind == NodeKind::RequiresClause) {
        Node& rc = *td.children[1];
        if (!rc.children.empty()) {
            rc.children[0] = make_logical_and(std::move(rc.children[0]),
                                                std::move(extra_constraint));
        } else {
            rc.children.push_back(std::move(extra_constraint));
        }
    } else {
        auto rc = make_requires_clause(std::move(extra_constraint));
        td.children.insert(td.children.begin() + 1, std::move(rc));
    }
}

// One declaration's step: a FuncDef / FuncDecl / CtorDef / CtorDecl
// (or one under a modifier list, `modified_function`) with
// auto params in `slot` is wrapped (the slot then owns the new
// TemplateDecl); a TemplateDecl whose wrapped function has auto params
// is extended. True when the declaration changed.
bool abbreviate_slot(NodePtr& slot, SynthNamePool& pool) {
    if (!slot) return false;
    Node& child = *slot;
    Node* fn = is_abbreviable(child) ? &child : modified_function(child);
    if (fn) {
        AbbrevHarvest h = harvest_auto_params(*fn, pool);
        if (h.new_type_params.empty()) return false;
        NodePtr requires_clause = h.extra_constraint
            ? make_requires_clause(std::move(h.extra_constraint))
            : nullptr;
        slot = wrap_in_template_decl(std::move(slot),
                                     std::move(h.new_type_params),
                                     std::move(requires_clause));
        return true;
    }
    if (child.kind == NodeKind::TemplateDecl
        && child.children.size() >= 2) {
        // The wrapped decl is the last child (handles optional
        // RequiresClause in the middle). A written template head over a
        // modifier list — `template<class U> static int f(U, auto)`,
        // `template<class U> friend int g(X, U, auto)` — is extended
        // whatever the modifiers: wrapping the FuncDef inside it again
        // nested a second TemplateDecl under the modifier list, and
        // the member was never found (wave d08).
        Node& wrapped = *child.children.back();
        Node* inner = is_abbreviable(wrapped) ? &wrapped
                                              : modified_function(wrapped);
        if (inner) {
            AbbrevHarvest h = harvest_auto_params(*inner, pool);
            if (h.new_type_params.empty()) return false;
            extend_template_decl(child, std::move(h.new_type_params),
                                 std::move(h.extra_constraint));
            return true;
        }
    }
    return false;
}

// Walk the parent node, mutating its children in place. For each
// function or constructor with auto params, wrap it; for each
// TemplateDecl with an auto-param wrapped decl, extend it. Recurses
// into every child so nested namespaces / class bodies / blocks are
// handled.
void walk(Node& parent, SynthNamePool& pool) {
    for (std::size_t i = 0; i < parent.children.size(); ++i) {
        abbreviate_slot(parent.children[i], pool);
        walk(*parent.children[i], pool);
    }
}

// #2723 — a constrained placeholder that types a VARIABLE or a
// function's RETURN (`C auto x = e;`, `const C auto& r = v;`,
// `C decltype(auto) d = e;`, `for (C auto x : r)`, `new C auto(e)`, `C auto f()`)
// deduces exactly as the bare `auto` it constrains
// ([dcl.type.auto.deduct]/2), so the slot becomes that `auto` again and
// every deduction site reads it unchanged. The type-constraint rides
// along as the `auto` node's ONE child, where `resolve_auto.cpp` checks
// it against the deduced type (`check_placeholder_constraint`). A
// parameter's `C auto` is not touched: it is the abbreviation
// rewrite's (above).
void unconstrain_placeholder_slot(NodePtr& slot) {
    NodePtr* s = &slot;
    while (*s) {
        Node& n = **s;
        if (n.kind == NodeKind::ConstrainedAutoType) {
            auto a = std::make_unique<Node>();
            a->kind = NodeKind::BuiltinType;
            a->keyword_id = KeywordId::Auto;
            a->start_loc = n.start_loc;
            a->end_loc = n.end_loc;
            if (!n.children.empty() && n.children[0])
                a->children.push_back(std::move(n.children[0]));
            *s = std::move(a);
            return;
        }
        const bool is_wrapper = n.kind == NodeKind::PointerType
            || n.kind == NodeKind::ReferenceType
            || n.kind == NodeKind::QualifiedType
            || n.kind == NodeKind::DecltypeExpr;
        if (!is_wrapper || n.children.empty()) return;
        s = &n.children[0];
    }
}

void unconstrain_placeholders_walk(Node& n) {
    if ((n.kind == NodeKind::VarDecl || n.kind == NodeKind::FuncDef
         || n.kind == NodeKind::FuncDecl
         || n.kind == NodeKind::RangeForStmt)
        && !n.children.empty()) {
        unconstrain_placeholder_slot(n.children[0]);
    }
    const std::size_t allocated = n.is_pack ? 1 : 0;   // behind the arguments of a placement form
    if (n.kind == NodeKind::NewExpr && n.children.size() > allocated) unconstrain_placeholder_slot(n.children[allocated]);
    for (auto& c : n.children)
        if (c) unconstrain_placeholders_walk(*c);
}

bool names(const Node& n, std::string_view name) {
    return (n.kind == NodeKind::NameRef && n.text == name)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names(*c, name); });
}

NodePtr make_list(NodeKind kind, NodePtr first, NodePtr second, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    if (first) n->children.push_back(std::move(first));
    if (second) n->children.push_back(std::move(second));
    return n;
}

// `template <class T, int N = 3>` without the default arguments, each parameter with a name.
NodePtr head_without_defaults(SymbolTable& st, const Node& head) {
    NodePtr out = deep_copy(head);
    for (std::size_t i = 0; i < out->children.size(); ++i) {
        Node& p = *out->children[i];
        const std::size_t name = p.kind == NodeKind::TemplateTypeParam ? 0 : 1;
        while (p.children.size() > name + 1) p.children.pop_back();
        if (p.children.size() == name)
            p.children.push_back(make_name_ref(st.intern("__tbase" + std::to_string(i)), p));
    }
    return out;
}

// The declarations that name the base `spec`, a BaseSpec with a decltype-specifier, of the class
// `cls`; `head`: the parameters of the class template. `pack`: `: decltype(f(Ts()))...`, an alias
// of one element.
void name_decltype_base(SymbolTable& st, Node& spec, const Node& cls, const Node* head, bool pack,
                        std::vector<NodePtr>& before) {
    const Node* own = cls.children[0].get();
    if (own->kind == NodeKind::TemplateId && !own->children.empty() && own->children[0]) own = own->children[0].get();
    const std::string_view class_name = own->kind == NodeKind::NameRef ? own->text : std::string_view{};
    NodePtr operand = std::move(spec.children[0]);
    const Node& at = *operand;
    NodePtr params = head && !head->children.empty() ? head_without_defaults(st, *head) : nullptr;
    // `struct D : decltype(base_of<D>())`: the class is declared before its bases.
    if (own == cls.children[0].get() && names(*operand, class_name)) {
        NodePtr declared = make_list(NodeKind::ClassDecl, deep_copy(*own), nullptr, cls);
        declared->keyword_id = cls.keyword_id;
        before.push_back(params ? make_list(NodeKind::TemplateDecl, deep_copy(*params), std::move(declared), cls)
                                : std::move(declared));
    }
    NodePtr args = params ? make_list(NodeKind::TemplateArgList, nullptr, nullptr, at) : nullptr;
    for (std::size_t i = 0; params && i < params->children.size();) {
        Node& p = *params->children[i];
        NodePtr arg = deep_copy(*p.children[p.kind == NodeKind::TemplateTypeParam ? 0 : 1]);
        if (p.is_pack && pack && !names(*operand, arg->text)) {
            params->children.erase(params->children.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        if (p.is_pack && !pack) arg = make_list(NodeKind::PackExpansion, std::move(arg), nullptr, at);
        if (pack) p.is_pack = false;
        args->children.push_back(std::move(arg));
        ++i;
    }
    const std::string_view name = st.intern("__base_" + std::string(class_name) + "_" + std::to_string(at.start_loc.line)
                                            + "_" + std::to_string(at.start_loc.column));
    const auto named = [&] {
        NodePtr n = make_name_ref(name, at);
        n->is_dependent = false;   // as written: `mark_dependent_names` decides
        return n;
    };
    spec.children[0] = params ? make_list(NodeKind::TemplateId, named(), std::move(args), at) : named();
    NodePtr alias = make_list(NodeKind::UsingAliasDecl, named(), std::move(operand), at);
    before.push_back(params ? make_list(NodeKind::TemplateDecl, std::move(params), std::move(alias), at)
                            : std::move(alias));
}

// `before`: what is to be declared before the declaration that `n` is in; `head`: the parameters of
// the template that `n` declares.
void name_decltype_bases_in(SymbolTable& st, Node& n, const Node* head, std::vector<NodePtr>& before) {
    if (n.kind == NodeKind::ClassDecl && n.children.size() > 1 && n.children[0]) {
        for (std::size_t i = 1; i < n.children.size(); ++i) {
            Node* const c = n.children[i].get();
            if (!c || (c->kind != NodeKind::BaseSpec && c->kind != NodeKind::BaseSpecList)) continue;
            const auto visit = [&](Node& spec, bool pack) {
                if (spec.kind == NodeKind::BaseSpec && !spec.children.empty() && spec.children[0]
                    && spec.children[0]->kind == NodeKind::DecltypeExpr)
                    name_decltype_base(st, spec, n, head, pack, before);
            };
            visit(*c, false);
            for (std::size_t k = 0; c->kind == NodeKind::BaseSpecList && k < c->children.size(); ++k) {
                Node& entry = *c->children[k];
                const bool pack = entry.kind == NodeKind::PackExpansion && !entry.children.empty() && entry.children[0];
                visit(pack ? *entry.children[0] : entry, pack);
            }
        }
    }
    const bool list = n.kind == NodeKind::Root || n.kind == NodeKind::NamespaceBody || n.kind == NodeKind::ClassBody
        || n.kind == NodeKind::Block;
    const Node* const own_head = n.kind == NodeKind::TemplateDecl && !n.children.empty() ? n.children[0].get() : nullptr;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        std::vector<NodePtr> here;
        name_decltype_bases_in(st, *n.children[i], own_head, list ? here : before);
        for (NodePtr& d : here) {
            n.children.insert(n.children.begin() + static_cast<std::ptrdiff_t>(i), std::move(d));
            ++i;
        }
    }
}

}  // namespace

void name_decltype_bases(SymbolTable& st, Node& root) {
    std::vector<NodePtr> none;
    name_decltype_bases_in(st, root, nullptr, none);
}

namespace {

// The slot of the declarator-id of `d`: `n::C<T>::f` of its out-of-line definition.
const Node* declarator_id(const Node& d) {
    const auto at = [&](std::size_t i) { return i < d.children.size() ? d.children[i].get() : nullptr; };
    switch (d.kind) {
        case NodeKind::FuncDecl: case NodeKind::FuncDef: case NodeKind::VarDecl: return at(1);
        case NodeKind::CtorDecl: case NodeKind::CtorDef: case NodeKind::ClassDecl:
        case NodeKind::OutOfLineDtorDef: return at(0);
        default: return nullptr;
    }
}

// The names of a declarator-id, without those among template arguments.
void names_of_declarator_id(const Node& id, std::set<std::string_view>& out) {
    if (id.kind == NodeKind::NameRef) out.insert(id.text);
    if (id.kind == NodeKind::TemplateArgList) return;
    for (const auto& c : id.children) if (c) names_of_declarator_id(*c, out);
}

// Behind the template heads and the specifiers in front of it.
const Node* templated_declaration(const Node& tpl) {
    const Node* n = &tpl;
    while (n && (n->kind == NodeKind::TemplateDecl || n->kind == NodeKind::DeclModifierList))
        n = n->children.empty() ? nullptr : n->children.back().get();
    return n;
}

bool is_out_of_line(const Node& declaration) {
    const Node* const id = declarator_id(declaration);
    return declaration.kind == NodeKind::OutOfLineDtorDef
        || (id && (id->kind == NodeKind::QualifiedName
                   || (id->kind == NodeKind::TemplateId && !id->children.empty() && id->children[0]
                       && id->children[0]->kind == NodeKind::QualifiedName)));
}

void collect_names_defined_out_of_line(const Node& n, std::set<std::string_view>& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        const Node* const d = templated_declaration(n);
        if (d && is_out_of_line(*d)) names_of_declarator_id(*declarator_id(*d), out);
        return;
    }
    if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl && n.kind != NodeKind::NamespaceBody) return;
    for (const auto& c : n.children) if (c) collect_names_defined_out_of_line(*c, out);
}

void rename_all(Node& n, std::string_view from, std::string_view to) {
    if (n.kind == NodeKind::NameRef && n.text == from) n.text = to;
    for (auto& c : n.children) if (c) rename_all(*c, from, to);
}

struct ParameterNamer {
    SymbolTable& st;
    std::set<std::string_view> defined_out_of_line;

    bool may_be_defined_elsewhere(const Node& tpl) const {
        const Node* const d = tpl.kind == NodeKind::TemplateDecl ? templated_declaration(tpl) : nullptr;
        if (!d) return false;
        if (is_out_of_line(*d)) return true;
        const Node* const id = declarator_id(*d);
        std::set<std::string_view> names;
        if (id) names_of_declarator_id(*id, names);
        // `operator()` and a conversion function have no name of their own to ask for.
        if (names.empty()) return !defined_out_of_line.empty() && d->kind != NodeKind::ClassDecl;
        return std::any_of(names.begin(), names.end(), [&](std::string_view s) { return defined_out_of_line.count(s) != 0; });
    }

    // `depth`: how many template heads there are around this one.
    void walk(Node& n, std::size_t depth) {
        const bool heads = n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::LambdaExpr;
        const bool has_head = heads && std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::TemplateParamList; });
        for (auto& c : n.children) if (c) walk(*c, depth + (has_head ? 1 : 0));
        if (!has_head) return;
        const std::string level = depth ? "_" + std::to_string(depth) : std::string();
        const bool all = may_be_defined_elsewhere(n);
        for (const auto& list : n.children) {
            if (!list || list->kind != NodeKind::TemplateParamList) continue;
            for (std::size_t i = 0; i < list->children.size(); ++i) {
                Node* const p = list->children[i].get();
                if (!p) continue;
                if (const Node* const has = ast_helpers::template_param_name_node(*p)) {
                    // The parser counts the parameters of one head only.
                    const std::string_view old = has->text;
                    if (depth && (old == "__nttp" + std::to_string(i) || old == "__tparam" + std::to_string(i)))
                        rename_all(n, old, st.intern(std::string(old) + level));
                    continue;
                }
                if (!p->is_pack && !all) continue;
                const std::size_t slot = p->kind == NodeKind::TemplateTypeParam ? 0 : 1;
                if ((p->kind != NodeKind::TemplateTypeParam && p->kind != NodeKind::TemplateTemplateParam)
                    || p->children.size() < slot || (p->is_pack && p->children.size() != slot))
                    continue;
                NodePtr name = make_name_ref(st.intern((p->is_pack ? "__tpack" : "__tparam") + std::to_string(i) + level), *p);
                name->is_dependent = false;   // as written: `mark_dependent_names` decides
                name->tu_order = p->tu_order;
                p->children.insert(p->children.begin() + static_cast<std::ptrdiff_t>(slot), std::move(name));
            }
        }
    }
};

}  // namespace

NodePtr type_constraint_of(const Node& parameter) {
    if (parameter.kind != NodeKind::TemplateNonTypeParam || parameter.children.size() < 2) return nullptr;
    const auto names_something = [](const Node& n) {
        return n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName; };
    const Node& written = *parameter.children[0];
    const bool id = written.kind == NodeKind::TemplateId && written.children.size() == 2 && written.children[0]
        && written.children[1] && written.children[1]->kind == NodeKind::TemplateArgList;
    const Node& head = id ? *written.children[0] : written;
    if (parameter.children[1]->kind != NodeKind::NameRef || !names_something(head)) return nullptr;
    NodePtr atom = make_concept_atom({}, parameter.children[1]->text, parameter);
    atom->children[0] = deep_copy(head);
    for (std::size_t i = 0; id && i < written.children[1]->children.size(); ++i)
        if (written.children[1]->children[i])
            atom->children[1]->children.push_back(deep_copy(*written.children[1]->children[i]));
    return atom;
}

NodePtr take_type_constraint(Node& parameter, NodePtr atom) {
    if (parameter.is_pack) {   // every element: `(C<Ts> && ...)`
        auto fold = std::make_unique<Node>();
        fold->kind = NodeKind::FoldExpr;
        fold->punct_id = PunctuatorId::LogicalAnd;
        fold->children.push_back(std::move(atom));
        atom = std::move(fold);
    }
    parameter.kind = NodeKind::TemplateTypeParam;
    parameter.keyword_id = KeywordId::Typename;
    parameter.children.erase(parameter.children.begin());
    return atom;
}

namespace {

// Is `C` in the head of a lambda, `[]<C T>`, a concept? Read from the tree, before there are scopes.
class LambdaHeads {
public:
    explicit LambdaHeads(Node& root) : root_(root) {}
    void rewrite() { walk(root_); }

private:
    struct Declared { std::vector<std::string_view> within; bool is_concept; };
    Node& root_;
    bool collected_ = false;
    std::map<std::string_view, std::vector<Declared>> declared_;
    std::vector<std::string_view> within_, parameters_;

    static const Node* declared_name(const Node& n) {
        const std::size_t at = n.kind == NodeKind::TypedefDecl ? 1 : 0;
        switch (n.kind) {
        case NodeKind::ConceptDecl: case NodeKind::ClassDecl: case NodeKind::EnumDecl: case NodeKind::UsingAliasDecl:
        case NodeKind::TypedefDecl: break;
        default: return nullptr;
        }
        const Node* const name = at < n.children.size() ? n.children[at].get() : nullptr;
        return name && name->kind == NodeKind::NameRef ? name : nullptr;
    }
    void collect(const Node& n) {
        const Node* const name = declared_name(n);
        if (name) declared_[name->text].push_back({within_, n.kind == NodeKind::ConceptDecl});
        const std::size_t before = within_.size();
        if (n.kind == NodeKind::ClassDecl && name) within_.push_back(name->text);
        if (n.kind == NodeKind::NamespaceDecl && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef) within_.push_back(n.children[0]->text);
        for (const NodePtr& c : n.children) if (c) collect(*c);
        within_.resize(before);
    }
    bool names_a_concept(const Node& head) {
        std::vector<std::string_view> path;
        if (head.kind == NodeKind::NameRef) path.push_back(head.text);
        for (std::size_t i = 0; head.kind == NodeKind::QualifiedName && i < head.children.size(); ++i) {
            if (!head.children[i] || head.children[i]->kind != NodeKind::NameRef) return false;
            path.push_back(head.children[i]->text);
        }
        if (path.empty()) return false;
        const std::string_view last = path.back();
        path.pop_back();
        if (path.empty() && std::find(parameters_.begin(), parameters_.end(), last) != parameters_.end()) return false;
        if (!collected_) collect(root_);
        collected_ = true;
        const auto found = declared_.find(last);
        if (found == declared_.end()) return false;
        // `std::ranges::range` is one in `std`, in `ranges`; there may be inline namespaces between them.
        const auto fits = [&](const Declared& d) {
            std::size_t next = 0;
            for (const std::string_view s : d.within) next += next < path.size() && s == path[next];
            return next == path.size();
        };
        std::size_t concepts = 0, types = 0;
        for (const Declared& d : found->second) if (fits(d)) ++(d.is_concept ? concepts : types);
        if (concepts + types == 0)   // through an alias of a namespace
            for (const Declared& d : found->second) ++(d.is_concept ? concepts : types);
        return concepts != 0 && types == 0;
    }
    void walk(Node& n) {
        const std::size_t before = parameters_.size();
        Node* params = nullptr;
        for (const NodePtr& c : n.children)
            if (c && c->kind == NodeKind::TemplateParamList) params = c.get();
        // The constraints of a head come in their order, and before the written ones ([temp.constr.decl]/3).
        NodePtr all;
        for (std::size_t i = 0; params && i < params->children.size(); ++i) {
            if (!params->children[i]) continue;
            Node& p = *params->children[i];
            NodePtr atom = n.kind == NodeKind::LambdaExpr ? type_constraint_of(p) : nullptr;
            if (atom && names_a_concept(*atom->children[0])) {
                atom = take_type_constraint(p, std::move(atom));
                all = all ? make_logical_and(std::move(all), std::move(atom)) : std::move(atom);
            }
            if (const Node* const name = ast_helpers::template_param_name_node(p)) parameters_.push_back(name->text);
        }
        if (all) add(n, std::move(all));
        for (const NodePtr& c : n.children) if (c) walk(*c);
        parameters_.resize(before);
    }
    static void add(Node& lambda, NodePtr constraint) {
        const auto is = [](NodeKind kind) { return [kind](const NodePtr& c) { return c && c->kind == kind; }; };
        auto clause = std::find_if(lambda.children.begin(), lambda.children.end(), is(NodeKind::RequiresClause));
        if (clause == lambda.children.end()) {
            const auto list = std::find_if(lambda.children.begin(), lambda.children.end(), is(NodeKind::ParamList));
            if (list != lambda.children.end())
                lambda.children.insert(list + 1, make_requires_clause(std::move(constraint)));
            return;
        }
        NodePtr& slot = (*clause)->children[0];
        slot = make_logical_and(std::move(constraint), std::move(slot));
    }
};

}  // namespace

void constrain_lambda_heads(Node& root) { LambdaHeads(root).rewrite(); }

void name_unnamed_parameters(SymbolTable& st, Node& root) {
    ParameterNamer namer{st, {}};
    collect_names_defined_out_of_line(root, namer.defined_out_of_line);
    namer.walk(root, 0);
}

void unconstrain_declared_placeholders(Node& root) {
    unconstrain_placeholders_walk(root);
}

void abbreviate_function_templates(SymbolTable& st, Node& root) {
    SynthNamePool pool{st};
    walk(root, pool);
}

bool abbreviate_function_template(SymbolTable& st, NodePtr& decl) {
    SynthNamePool pool{st};
    return abbreviate_slot(decl, pool);
}

// #1517: the same placeholder test used by the abbreviation rewrite, before
// that rewrite has synthesized a TemplateDecl (notably for generic lambdas).
bool has_placeholder_parameters(const Node& params) {
    if (params.kind != NodeKind::ParamList) return false;
    for (const auto& entry : params.children) {
        if (!entry || entry->kind != NodeKind::ParamDecl) continue;
        const Node& parameter = *entry;
        if (!parameter.children.empty()
            && find_auto_slot(parameter.children[0])) return true;
    }
    return false;
}
