#include "semantics/apply_ctad.h"

#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/lookup.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <unordered_map>
#include <algorithm>
#include <cstdint>
#include <string_view>
#include <vector>
#include <unordered_set>
#include <utility>

namespace semantics {

namespace {

// CTAD precedes call materialization. Use the shared unevaluated call
// ranker to obtain argument types, including calls such as std::move.
const Declaration* resolved_class_template_primary(const Node& type_n);
bool names_injected_class(const Node& type_n, const Declaration* d,
                          const Scope* scope);
// Does `n` name a class template that stands for a class to be deduced?
bool names_undeduced_class(const Node& n, const Scope* scope) {
    const Declaration* primary = resolved_class_template_primary(n);
    return primary && !names_injected_class(n, primary, scope);
}
// `R<I>` for `mk(b.f())` whose argument has no type yet names a parameter of `mk`.
bool names_a_parameter_of_another_template(const Node& type, const Scope* scope) {
    if (type.kind == NodeKind::NameRef && type.is_dependent) {
        const Declaration* seen = nullptr;
        for (const Scope* s = scope; s && !seen; s = s->parent)
            if (const auto* hits = s->find_direct(type.text); hits && !hits->empty()) seen = hits->front();
        return !seen || (type.resolved_decl && type.resolved_decl != seen);
    }
    for (const auto& c : type.children)
        if (c && names_a_parameter_of_another_template(*c, scope)) return true;
    return false;
}
// `vt<T>` of a variable template in the body of a template stands for its own type.
bool names_variable_template(const Node& type) {
    if (type.kind != NodeKind::TemplateId || type.children.empty() || !type.children[0]) return false;
    const Node* head = type.children[0].get();
    if (head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
        head = head->children.back().get();
    return head->resolved_decl && head->resolved_decl->kind == DeclKind::Variable;
}
// `T`, `typename X<T>::type`, `decltype(e)`: a reference in some instances. Only there an
// argument of this type has the type of the expression.
bool may_be_a_reference_in_an_instance(const Node& type) {
    const Node* head = &type;
    if (type.kind == NodeKind::TemplateId && !type.children.empty() && type.children[0]) {
        head = type.children[0].get();
        if (head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
            head = head->children.back().get();
        const Declaration* const d = head->resolved_decl;
        if (!d || !d->ast_node || d->ast_node->kind != NodeKind::UsingAliasDecl) return false;
    } else if (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName
               && type.kind != NodeKind::DecltypeExpr) {
        return false;
    }
    return tree_has_dependent_name_ref(type);
}
// The type of the argument `arg`, no reference ([expr.type]/1), and whether it is an lvalue.
NodePtr ctad_argument_type(const Node& arg, SymbolTable& st, const Scope* scope, bool* lvalue = nullptr) {
    if (typed_by_a_dependent_call(arg)) return nullptr;   // `Box(g(t))` in a template: each instance finds its own `g`
    UnevaluatedOperandScope typing(scope);
    const long guesses = undecided_alias_pick_count();
    NodePtr type = infer_operand_type(arg, st, scope);
    // `Box a(f<B>(1));` with `template <class C> cond_t<is_same<C, Box<int>>::value, int, double> f(int);`, before `B` has a
    // type: taken on a guess when no later round knows better.
    if (const InstanceRegistry* const registry = st.instance_registry();
        undecided_alias_pick_count() != guesses && registry && !registry->arguments_are_final()) {
        registry->note_argument_without_verdict();
        return nullptr;
    }
    // `Box{…}` whose own arguments are not deduced yet has no type, and
    // `Box{…}.get()` has one in terms of the parameters of `Box`.
    const Node* named = type.get();
    while (named && (named->kind == NodeKind::ReferenceType || named->kind == NodeKind::QualifiedType)
           && !named->children.empty())
        named = named->children[0].get();
    if (named && (names_undeduced_class(*named, scope)
                  || names_a_parameter_of_another_template(*named, scope)
                  || names_variable_template(*named) || type_contains_auto_anchor(*named)
                  || semantics::has_undeduced_argument(*named, scope) || may_be_a_reference_in_an_instance(*named)))
        return nullptr;
    if (type && lvalue) *lvalue = arg_is_lvalue_for_deduction(arg, *type, st, scope);
    if (!type) return nullptr;
    if (type->kind == NodeKind::DecltypeExpr)
        if (NodePtr answer = infer_decltype_type(*type, st, scope, st.instance_registry())) type = std::move(answer);
    // Its referent, also where a name stands for the reference: `R r = x;`, `using R = int&;`.
    if (type->kind != NodeKind::ReferenceType) {
        auto reference = std::make_unique<Node>();
        reference->kind = NodeKind::ReferenceType;
        reference->punct_id = PunctuatorId::Amp;
        reference->children.push_back(std::move(type));
        type = std::move(reference);
    }
    if (NodePtr collapsed = collapsed_reference_argument(*type, st, scope)) type = std::move(collapsed);
    return std::move(type->children[0]);
}

// [temp.deduct.call]/2.3 — a parameter by value: the argument's top-level
// cv is no part of the type it is deduced from.
const Node& argument_for(const Node& param_type, const Node& arg_type) {
    const Node* from = &arg_type;
    if (param_type.kind != NodeKind::ReferenceType)
        while (from->kind == NodeKind::QualifiedType && !from->children.empty() && from->children[0])
            from = from->children[0].get();
    return *from;
}

using NameSet = std::unordered_set<std::string_view>;

// Deduces `names` from the parameter `param` of a guide and the argument `arg`. A `T&&`
// takes an lvalue as `T = A&` only for a parameter of the guide's own, `own`: that of the
// class makes no forwarding reference ([temp.deduct.call]/3), and binds no lvalue.
bool deduce_parameter(const Node& param, const Node& arg, const NameSet& names, const NameSet& own,
                      SubstitutionMap& mapping, std::vector<NodePtr>& owned, SymbolTable& st, const Scope* scope,
                      SubstitutionPackMap* packs = nullptr) {
    // `"abc"` at `const C (&)[N]` is an array: a reference takes it undecayed (/2).
    NodePtr type = undecayed_string_literal_arg(arg, param);
    bool lvalue = false;
    if (!type) type = ctad_argument_type(arg, st, scope, &lvalue);
    if (!type) return false;
    if (lvalue) {
        std::vector<NodePtr> storage;
        const ReferenceParamKind kind = classify_reference_param(param, own, storage, nullptr);
        lvalue = kind == ReferenceParamKind::Forwarding;
        if (!lvalue && type->kind != NodeKind::FunctionType
            && (kind == ReferenceParamKind::RValue
                || classify_reference_param(param, names, storage, nullptr) == ReferenceParamKind::Forwarding))
            return false;
    }
    owned.push_back(std::move(type));
    return deduce_pattern_public(param, argument_for(param, *owned.back()), names, mapping, owned,
                                 st.target_info(), /*strict_partial_spec=*/false, packs, lvalue);
}

// Deduces the pack `name` from the arguments after the first `before` ones, each of them
// matched with `pattern`: `Ts`, `Ts&&`, `const Ts&`, `Box<Ts>`.
bool deduce_pack(const Node& pattern, std::string_view name, const Node& args_holder, std::size_t before,
                 const NameSet& own, const SubstitutionMap& mapping, SubstitutionPackMap& packs,
                 std::vector<NodePtr>& owned, SymbolTable& st, const Scope* scope) {
    std::vector<const Node*> elements;
    std::size_t at = 0;
    for (const auto& arg : args_holder.children) {
        if (!arg || at++ < before) continue;
        SubstitutionMap one = mapping;
        one.erase(name);
        if (!deduce_parameter(pattern, *arg, {name}, own.count(name) ? NameSet{name} : NameSet{}, one, owned, st, scope)
            || !one.count(name)) return false;
        elements.push_back(one[name]);
    }
    packs[name] = std::move(elements);
    return true;
}

bool names_parameter(const Node& n, std::string_view name) {
    return (n.kind == NodeKind::NameRef && n.text == name)
        || std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && names_parameter(*c, name); });
}

// Find the first child of `n` with the given kind.
const Node* first_child_of_kind(const Node& n, NodeKind k) {
    for (const auto& c : n.children) {
        if (c && c->kind == k) return c.get();
    }
    return nullptr;
}

// Extract the parameter's identifier NameRef. Schemas (see
// scope_builder.cpp's TemplateParamList sweep):
//   TemplateTypeParam    children[0] = NameRef name
//   TemplateNonTypeParam children[0] = Type, children[1] = NameRef name
const Node* param_name(const Node& tp) {
    if (tp.kind == NodeKind::TemplateTypeParam) {
        if (!tp.children.empty()) {
            const Node* c = tp.children[0].get();
            if (c && c->kind == NodeKind::NameRef) return c;
        }
    } else if (tp.kind == NodeKind::TemplateNonTypeParam) {
        if (tp.children.size() >= 2) {
            const Node* c = tp.children[1].get();
            if (c && c->kind == NodeKind::NameRef) return c;
        }
    }
    return nullptr;
}

// Aggregate single-array-field shape detector. Matches templates of
// shape `template<class T, ANY_NTTP N> struct C { T elems[N]; … };`.
// Returns true with `out_*` set when the shape matches.
bool match_array_shape(const Declaration& primary,
                       std::string_view& out_type_param,
                       std::string_view& out_size_param) {
    if (!primary.is_template) return false;
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return false;
    if (td->children.size() < 2) return false;
    const Node& pl = *td->children[0];
    if (pl.kind != NodeKind::TemplateParamList) return false;
    if (pl.children.size() < 2) return false;
    const Node* p0 = pl.children[0].get();
    const Node* p1 = pl.children[1].get();
    if (!p0 || !p1) return false;
    if (p0->kind != NodeKind::TemplateTypeParam) return false;
    if (p1->kind != NodeKind::TemplateNonTypeParam) return false;
    const Node* p0n = param_name(*p0);
    const Node* p1n = param_name(*p1);
    if (!p0n || !p1n) return false;
    const Node& cls = *td->children[1];
    if (cls.kind != NodeKind::ClassDecl) return false;
    const Node* body = first_child_of_kind(cls, NodeKind::ClassBody);
    if (!body) return false;
    std::size_t field_count = 0;
    const Node* the_field = nullptr;
    for (const auto& m : body->children) {
        const Node* c = ast_helpers::nonstatic_data_member(m.get());  // #785
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (field_count == 0) the_field = c;
        ++field_count;
        if (field_count > 1) return false;
    }
    if (field_count != 1 || !the_field) return false;
    if (the_field->children.empty()) return false;
    const Node& fty = *the_field->children[0];
    if (fty.kind != NodeKind::ArrayType) return false;
    if (fty.children.size() < 2) return false;
    const Node& elem_n = *fty.children[0];
    const Node& size_n = *fty.children[1];
    if (elem_n.kind != NodeKind::NameRef) return false;
    if (size_n.kind != NodeKind::NameRef) return false;
    if (elem_n.text != p0n->text) return false;
    if (size_n.text != p1n->text) return false;
    out_type_param = p0n->text;
    out_size_param = p1n->text;
    return true;
}

// Resolve the type-slot NameRef / QualifiedName to a class
// Declaration (the primary template). Returns null when the slot
// isn't a name-shape, doesn't resolve, or resolves to a non-class.
const Declaration* resolved_class_template_primary(const Node& type_n) {
    const Declaration* d = nullptr;
    const Declaration* leaf_d = nullptr;
    if (type_n.kind == NodeKind::NameRef) {
        d = type_n.resolved_decl;
    } else if (type_n.kind == NodeKind::QualifiedName
                && !type_n.children.empty()
                && type_n.children.back()) {
        d = type_n.resolved_decl;
        leaf_d = type_n.children.back()->resolved_decl;
    } else {
        return nullptr;
    }
    // Prefer the leaf-NameRef binding when the QN-level one is missing
    // or is a non-template alias (e.g. `std::pmr::vector` using-alias).
    if (!d || !d->is_template) {
        if (leaf_d && leaf_d->is_template) d = leaf_d;
    }
    // Specialisation → walk to primary.
    if (d && d->kind == DeclKind::Type && !d->is_template
        && d->specialization_of) {
        d = d->specialization_of;
    }
    // Forward-decl / friend-class / multi-path-#include fallback: a
    // class template may have several `Declaration`s registered for
    // the same name in the same scope — e.g. an inner `friend class
    // vector;` adds a non-template entry, or a partial-spec body
    // contributes a duplicate. The resolver's pinned decl can latch
    // onto whichever one came first, and that one's `is_template`
    // flag may never have been flipped by `register_template_decl`.
    // Walk the owning scope's same-name hits and pick the first one
    // that IS marked as a class template. (With `--program` the scope has
    // the names of the unnamed namespaces of all files.)
    const auto of_this_file = [&](const Declaration& cand) {
        return !cand.tu_local_index || cand.tu_local_index == d->tu_local_index;
    };
    if (d && d->kind == DeclKind::Type && !d->is_template
        && d->owning_scope) {
        const auto* hits = d->owning_scope->find_direct(d->name);
        if (hits) {
            for (const Declaration* cand : *hits) {
                if (cand && cand->is_template
                    && cand->kind == DeclKind::Type && of_this_file(*cand)) {
                    d = cand;
                    break;
                }
            }
        }
    }
    // If the pinned Declaration is still non-template but its AST
    // is a ClassDecl that lives inside a TemplateDecl wrapper,
    // promote it: scope_builder's `register_template_decl` may have
    // failed to flip the `is_template` flag (multi-include /
    // friend-class quirks in std headers), but the AST shape is
    // unambiguous and `template_decl_node` should still be set when
    // the binding ran on the right Declaration. Synthesise a view
    // through `template_decl_node` regardless.
    if (d && d->kind == DeclKind::Type && !d->is_template
        && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
        && !d->template_decl_node && d->owning_scope) {
        // Search for ANY Type Declaration with the same name whose
        // `template_decl_node` IS set — that's the primary template
        // entry, even if is_template wasn't flipped.
        const auto* hits = d->owning_scope->find_direct(d->name);
        if (hits) {
            for (const Declaration* cand : *hits) {
                if (cand && cand->kind == DeclKind::Type
                    && cand->template_decl_node && of_this_file(*cand)) {
                    d = cand;
                    break;
                }
            }
        }
    }
    if (!d) return nullptr;
    if (d->kind != DeclKind::Type) return nullptr;
    if (!d->is_template && !d->template_decl_node) return nullptr;
    return d;
}

// Where each lambda is written, by its closure's name: the closure of a
// member's initializer has no `lambda_enclosing` block to reach the class.
using LambdaSites = std::unordered_map<std::string_view, const Scope*>;
const LambdaSites* g_lambda_sites = nullptr;   // set while `apply_ctad` runs

void collect_lambda_sites(SymbolTable& st, const Node& n, const Scope* scope,
                          LambdaSites& out) {
    if (n.kind == NodeKind::LambdaExpr && scope && !n.text.empty())
        out.emplace(n.text, scope);
    if (const Scope* s = st.scope_for(&n)) scope = s;
    for (const auto& c : n.children)
        if (c) collect_lambda_sites(st, *c, scope, out);
}

// True when `type_n` is a bare NameRef naming class template `d` (or
// one of its specialisations) from inside that class's own scope —
// the injected-class-name (a closure's body counts as written where
// the lambda was). A QUALIFIED `::W` / `ns::W` names the template
// itself and stays a CTAD context.
bool names_injected_class(const Node& type_n, const Declaration* d,
                          const Scope* scope) {
    if (type_n.kind != NodeKind::NameRef || !d) return false;
    // #1882 — `::W` parses as a NameRef stamped `is_global_qualified`,
    // not a QualifiedName: it is found by qualified lookup in the global
    // namespace and names the class TEMPLATE ([temp.local]/1 injects
    // only the unqualified name), so it is a CTAD context.
    if (type_n.is_global_qualified) return false;
    const Declaration* pinned = type_n.resolved_decl;
    // Lexical enclosure: a closure class hoisted to Root by
    // lower_lambdas is still written inside the member it came from —
    // follow its `lambda_enclosing` edge (#1397) instead of `parent`.
    auto outward = [](const Scope* s) -> const Scope* {
        if (s->kind == ScopeKind::Class && s->lambda_enclosing)
            return s->lambda_enclosing;
        if (s->kind == ScopeKind::Class && s->owning_decl && g_lambda_sites
            && s->owning_decl->name.rfind("__lambda_", 0) == 0) {
            const auto site = g_lambda_sites->find(s->owning_decl->name);
            if (site != g_lambda_sites->end()) return site->second;
        }
        return s->parent;
    };
    for (const Scope* s = scope; s; s = outward(s)) {
        if (s->kind != ScopeKind::Class || !s->owning_decl) continue;
        const Declaration* owner = s->owning_decl;
        if (owner->name != type_n.text) continue;
        if (owner == d || owner == pinned
            || owner->specialization_of == d) {
            return true;
        }
    }
    return false;
}

// The base of `cls`, direct or not, that is a specialisation of the class
// template `tmpl` and is written without template parameters; null when there
// is none or a base on the way is not known.
const Node* specialised_base(const Declaration* cls, const Declaration* tmpl, int depth) {
    const Node* decl = cls ? cls->ast_node.get() : nullptr;
    if (!decl || decl->kind != NodeKind::ClassDecl || depth > 16) return nullptr;
    std::vector<const Node*> specs;
    for (const auto& c : decl->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) specs.push_back(c.get());
        if (c->kind == NodeKind::BaseSpecList)
            for (const auto& b : c->children)
                if (b && b->kind == NodeKind::BaseSpec) specs.push_back(b.get());
    }
    for (const Node* s : specs) {
        const Node* base = s->children.empty() ? nullptr : s->children.back().get();
        if (!base) continue;
        if (base->kind == NodeKind::TemplateId && !base->children.empty() && base->children[0]) {
            if (resolved_class_template_primary(*base->children[0]) == tmpl
                && !tree_has_dependent_name_ref(*base)) return base;
            continue;
        }
        const Declaration* d = base->resolved_decl;
        if (!d && base->kind == NodeKind::QualifiedName && !base->children.empty() && base->children.back())
            d = base->children.back()->resolved_decl;
        if (const Node* hit = specialised_base(d, tmpl, depth + 1)) return hit;
    }
    return nullptr;
}

// `B` in a class derived from `B<int>` is the injected-class-name of that
// base ([temp.local]/1, [class.member.lookup]): the type `B<int>`, not a
// template to deduce. Replaces the name in a type position of `n`.
void replace_injected_base_name(SymbolTable& st, Node& n, const Scope* scope) {
    switch (n.kind) {
        case NodeKind::CallExpr: case NodeKind::NewExpr: case NodeKind::CastExpr:
        case NodeKind::VarDecl: case NodeKind::ParamDecl: case NodeKind::FuncDecl:
        case NodeKind::FuncDef: case NodeKind::PointerType: case NodeKind::ReferenceType:
        case NodeKind::QualifiedType: case NodeKind::ArrayType:
        case NodeKind::SizeofExpr: case NodeKind::SizeofType:
            break;
        default: return;
    }
    Node* name = n.children.empty() ? nullptr : n.children[0].get();
    const auto put = [&](const Node& base) {
        NodePtr type = deep_copy(base);
        type->start_loc = name->start_loc;
        type->end_loc = name->end_loc;
        n.children[0] = std::move(type);
    };
    if (name && name->kind == NodeKind::QualifiedName && name->children.size() > 1 && name->children.back()
        && name->children.back()->kind == NodeKind::NameRef) {   // `static_cast<const D::B&>(d)`
        const Node* const of = name->children[name->children.size() - 2].get();
        const Declaration* const tmpl = resolved_class_template_primary(*name);
        const Declaration* const cls = !of || !tmpl ? nullptr
            : of->kind == NodeKind::NameRef         ? of->resolved_decl
            : of->kind == NodeKind::TemplateId ? class_instance_for_type(*of, st, scope, st.instance_registry()) : nullptr;
        if (cls && cls->kind == DeclKind::Type && cls->introduced_scope && tmpl && tmpl != cls)
            if (const Node* const base = specialised_base(cls, tmpl, 0)) put(*base);
        return;
    }
    if (!name || name->kind != NodeKind::NameRef || name->is_global_qualified || !name->resolved_decl
        || name->resolved_decl->kind != DeclKind::Type) return;
    const Declaration* tmpl = resolved_class_template_primary(*name);
    if (!tmpl || names_injected_class(*name, tmpl, scope)) return;
    for (const Scope* s = scope; s; s = s->kind == ScopeKind::Class && s->lambda_enclosing
                                            ? s->lambda_enclosing : s->parent) {
        if (s->kind != ScopeKind::Class) continue;
        const Node* base = specialised_base(s->owning_decl, tmpl, 0);
        if (!base) continue;
        put(*base);
        return;
    }
}

// Extract the call args from a VarDecl's init slot. Returns the
// pointer to the children-bearing node and `is_brace` true for
// brace-init shapes (InitList). Supported shapes:
//   InitList(e0, e1, …)                  — `Tmpl x{…}`
//   ParenGroup(ArgList(e0, e1, …))       — `Tmpl x(e0, e1, …)`
//   ParenExpr(e0)                        — `Tmpl x(e0)` single-arg
// Returns null for other shapes.
const Node* call_args_of_init(const Node& init_n, bool& is_brace) {
    if (init_n.kind == NodeKind::InitList) {
        is_brace = true;
        return &init_n;
    }
    if (init_n.kind == NodeKind::ParenGroup
        && !init_n.children.empty()
        && init_n.children[0]
        && init_n.children[0]->kind == NodeKind::ArgList) {
        is_brace = false;
        return init_n.children[0].get();
    }
    if (init_n.kind == NodeKind::ParenExpr
        && !init_n.children.empty()
        && init_n.children[0]) {
        is_brace = false;
        return &init_n;
    }
    return nullptr;
}

// The TYPE a guide parameter deduces against. Since #1191 the
// `DeductionGuide` node carries a `ParamList` — the very shape a
// function declaration's parameter clause folds into — so the pattern
// is the ParamDecl's first child, exactly what the function-template
// path deduces against.
const Node* guide_param_type(const Node& slot) {
    if (slot.kind != NodeKind::ParamDecl) return nullptr;
    if (slot.children.empty() || !slot.children[0]) return nullptr;
    return slot.children[0].get();
}

// Does this class declaration have a BODY (a definition), as opposed to
// a forward declaration? An incomplete class can gain members later, so
// the oracle below must never answer "missing" from one.
bool class_is_complete(const Declaration* cls) {
    return cls && cls->ast_node
        && first_child_of_kind(*cls->ast_node, NodeKind::ClassBody);
}

// The Class scope of a (possibly templated) class declaration: for a
// class template `introduced_scope` is the TemplateParams wrapper and
// the members live in its Class child.
const Scope* class_body_scope_of(const Declaration* d) {
    const Scope* s = d ? d->introduced_scope : nullptr;
    if (s && s->kind == ScopeKind::TemplateParams) {
        for (const Scope* c : s->children) {
            if (c && c->kind == ScopeKind::Class) return c;
        }
        return nullptr;
    }
    return (s && s->kind == ScopeKind::Class) ? s : nullptr;
}

// Is the WHOLE base hierarchy of `cls` visible to `collect_class_base_
// members`? Anything it cannot see through means the member walk's
// silence proves nothing:
//   * scope_builder recorded fewer bases than the class head spells
//     (a base shape its BaseSpec sweep drops: `typename X::type`,
//     `decltype(..)`, …) — count mismatch;
//   * a null slot: an unresolved base or a dependent template
//     parameter (`struct D : T`);
//   * a base whose scope is still the TemplateParams wrapper, i.e. an
//     UNINSTANTIATED class-template base (`struct traits :
//     base_traits<X>`): `collect_from_bases` deliberately inherits
//     only FUNCTIONS out of a primary's scope, so a `using type = X;`
//     in there is invisible to the walk;
//   * an incomplete base.
// Transitive, because the member walk is. #681's shared
// `bases_may_hide_member` (constraint.h) is the coarse ancestor of this
// test — "has any base at all" — and would also be sound here; the
// walk above plus this visibility check keep the same one-sidedness
// without giving up every trait that happens to have a concrete base.
bool bases_fully_visible(const Declaration* cls, int depth) {
    if (!cls || depth > 8) return false;
    const Node* ast = cls->ast_node;
    if (!ast) return false;
    std::size_t specs = 0;
    for (const auto& c : ast->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) {
            ++specs;
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) {
                if (b && b->kind == NodeKind::BaseSpec) ++specs;
            }
        }
    }
    if (specs != cls->bases.size()) return false;
    for (const Declaration* b : cls->bases) {
        if (!b) return false;
        const Scope* bs = b->introduced_scope;
        if (!bs || bs->kind != ScopeKind::Class) return false;
        if (!class_is_complete(b)) return false;
        if (!bases_fully_visible(b, depth + 1)) return false;
    }
    return true;
}

// Three-valued member probe over a class AND its bases. `Missing` is
// only ever returned for a shape that is provably closed: a complete
// class whose entire base hierarchy is visible, where neither the class
// itself nor any base declares the name. Everything else — an
// unresolved / dependent / uninstantiated-template base, an incomplete
// or unfindable class — is `Unknown`, which the caller treats exactly
// like `Present`. #1225 round 2.
enum class MemberVerdict { Present, Missing, Unknown };

MemberVerdict probe_class_member(const Declaration* d, std::string_view leaf) {
    const Scope* cs = class_body_scope_of(d);
    if (!cs) return MemberVerdict::Unknown;
    // `bases` and the AST live on the Declaration the Class scope owns
    // (for a template that is not necessarily the one lookup handed us).
    const Declaration* cls = cs->owning_decl ? cs->owning_decl : d;
    if (!class_is_complete(cls)) return MemberVerdict::Unknown;
    if (const auto* hit = cs->find_direct(leaf)) {
        if (!hit->empty()) return MemberVerdict::Present;
    }
    // The inherited half of [class.member.lookup] — the SAME base-aware
    // lookup the rest of semantics uses (lookup.cpp's
    // `collect_from_bases`, which `walk_chain` and #742's
    // `qualified_member_provably_missing` both reach through). Own
    // members hide inherited ones, so this runs only after the
    // `find_direct` miss above, exactly as lookup.h documents.
    std::vector<Declaration*> inherited;
    bool ambiguous = false;
    collect_class_base_members(cls, leaf, inherited, ambiguous);
    if (!inherited.empty()) return MemberVerdict::Present;
    if (!bases_fully_visible(cls, 0)) return MemberVerdict::Unknown;
    return MemberVerdict::Missing;
}

bool substituted_member_provably_missing(const Node& n, SymbolTable& st, const Scope* scope, int depth);

// `leaf` in the class that the template `prim` gives for `args`, where a base is named by a template:
// `struct iterator_traits : found<I>`. Its instance does not exist yet, but what its declaration has does not depend on it.
bool missing_with_template_bases(const Declaration& prim, const Node& args, std::string_view leaf, SymbolTable& st, int depth) {
    const Scope* const body = class_body_scope_of(&prim);
    const Node* const head = prim.template_decl_node && !prim.template_decl_node->children.empty()
        ? prim.template_decl_node->children[0].get() : nullptr;
    const Declaration* const cls = body && body->owning_decl ? body->owning_decl : &prim;
    if (!body || !head || !class_is_complete(cls) || !cls->ast_node) return false;
    if (const auto* hit = body->find_direct(leaf); hit && !hit->empty()) return false;
    SubstitutionMap mapping;
    for (std::size_t i = 0; i < head->children.size() && i < args.children.size(); ++i) {
        if (!head->children[i] || head->children[i]->is_pack || !args.children[i]) return false;
        const Node* const name = param_name(*head->children[i]);   // none in `class = void`
        if (name) mapping[name->text] = args.children[i].get();
    }
    const auto lacks = [&](const Node& base) {
        if (base.is_pack || base.children.empty() || !base.children[0]
            || base.children[0]->kind != NodeKind::TemplateId) return false;
        SubstitutionResult named = substitute(*base.children[0], mapping, SubstitutionPackMap{}, st.target_info());
        if (!named.ok || !named.tree || tree_has_dependent_name_ref(*named.tree)) return false;
        Node member;
        member.kind = NodeKind::QualifiedName;
        member.children.push_back(std::move(named.tree));
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = leaf;
        member.children.push_back(std::move(name));
        return substituted_member_provably_missing(member, st, cls->owning_scope, depth + 1);
    };
    bool any = false;
    for (const auto& c : cls->ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec && !(any = lacks(*c))) return false;
        if (c->kind == NodeKind::BaseSpecList)
            for (const auto& b : c->children)
                if (b && b->kind == NodeKind::BaseSpec && !(any = lacks(*b))) return false;
    }
    return any;
}

// [temp.deduct]/8 for a DEDUCTION GUIDE's already-SUBSTITUTED result
// type. `qualified_member_provably_missing` (#742, overload_signature.cpp) is the
// shared oracle for a function template's signature, but its
// TemplateId leg is built around the `enable_if<B, T>::type` idiom: it
// hands the FIRST template argument to the constraint evaluator, which
// fails OPEN on an argument that is a TYPE. std/vector's guide fails
// the OTHER way — `typename iterator_traits<InputIt>::value_type` with
// `InputIt = int` selects the EMPTY primary because no
// specialisation matches, while `InputIt = int*` selects
// `iterator_traits<T*>` and does have the member. Ask the
// specialisation picker directly instead. One-sided like the shared
// oracle: every shape it cannot introspect passes, and the member probe
// itself answers "missing" only for a provably closed class (#1225
// round 2 — `find_direct` alone skipped bases and dropped a VALID guide
// whose trait INHERITS the member).
bool substituted_member_provably_missing(const Node& n, SymbolTable& st,
                                          const Scope* scope, int depth) {
    if (depth > 16) return false;
    const std::size_t parts = n.kind == NodeKind::QualifiedName ? n.children.size() : 0;
    const Node* const owner = parts > 1 ? n.children[parts - 2].get() : nullptr;
    // (Of `std::C<A>::name` the class is what `C` was found to be.)
    if (owner && owner->kind == NodeKind::TemplateId && n.children.back() && n.children.back()->kind == NodeKind::NameRef
        && (parts == 2 || (!owner->children.empty() && owner->children[0] && owner->children[0]->resolved_decl))) {
        const Node& tid = *owner;
        std::string_view leaf = n.children.back()->text;
        if (tid.children.size() >= 2 && tid.children[0] && tid.children[1]
            && tid.children[1]->kind == NodeKind::TemplateArgList) {
            const Node* head = tid.children[0].get();
            const Declaration* prim = head->resolved_decl;
            if (!prim) {
                LookupRequest req;
                req.path = {head->text};
                req.from_scope = const_cast<Scope*>(scope);
                req.kind = LookupKind::TypeOnly;
                LookupResult res = lookup(st, req);
                for (const Declaration* d : res.candidates) {
                    if (d && d->kind == DeclKind::Type) { prim = d; break; }
                }
            }
            if (prim && prim->is_template) {
                if (const Declaration* const made = class_template_instance_decl(tid, prim); made && !made->is_template)
                    if (probe_class_member(made, leaf) == MemberVerdict::Missing) return true;
                // Ask the picker with the args as substituted which class it is.
                std::vector<const Node*> req_args;
                for (const auto& a : tid.children[1]->children) {
                    if (a) req_args.push_back(a.get());
                }
                const SpecMatch sm = select_specialization(st, *prim, req_args);
                if (!sm.ambiguous && !sm.undecided && !sm.constraint_undecided) {
                    const Declaration& chosen = sm.spec ? *sm.spec : *prim;
                    const MemberVerdict verdict = probe_class_member(&chosen, leaf);
                    if (verdict == MemberVerdict::Missing) return true;
                    if (verdict == MemberVerdict::Unknown && !sm.spec
                        && missing_with_template_bases(*prim, *tid.children[1], leaf, st, depth)) return true;
                }
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && substituted_member_provably_missing(*c, st, scope, depth)) return true;
    }
    return false;
}

// Is this parameter type `initializer_list<X>` — possibly behind a
// top-level `const` / reference wrapper, possibly qualified? Shared by
// the ctor-derived pass 0 below and by `guide_is_init_list_candidate`.
bool is_init_list_param_type(const Node& pt) {
    const Node* probe = &pt;
    while (probe
            && (probe->kind == NodeKind::QualifiedType
                 || probe->kind == NodeKind::ReferenceType)
            && !probe->children.empty()) {
        probe = probe->children[0].get();
    }
    if (!probe || probe->kind != NodeKind::TemplateId
        || probe->children.empty() || !probe->children[0]) {
        return false;
    }
    const Node& head = *probe->children[0];
    if (head.kind == NodeKind::NameRef) {
        return head.text == "initializer_list";
    }
    return head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()
        && head.children.back()->kind == NodeKind::NameRef
        && head.children.back()->text == "initializer_list";
}

// [over.match.list]/1 — the FIRST phase of list-initialization
// considers only the initializer-list candidates. For CTAD that is an
// explicit guide whose first parameter is `initializer_list<X>` and
// whose remaining parameters are all defaulted (`vector(
// initializer_list<T>, A = A()) -> vector<T, A>`). Everything else is
// a second-phase candidate. #1225.
bool guide_is_init_list_candidate(const Node& guide) {
    if (guide.children.size() < 3) return false;
    const Node& gparams = *guide.children[1];
    if (gparams.kind != NodeKind::ParamList) return false;
    const Node* first = nullptr;
    for (const auto& c : gparams.children) {
        if (!c || c->kind != NodeKind::ParamDecl) continue;
        if (!first) { first = c.get(); continue; }
        // A later parameter must be defaulted — ParamDecl shape is
        // (Type, NameRef?, default-Expr?), so a default shows up as a
        // 3rd child or as a 2nd child that is not the declarator name.
        const bool has_default =
            c->children.size() >= 3
            || (c->children.size() == 2 && c->children[1]
                 && c->children[1]->kind != NodeKind::NameRef);
        if (!has_default) return false;
    }
    return first && !first->children.empty() && first->children[0]
        && is_init_list_param_type(*first->children[0]);
}

// Run one explicit `DeductionGuide` against `args_holder`'s children.
// Returns the substituted result TemplateId on success (transferring
// ownership of the deduced TemplateId AST to the caller), null on any
// shape mismatch / failed deduction.
//
// Pack-aware: a single pack template param + a trailing
// `PackExpansion(NameRef pack)` in the guide's ArgList absorb the
// tail of the call. After substitute, the result TemplateArgList may
// contain `BinaryOp` / `SizeofPack` shapes referencing the pack;
// `fold_template_arg_constants` (next pass) folds those to concrete
// IntegerLits. Null with `waits` set: the guide is asked again in the next
// round, and no other candidate is taken before.
NodePtr try_apply_guide(SymbolTable& st,
                         const Scope* scope,
                         const Node& guide,
                         const Node& args_holder,
                         bool& waits) {
    if (guide.children.size() < 3) return nullptr;
    const Node& tpl_params = *guide.children[0];
    const Node& gparams = *guide.children[1];
    const Node& result_tid = *guide.children[2];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (gparams.kind != NodeKind::ParamList) return nullptr;
    if (result_tid.kind != NodeKind::TemplateId) return nullptr;

    // Collect template-param names; identify the (at most one) pack
    // template param.
    std::unordered_set<std::string_view> param_names;
    std::string_view pack_param;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm) continue;
        if (p->is_pack) {
            if (!pack_param.empty()) return nullptr;  // multi-pack
            pack_param = nm->text;
        }
        param_names.insert(nm->text);
    }

    // Locate the pack slot in the guide's ParamList. `param-list`
    // moves the pack-ness onto the ParamDecl and unwraps the
    // `PackExpansion` type wrapper (CB-104), so the slot is a
    // `ParamDecl pack` whose type names the pack template param.
    // V1 supports it only at the trailing slot (the common shape for
    // variadic guides). Mid-list packs would need greedier matching;
    // skip.
    int pack_idx = -1;
    for (std::size_t i = 0; i < gparams.children.size(); ++i) {
        const Node* p = gparams.children[i].get();
        if (!p) continue;
        const Node* ty = guide_param_type(*p);
        if (p->is_pack && ty && !pack_param.empty() && names_parameter(*ty, pack_param)) {
            pack_idx = static_cast<int>(i);
        }
    }
    if (pack_idx >= 0
        && static_cast<std::size_t>(pack_idx) + 1
            != gparams.children.size()) {
        return nullptr;  // pack must be trailing
    }

    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }
    // [temp.deduct.guide]/3 — a guide's parameter-declaration-clause may
    // carry DEFAULT ARGUMENTS, and CTAD uses them: std/vector's
    // `vector(InputIt, InputIt, Allocator = Allocator())` is called with
    // TWO arguments by `std::vector v(first, last);`. Count the required
    // (undefaulted) parameters separately from the total and accept any
    // arity in between; the omitted trailing slots deduce nothing, so
    // their template parameters fall back to their own defaults below.
    // ParamDecl shape is (Type, NameRef?, default-Expr?) — the same
    // "3rd child, or a 2nd child that is not the declarator name"
    // reading the ctor sweep uses. #1225.
    std::size_t total_gparams = 0;
    std::size_t required_gparams = 0;
    for (const auto& c : gparams.children) {
        if (!c || c->kind != NodeKind::ParamDecl) continue;
        ++total_gparams;
        const bool has_default =
            c->children.size() >= 3
            || (c->children.size() == 2 && c->children[1]
                 && c->children[1]->kind != NodeKind::NameRef);
        if (!has_default) ++required_gparams;
    }
    const bool has_pack = pack_idx >= 0;
    if (!has_pack) {
        if (arg_count > total_gparams || arg_count < required_gparams) {
            return nullptr;
        }
    } else {
        if (arg_count < static_cast<std::size_t>(pack_idx)) return nullptr;
    }

    SubstitutionMap mapping;
    SubstitutionPackMap pack_mapping;
    std::vector<NodePtr> owned;
    std::size_t k = 0;
    // Leading non-pack guide params.
    for (std::size_t i = 0;
         i < (has_pack
                ? static_cast<std::size_t>(pack_idx)
                : gparams.children.size()); ++i) {
        const Node* gslot = gparams.children[i].get();
        if (!gslot) continue;
        const Node* gparam = guide_param_type(*gslot);
        if (!gparam) return nullptr;
        const Node* arg = nullptr;
        std::size_t cur = 0;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (cur == k) { arg = c.get(); break; }
            ++cur;
        }
        // A trailing parameter the call omitted (it carries a default
        // — the arity gate above already refused an omitted REQUIRED
        // one). It deduces nothing; stop the sweep. #1225.
        if (!arg) break;
        // `R (*)(Args...)` deduces the pack as well.
        if (!deduce_parameter(*gparam, *arg, param_names, param_names, mapping, owned, st, scope, &pack_mapping))
            return nullptr;
        ++k;
    }
    // Pack absorbs the tail.
    if (has_pack && !deduce_pack(*guide_param_type(*gparams.children[pack_idx]), pack_param, args_holder, k,
                                 param_names, mapping, pack_mapping, owned, st, scope)) return nullptr;

    // A guide template parameter that nothing deduced takes its own
    // DEFAULT template-argument, substituted with what the call DID
    // deduce ([temp.arg.explicit] / [temp.param]/14): `vector(first,
    // last)` binds only `InputIt`, and `Allocator` becomes
    // `allocator<typename iterator_traits<InputIt>::value_type>`.
    // Without this the result `vector<…, Allocator>` kept a NameRef to
    // a template parameter that no longer has a scope. Schemas are the
    // ones the ctor-derived builder below already documents:
    //   TemplateTypeParam    children: (NameRef, default-type)
    //   TemplateNonTypeParam children: (Type, NameRef, default-expr)
    // Iterated in declaration order so a later default may name an
    // earlier parameter. #1225.
    for (const auto& tp : tpl_params.children) {
        if (!tp || tp->is_pack) continue;
        const Node* nm = param_name(*tp);
        if (!nm || mapping.count(nm->text)) continue;
        std::size_t def_idx =
            (tp->kind == NodeKind::TemplateTypeParam) ? 1 : 2;
        if (def_idx >= tp->children.size() || !tp->children[def_idx]) {
            continue;
        }
        SubstitutionResult ds = substitute(*tp->children[def_idx],
                                             mapping, pack_mapping, st.target_info());
        if (!ds.ok || !ds.tree) return nullptr;
        owned.push_back(std::move(ds.tree));
        mapping[nm->text] = owned.back().get();
    }

    for (const auto& child : guide.children) {
        if (child && child->kind == NodeKind::RequiresClause
            && !child->children.empty()
            && !evaluate_constraint(*child->children[0], mapping, pack_mapping,
                                     st, scope).satisfied) return nullptr;
    }
    // [temp.deduct.general]/8: what the guide itself writes must be formed, in its parameters and in
    // its result — `split_view(R&&, P&&) -> split_view<all_t<R>, all_t<P>>` is none for `P = int`.
    for (const auto& slot : gparams.children) {
        const Node* param = slot ? guide_param_type(*slot) : nullptr;
        if (param && !slot->is_pack && type_provably_ill_formed_under(*param, mapping, pack_mapping, st, scope))
            return nullptr;
    }
    if (type_provably_ill_formed_under(result_tid, mapping, pack_mapping, st, scope)) return nullptr;
    SubstitutionResult sr = substitute(result_tid, mapping, pack_mapping, st.target_info());
    if (!sr.ok || !sr.tree) return nullptr;
    // [temp.deduct]/8 — a substitution failure in the guide's signature
    // removes it from the candidate set SILENTLY. std/vector leans on
    // exactly that: `vector(InputIt, InputIt, Allocator = Allocator())
    // -> vector<typename iterator_traits<InputIt>::value_type,
    // Allocator>` must not be viable for `std::vector p(3, 5)`
    // (`iterator_traits<int>` selects the empty primary), while it IS
    // viable for `std::vector v(first, last)` over `int*` (the
    // `iterator_traits<T*>` partial spec supplies `value_type`).
    // Without this the defaulted-parameter arity above would let the
    // guide steal every two-argument paren-init. #1225.
    if (substituted_member_provably_missing(*sr.tree, st, scope, 0)) {
        return nullptr;
    }
    // #1280 — reduce `typename iterator_traits<int*>::value_type` in
    // the guide's RESULT to the member's actual type (`int`) before it
    // becomes the deduced type of the variable. `substitute` only
    // rewrote the guide's own parameters (`InputIt → int*`); the
    // qualified-member spelling that survives keys a SECOND vector
    // instance (`vector<iterator_traits<int*, void>::value_type,
    // allocator<…>>`) next to the `vector<int, allocator<int>>` every
    // other site produces. That decoy used to be self-consistent —
    // nothing under it reduced either — and only became fatal once the
    // `iterator_traits<T*>` partial spec started matching a
    // default-filled request (the arity leg in specialize.cpp): its
    // members then reduced everywhere EXCEPT here, so the decoy's body
    // looked for `allocator_traits<allocator<iterator_traits<int*,
    // void>::value_type>>::construct`, which no longer existed.
    // One call, the same public reducer instantiate_materialize.cpp runs after its
    // own substitutions.
    const long guesses = undecided_alias_pick_count();
    reduce_alias_types_deep(sr.tree, st);
    // `cond_t<is_base_of<A, B>::value, X, Y>` before `is_base_of<A, B>` is
    // made reads as `X`, and so does `cond_t<base_v<A, B>, X, Y>` before the
    // variable has its value: a guess.
    if (undecided_alias_pick_count() != guesses) {
        waits = true;
        return nullptr;
    }
    return std::move(sr.tree);
}

// Constructor-derived implicit deduction guide per
// [over.match.class.deduct]/1.7. For each constructor of the class
// template `primary`, the standard synthesises an implicit guide:
//
//   Non-template ctor:
//     template<class_params…> Cls(ctor_params…) -> Cls<class_params…>
//
//   Templated ctor `template<U…> Cls(ctor_params…)`:
//     template<class_params…, U…> Cls(ctor_params…) -> Cls<class_params…>
//
// We don't materialise a new AST DeductionGuide node — we run the
// deduction against the ctor's params directly and synthesise the
// resulting TemplateId. The result references only the class
// template's params; the ctor's own params drop out after deduction.
//
// Templated ctors are viable only when every class-template param is
// deducible from the ctor's signature (e.g. `T` in `Cls(T, U)` deduces
// from the first arg). `std::vector(InputIt, InputIt)` — where `T` is
// the class param and `InputIt` is the ctor param — is NOT viable
// here because `T` never appears in the ctor signature; only an
// explicit deduction guide bridges that case.
// Build a synthetic `initializer_list<E>` Node where `E` is the type
// of the first element in a brace-init args list. Used by the
// initializer-list-ctor matching path below: per [over.match.list]/1,
// brace-init prefers a ctor taking a single `initializer_list<T>`
// param over per-element matching. We treat the braced args as one
// virtual arg of type `initializer_list<common_element_type>`. For V1
// "common element type" = `infer_type(args[0])` — heterogeneous
// braces would need [common_type] but cppref tests use homogeneous
// lists.
NodePtr synth_init_list_type(SymbolTable& st, const Scope* scope,
                               const Node& args_holder) {
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        NodePtr elem_t = ctad_argument_type(*c, st, scope);
        if (!elem_t) return nullptr;
        elem_t = deep_copy(*ast_helpers::peel_cv(elem_t.get()));
        auto head = std::make_unique<Node>();
        head->kind = NodeKind::NameRef;
        head->text = "initializer_list";
        head->is_dependent = false;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->children.push_back(std::move(elem_t));
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->children.push_back(std::move(head));
        tid->children.push_back(std::move(args));
        return tid;
    }
    return nullptr;
}

NodePtr try_implicit_ctor_guide(SymbolTable& st, const Scope* scope,
                                  const Declaration& primary,
                                  const Node& args_holder,
                                  bool is_brace,
                                  // #1225 — run ONLY the
                                  // [over.match.list]/1 first phase
                                  // (pass 0, the initializer-list
                                  // ctors) and stop. The caller uses it
                                  // to interleave that phase ahead of
                                  // the EXPLICIT second-phase guides.
                                  bool init_list_phase_only = false,
                                  bool converting_only = false) {
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return nullptr;
    if (td->children.empty()) return nullptr;
    const Node& tpl_params = *td->children[0];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (tpl_params.children.empty()) return nullptr;

    // Collect class-template param names. A pack-typed param
    // (`class... Ts`) is recorded separately so the result-build
    // step can emit a `PackExpansion(NameRef Ts)` in the result
    // TemplateArgList rather than a flat NameRef. Params with
    // default-args (`template<class T, class A = allocator<T>>`)
    // are tracked but not required to bind during deduction — the
    // result builder substitutes the default if no deduced value
    // is available.
    std::unordered_set<std::string_view> class_param_names;
    std::unordered_set<std::string_view> class_param_has_default;
    std::string_view class_pack_param;  // empty when no class pack
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm) return nullptr;
        if (p->is_pack) {
            if (!class_pack_param.empty()) return nullptr;
            class_pack_param = nm->text;
        }
        class_param_names.insert(nm->text);
        // Default-arg detection. Schemas (see scope_builder
        // TemplateParamList sweep):
        //   TemplateTypeParam    children: (NameRef) or (NameRef, default-type)
        //   TemplateNonTypeParam children: (Type, NameRef) or (Type, NameRef, default-expr)
        const std::size_t expected =
            (p->kind == NodeKind::TemplateTypeParam) ? 1 : 2;
        if (p->children.size() > expected) {
            class_param_has_default.insert(nm->text);
        }
    }

    if (!primary.introduced_scope) return nullptr;
    // For class templates, `introduced_scope` is the TemplateParams
    // scope; the class body scope is a child of it. Walk children to
    // find the actual class scope so we can look up ctors.
    Scope* class_scope = primary.introduced_scope;
    if (class_scope->kind == ScopeKind::TemplateParams) {
        Scope* found = nullptr;
        for (Scope* c : class_scope->children) {
            if (c && c->kind == ScopeKind::Class) {
                found = c;
                break;
            }
        }
        if (!found) return nullptr;
        class_scope = found;
    }
    if (class_scope->kind != ScopeKind::Class) return nullptr;
    const auto* hits = class_scope->find_direct(primary.name);
    if (!hits) return nullptr;

    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }

    // [over.match.list]/1: for a braced-init-list the `initializer_list`
    // constructors are the ONLY candidates of the first phase of
    // list-initialization; the element-wise ctors are considered only if
    // that phase finds nothing viable. Scanning the ctor list once in
    // declaration order would let an element-wise ctor whose arity happens
    // to equal the brace element count win — and bind a defaulted class
    // param from a brace element (`V v{3,1,4}` picking
    // `V(unsigned long, const T&, const A&)` and deducing `A = int`, #710).
    // So brace-init sweeps the ctor list twice: pass 0 accepts only the
    // initializer-list shortcut below, pass 1 is the general match. Paren
    // init starts at pass 1 — there is no init-list phase for it.
    const int first_pass = is_brace ? 0 : 1;
    const int last_pass = init_list_phase_only ? 0 : 1;
    if (first_pass > last_pass) return nullptr;
    // Of two constructors that both match, one without a pack, or with more
    // parameters before its pack, is the more specialized guide
    // ([temp.func.order], [temp.deduct.partial]/11): `L(tag, Ms&...)` before
    // `L(Ms&...)`.
    std::vector<const Declaration*> ctors(hits->begin(), hits->end());
    const auto before_pack = [](const Declaration* d) -> std::size_t {
        if (!d || !d->ast_node || d->ast_node->children.size() < 2 || !d->ast_node->children[1]) return 0;
        const Node& pl = *d->ast_node->children[1];
        for (std::size_t i = 0; i < pl.children.size(); ++i) {
            const Node* pd = pl.children[i].get();
            if (pd && (pd->is_pack || (!pd->children.empty() && pd->children[0]
                                       && pd->children[0]->kind == NodeKind::PackExpansion)))
                return i;
        }
        return static_cast<std::size_t>(-1);
    };
    std::stable_sort(ctors.begin(), ctors.end(), [&](const Declaration* a, const Declaration* b) {
        return before_pack(a) > before_pack(b);
    });
    for (int pass = first_pass; pass <= last_pass; ++pass)
    for (const Declaration* ctor_decl : ctors) {
        if (!ctor_decl || !ctor_decl->ast_node) continue;
        const Node& ctor_ast = *ctor_decl->ast_node;
        if (ctor_ast.kind != NodeKind::CtorDecl
            && ctor_ast.kind != NodeKind::CtorDef) continue;
        if (converting_only && ctor_decl->is_explicit) continue;
        if (ctor_ast.children.size() < 2) continue;
        const Node& pl = *ctor_ast.children[1];
        if (pl.kind != NodeKind::ParamList) continue;

        // For a templated ctor, collect the ctor's own param names
        // and union them into the deduction set. The result type
        // still references ONLY the class-template params; the ctor
        // params just give `deduce_pattern_public` extra bindings to
        // chew on so e.g. `template<U> W(T, U)` can match against
        // `(int, double)` and bind both T and U. After deduction we
        // only check that every CLASS param is bound.
        std::unordered_set<std::string_view> param_names = class_param_names;
        NameSet own_names;   // those of the constructor
        std::string_view ctor_pack_param;
        if (ctor_decl->is_template && ctor_decl->template_decl_node) {
            const Node& ctor_td = *ctor_decl->template_decl_node;
            if (!ctor_td.children.empty()
                && ctor_td.children[0]->kind == NodeKind::TemplateParamList) {
                bool multi_pack = false;
                for (const auto& p : ctor_td.children[0]->children) {
                    if (!p) continue;
                    const Node* nm = param_name(*p);
                    if (!nm) continue;
                    if (p->is_pack) {
                        if (!ctor_pack_param.empty()) { multi_pack = true; break; }
                        ctor_pack_param = nm->text;
                    }
                    param_names.insert(nm->text);
                    own_names.insert(nm->text);
                }
                if (multi_pack) continue;
            }
        }

        // Collect ctor params; count required (no-default) ones for
        // arity matching. Params with default args may be omitted at
        // the call site.
        std::vector<const Node*> ctor_params;
        std::size_t required_param_count = 0;
        for (const auto& c : pl.children) {
            if (c && c->kind == NodeKind::ParamDecl) {
                ctor_params.push_back(c.get());
                // ParamDecl shape: (Type, NameRef?, default-Expr?).
                // Default-arg detected by a 3rd child OR by a 2nd
                // child of any kind other than NameRef (anonymous
                // param with default).
                const bool has_default =
                    c->children.size() >= 3
                    || (c->children.size() == 2
                         && c->children[1]
                         && c->children[1]->kind != NodeKind::NameRef);
                if (!has_default) ++required_param_count;
            }
        }

        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> owned;
        bool ok = false;

        // Initializer-list-ctor shortcut per [over.match.list]/1: for
        // brace-init, prefer a single-param `initializer_list<X>` ctor
        // over per-element matching. Synthesise a virtual arg of type
        // `initializer_list<infer_type(brace_args[0])>`, then deduce
        // the ctor's `initializer_list<X>` param-type against it. This
        // is the whole of pass 0 (`pass == 0` implies `is_brace`).
        if (pass == 0 && required_param_count <= 1 && !ctor_params.empty()) {
            const Node* pd0 = ctor_params[0];
            if (pd0 && !pd0->children.empty()) {
                const Node& pt = *pd0->children[0];
                // Peels `const T&` etc. — the ctor param often takes
                // `initializer_list<T>` by-value, but tolerate
                // top-level Reference / QualifiedType wrappers too.
                if (is_init_list_param_type(pt)) {
                    NodePtr il_arg_type = synth_init_list_type(st, scope,
                                                                  args_holder);
                    if (il_arg_type) {
                        owned.push_back(std::move(il_arg_type));
                        if (deduce_pattern_public(pt, *owned.back(),
                                                     param_names, mapping,
                                                     owned, st.target_info(),
                                                     /*strict_partial_spec=*/false)) {
                            ok = true;
                        }
                    }
                }
            }
        }

        // Pass 0 is the initializer-list phase: a ctor that isn't an
        // `initializer_list` one contributes nothing to it, and must NOT
        // fall through to the element-wise match below.
        if (!ok && pass == 0) continue;

        if (!ok) {
            // Determine if there's a pack ParamDecl. ParamDecl is
            // pack-typed when `is_pack=true`; per cpplet's parser
            // its type child is the bare param name (e.g. `Ts`).
            // Identify a pack ParamDecl. Two AST shapes:
            //   1. `Ts... vals` — ParamDecl(is_pack=true) with
            //      children (NameRef Ts, NameRef vals).
            //   2. `Ts...` (anonymous) — ParamDecl(is_pack=false)
            //      with children (PackExpansion(NameRef Ts)).
            // In both cases we want to know which class- or ctor-
            // template pack name the param matches against.
            int pack_idx = -1;
            const Node* pack_type_pattern = nullptr;
            for (std::size_t i = 0; i < ctor_params.size(); ++i) {
                const Node* pd = ctor_params[i];
                if (!pd) continue;
                if (pd->is_pack && !pd->children.empty()) {
                    pack_idx = static_cast<int>(i);
                    pack_type_pattern = pd->children[0].get();
                    break;
                }
                if (!pd->children.empty()
                    && pd->children[0]
                    && pd->children[0]->kind == NodeKind::PackExpansion
                    && !pd->children[0]->children.empty()) {
                    pack_idx = static_cast<int>(i);
                    pack_type_pattern = pd->children[0]->children[0].get();
                    break;
                }
            }
            // Arity rules:
            //   - No pack: arg_count must land between the required
            //     (no-default) param count and the total param count
            //     — a trailing `int t = 9` may be omitted at the call
            //     site, and the omitted params simply take part in no
            //     deduction (#373).
            //   - With pack: non-pack params take 1 arg each; pack
            //     absorbs whatever's left (0 or more). The leading
            //     non-pack count is `pack_idx`, trailing
            //     non-pack count is `ctor_params.size() - pack_idx - 1`.
            //     V1 doesn't yet support trailing non-pack params
            //     after a pack — bail out there.
            const bool has_pack = pack_idx >= 0;
            if (!has_pack) {
                if (arg_count > ctor_params.size()) continue;
                if (arg_count < required_param_count) continue;
            } else {
                if (static_cast<std::size_t>(pack_idx) + 1
                    != ctor_params.size()) continue;
                if (arg_count < static_cast<std::size_t>(pack_idx)) continue;
            }
            mapping.clear();
            pack_mapping.clear();
            owned.clear();
            ok = true;
            // 1. Per-arg matching for the leading non-pack params.
            std::size_t k = 0;
            for (std::size_t i = 0;
                 i < (has_pack
                        ? static_cast<std::size_t>(pack_idx)
                        : arg_count); ++i) {
                const Node* pd = ctor_params[i];
                if (!pd || pd->children.empty()) { ok = false; break; }
                const Node& param_type = *pd->children[0];
                const Node* arg = nullptr;
                std::size_t cur = 0;
                for (const auto& c : args_holder.children) {
                    if (!c) continue;
                    if (cur == k) { arg = c.get(); break; }
                    ++cur;
                }
                if (!arg) { ok = false; break; }
                if (!deduce_parameter(param_type, *arg, param_names, own_names, mapping, owned, st, scope)) {
                    ok = false;
                    break;
                }
                ++k;
            }
            // 2. Pack-deduce the trailing args against the pack
            //    param's pattern. For `Ts... vals` the pattern is
            //    the bare `Ts` (per cpplet's parser); we infer each
            //    remaining arg's type and store the deep-copied
            //    type subtree in `pack_mapping[pattern_name]`.
            //    Pattern names that AREN'T already bound here are
            //    introduced — this binds both class pack params
            //    (`template<class... Ts>`) and ctor pack params.
            if (ok && has_pack && pack_type_pattern) {
                // Determine the pack-name to bind. The pattern is
                // the type subtree of the pack ParamDecl (e.g.
                // `NameRef Ts` for `Ts... vals` or `Ts` inside the
                // `PackExpansion` wrapper for anonymous `Ts...`).
                // The bound name is `Ts` itself — match against the
                // class- or ctor-pack name we collected earlier.
                // `Ts&...`, `const Ts&...`, `Box<Ts>...`: each argument is
                // matched with the pattern.
                std::string_view pack_name;
                for (const std::string_view name : {class_pack_param, ctor_pack_param})
                    if (!name.empty() && names_parameter(*pack_type_pattern, name)) pack_name = name;
                ok = !pack_name.empty()
                    && deduce_pack(*pack_type_pattern, pack_name, args_holder, k, own_names, mapping,
                                   pack_mapping, owned, st, scope);
            }
        }
        if (!ok) continue;
        // Every CLASS-template param must have been bound — the ctor's
        // own params can stay unbound (they vanish in the result
        // `Cls<class_params…>`). When a class param is unbound the
        // ctor signature didn't mention it, so this guide isn't
        // viable; skip and try the next ctor. Pack params count as
        // bound when they have a `pack_mapping` entry (possibly
        // zero-length, e.g. `Tuple{}` with the empty pack).
        bool all_bound = true;
        for (auto nm : class_param_names) {
            if (nm == class_pack_param) {
                if (!pack_mapping.count(nm)) { all_bound = false; break; }
            } else if (!mapping.count(nm)) {
                // Default-arg params don't need to be deduced — the
                // result builder will leave them as the default.
                if (class_param_has_default.count(nm)) continue;
                all_bound = false; break;
            }
        }
        if (!all_bound) continue;

        // Synthesise the result TemplateId `Cls<param1, param2, …>`.
        // Non-pack params land as `NameRef name` (substitute swaps
        // in the bound type). The single pack param becomes a
        // `PackExpansion(NameRef pack_name)`. For non-deduced
        // default-arg class params we emit the default expression
        // itself (taken from the param's TemplateParamList entry)
        // so `instantiate_all`'s `build_mapping` — which requires
        // `args.size() == params.size()` — sees a full arg list.
        // Without this `vector<int>` from CTAD against a primary
        // `template<class T, class Allocator = allocator<T>>` would
        // fail to instantiate (1 arg vs 2 params).
        auto raw_args = std::make_unique<Node>();
        raw_args->kind = NodeKind::TemplateArgList;
        for (const auto& p : tpl_params.children) {
            if (!p) continue;
            const Node* nm = param_name(*p);
            if (!nm) continue;
            if (class_param_has_default.count(nm->text)
                && !mapping.count(nm->text)
                && nm->text != class_pack_param) {
                // Emit the default-arg expression. Schemas:
                //   TemplateTypeParam children: (NameRef, default-type)
                //   TemplateNonTypeParam children: (Type, NameRef, default-expr)
                std::size_t def_idx =
                    (p->kind == NodeKind::TemplateTypeParam) ? 1 : 2;
                if (def_idx < p->children.size() && p->children[def_idx]) {
                    raw_args->children.push_back(
                        deep_copy(*p->children[def_idx]));
                }
                continue;
            }
            auto nr = std::make_unique<Node>();
            nr->kind = NodeKind::NameRef;
            nr->text = nm->text;
            nr->is_dependent = true;
            if (p->is_pack) {
                auto pe = std::make_unique<Node>();
                pe->kind = NodeKind::PackExpansion;
                pe->children.push_back(std::move(nr));
                raw_args->children.push_back(std::move(pe));
            } else {
                raw_args->children.push_back(std::move(nr));
            }
        }
        SubstitutionResult sr = substitute(*raw_args, mapping, pack_mapping, st.target_info());
        if (!sr.ok || !sr.tree) continue;

        auto head = std::make_unique<Node>();
        head->kind = NodeKind::NameRef;
        head->text = primary.name;
        head->resolved_decl = const_cast<Declaration*>(&primary);

        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->children.push_back(std::move(head));
        tid->children.push_back(std::move(sr.tree));
        return tid;
    }
    return nullptr;
}

// Copy deduction candidate per [over.match.class.deduct]/1.9: on top
// of the ctor-derived guides the standard synthesises
// `Cls(Cls<class_params…>) -> Cls<class_params…>`, and it beats every
// other candidate on the [over.match.best]/2.10 tie-break. So a
// single initialiser that already IS a specialisation of the class
// template copies its own type rather than nesting: `Box c(b);` with
// `b : Box<int>` is `Box<int>`, not `Box<Box<int>>` via the `Box(T)`
// ctor. The rule holds for brace-init too — `vector v{v1}` is
// `vector<int>`, NOT `vector<vector<int>>` through the
// `initializer_list` ctor (#373).
NodePtr try_copy_deduction_candidate(SymbolTable& st, const Scope* scope,
                                       const Declaration& primary,
                                       const Node& args_holder) {
    const Node* only_arg = nullptr;
    for (const auto& c : args_holder.children) {
        if (!c) continue;
        if (only_arg) return nullptr;  // more than one initialiser
        only_arg = c.get();
    }
    if (!only_arg) return nullptr;
    NodePtr arg_type = ctad_argument_type(*only_arg, st, scope);
    if (!arg_type) return nullptr;
    // `const Box<int>&` still names the same specialisation — the
    // candidate takes its parameter by value, so peel top-level cv /
    // reference wrappers before matching.
    const Node* probe = arg_type.get();
    while (probe
            && (probe->kind == NodeKind::QualifiedType
                 || probe->kind == NodeKind::ReferenceType)
            && !probe->children.empty()) {
        probe = probe->children[0].get();
    }
    if (!probe) return nullptr;
    const Node* tid = nullptr;
    if (probe->kind == NodeKind::TemplateId) {
        tid = probe;
    } else if (probe->kind == NodeKind::QualifiedName
                && !probe->children.empty()
                && probe->children.back()
                && probe->children.back()->kind == NodeKind::TemplateId) {
        tid = probe->children.back().get();
    }
    if (!tid || tid->children.size() < 2) return nullptr;
    if (!tid->children[0] || !tid->children[1]) return nullptr;
    if (tid->children[1]->kind != NodeKind::TemplateArgList) return nullptr;
    if (tid->children[1]->children.empty()) return nullptr;

    // Same class template? `infer_type` frequently hands back a
    // freshly synthesised type node whose head carries no
    // `resolved_decl`, so fall back to the template's name when the
    // head doesn't resolve at all (a head that resolves to a
    // DIFFERENT primary is a real mismatch and bails).
    const Node& head = *tid->children[0];
    const Declaration* arg_primary = resolved_class_template_primary(head);
    if (arg_primary != &primary) {
        if (arg_primary) return nullptr;
        std::string_view head_name;
        if (head.kind == NodeKind::NameRef) {
            head_name = head.text;
        } else if (head.kind == NodeKind::QualifiedName
                    && !head.children.empty()
                    && head.children.back()
                    && head.children.back()->kind == NodeKind::NameRef) {
            head_name = head.children.back()->text;
        }
        if (head_name.empty() || head_name != primary.name) return nullptr;
    }
    auto new_head = std::make_unique<Node>();
    new_head->kind = NodeKind::NameRef;
    new_head->text = primary.name;
    new_head->resolved_decl = const_cast<Declaration*>(&primary);

    auto result = std::make_unique<Node>();
    result->kind = NodeKind::TemplateId;
    result->children.push_back(std::move(new_head));
    result->children.push_back(deep_copy(*tid->children[1]));
    return result;
}

// The pattern of the base `Fs...` of an aggregate that has no other base and
// no constructor, and the name of the pack; null for every other class.
const Node* sole_base_expansion(const Node& cls, const Node& body, const Node& tpl_params, std::string_view& pack) {
    const Node* const bases = first_child_of_kind(cls, NodeKind::BaseSpecList);
    if (!bases || bases->children.size() != 1 || !bases->children[0]
        || bases->children[0]->kind != NodeKind::PackExpansion || bases->children[0]->children.empty())
        return nullptr;
    const Node* const base = bases->children[0]->children[0].get();
    const bool open = base && base->kind == NodeKind::BaseSpec && base->int_value != 1 && !base->children.empty()
        && (base->keyword_id == KeywordId::Public
            || (base->keyword_id == KeywordId::Invalid && cls.keyword_id == KeywordId::Struct));
    if (!open) return nullptr;
    for (const auto& m : body.children) {
        const Node* c = m.get();
        while (c && !c->children.empty() && (c->kind == NodeKind::TemplateDecl || c->kind == NodeKind::DeclModifierList))
            c = c->children.back().get();
        if (c && (c->kind == NodeKind::CtorDecl || c->kind == NodeKind::CtorDef)) return nullptr;
    }
    const Node* const pattern = base->children.back().get();
    for (const auto& p : tpl_params.children) {
        const Node* const name = p && p->is_pack ? param_name(*p) : nullptr;
        if (name && pattern && names_parameter(*pattern, name->text)) {
            pack = name->text;
            return pattern;
        }
    }
    return nullptr;
}

// Aggregate-deduction candidate per [over.match.class.deduct]/1.8.
// For an aggregate class template with public data members, treat
// each member's type as a positional "param" and match against the
// call args. Generalises the previous `T[N]`-only fallback to any
// per-field shape.
//
// Limitations carried over from V1: pack data members, bases that are no
// pack expansion and member types involving NTTP arithmetic are still
// rejected.
NodePtr try_implicit_aggregate_guide(SymbolTable& st, const Scope* scope,
                                      const Declaration& primary,
                                      const Node& args_holder) {
    const Node* td = primary.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl) return nullptr;
    if (td->children.size() < 2) return nullptr;
    const Node& tpl_params = *td->children[0];
    if (tpl_params.kind != NodeKind::TemplateParamList) return nullptr;
    if (tpl_params.children.empty()) return nullptr;

    const Node& cls = *td->children[1];
    if (cls.kind != NodeKind::ClassDecl) return nullptr;
    const Node* body = first_child_of_kind(cls, NodeKind::ClassBody);
    if (!body) return nullptr;
    // `struct overloaded : Fs... { using Fs::operator()...; };` — the bases
    // are elements too, and an expansion takes all the initializers.
    std::string_view base_pack;
    const Node* const base_pattern = sole_base_expansion(cls, *body, tpl_params, base_pack);

    std::unordered_set<std::string_view> param_names;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm || (p->is_pack && nm->text != base_pack)) return nullptr;
        param_names.insert(nm->text);
    }

    // Collect own data fields (VarDecls). Skip nested ClassDecls,
    // function decls/defs, ctor/dtor decls, type aliases, etc.
    // Designated-init args bind by member name, so we'd need a
    // different path; reject for now.
    std::vector<const Node*> field_types;
    for (const auto& m : body->children) {
        // #785 — a wrapped `mutable` / `alignas` member is a field too.
        const Node* c = ast_helpers::nonstatic_data_member(m.get());
        if (!c || c->kind != NodeKind::VarDecl) continue;
        if (c->children.empty()) continue;
        field_types.push_back(c->children[0].get());
    }
    if (field_types.empty() == !base_pattern) return nullptr;

    std::size_t arg_count = 0;
    for (const auto& c : args_holder.children) {
        if (c) ++arg_count;
    }
    if (!base_pattern && arg_count != field_types.size()) return nullptr;
    for (const auto& c : args_holder.children) {
        if (c && c->kind == NodeKind::DesignatedInit) return nullptr;
    }

    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> owned;
    if (base_pattern && !deduce_pack(*base_pattern, base_pack, args_holder, 0, {}, mapping, packs, owned, st, scope))
        return nullptr;
    std::size_t k = 0;
    for (std::size_t i = 0; i < field_types.size(); ++i) {
        const Node* ft = field_types[i];
        if (!ft) return nullptr;
        const Node* arg = nullptr;
        std::size_t cur = 0;
        for (const auto& c : args_holder.children) {
            if (!c) continue;
            if (cur == k) { arg = c.get(); break; }
            ++cur;
        }
        if (!arg) return nullptr;
        if (!deduce_parameter(*ft, *arg, param_names, {}, mapping, owned, st, scope)) return nullptr;
        ++k;
    }
    // All class-template params must bind.
    for (auto nm : param_names) {
        if (!mapping.count(nm) && !packs.count(nm)) return nullptr;
    }

    auto raw_args = std::make_unique<Node>();
    raw_args->kind = NodeKind::TemplateArgList;
    for (const auto& p : tpl_params.children) {
        if (!p) continue;
        const Node* nm = param_name(*p);
        if (!nm) continue;
        auto nr = std::make_unique<Node>();
        nr->kind = NodeKind::NameRef;
        nr->text = nm->text;
        nr->is_dependent = true;
        if (p->is_pack) {
            auto expansion = std::make_unique<Node>();
            expansion->kind = NodeKind::PackExpansion;
            expansion->children.push_back(std::move(nr));
            nr = std::move(expansion);
        }
        raw_args->children.push_back(std::move(nr));
    }
    SubstitutionResult sr = substitute(*raw_args, mapping, packs, st.target_info());
    if (!sr.ok || !sr.tree) return nullptr;

    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    head->text = primary.name;
    head->resolved_decl = const_cast<Declaration*>(&primary);

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->children.push_back(std::move(head));
    tid->children.push_back(std::move(sr.tree));
    return tid;
}

bool declared_explicit(const Node& guide) {
    return std::any_of(guide.children.begin(), guide.children.end(), [](const NodePtr& c) {
        return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Explicit; });
}

// Deduce the class-template arguments for the type-slot node `type_n`
// from the initialiser / call arguments in `args_holder`. Returns the
// deduced TemplateId on success (ownership transferred to the caller),
// null when `type_n` isn't a bare class-template name or when no
// deduction candidate matched. `copied`: for `B b = e;`, which takes no
// explicit constructor or guide, and `B b = {e};`.
NodePtr deduce_class_template_id(SymbolTable& st, const Scope* scope,
                                 const Node& type_n,
                                 const Node& args_holder, bool is_brace,
                                 bool copied = false) {
    const bool converting_only = copied && !is_brace;
    // CTAD fires only when the declared type omits template arguments
    // (`vector v{…}`) or supplies an empty `<>` list. If the user wrote
    // `vector<int> v{…}`, the missing trailing args are filled from the
    // primary template's defaults — not deduced from the init — so
    // bailing out here keeps the type the user wrote verbatim.
    {
        const Node* tid = nullptr;
        if (type_n.kind == NodeKind::TemplateId) {
            tid = &type_n;
        } else if (type_n.kind == NodeKind::QualifiedName
                   && !type_n.children.empty()
                   && type_n.children.back()
                   && type_n.children.back()->kind == NodeKind::TemplateId) {
            tid = type_n.children.back().get();
        }
        if (tid && tid->children.size() >= 2
            && tid->children[1]
            && tid->children[1]->kind == NodeKind::TemplateArgList
            && !tid->children[1]->children.empty()) {
            return nullptr;
        }
    }
    const Declaration* d = resolved_class_template_primary(type_n);
    if (!d) return nullptr;
    // [temp.local]/1 — an UNQUALIFIED use of a class template's own
    // name inside its scope (a member body, a nested class, a lambda in
    // a member, a default member initialiser; a partial
    // specialisation's body names ITS specialisation) is the
    // injected-class-name: the current specialisation, never a
    // placeholder for a deduced class type, so it is not a CTAD
    // context ([dcl.type.class.deduct]/1 names a template-name).
    // `substitute` rewrites it into the instance's own TemplateId
    // (InjectedClassNameMap); deducing here instead rewrote the
    // PATTERN into `W<decltype(arg)>` and filed a decoy instance
    // (w16 review: `W(0)` in `W<double>` materialised `W<int>`, whose
    // static_assert and static initialisers then ran).
    if (names_injected_class(type_n, d, scope)) return nullptr;
    const DecltypeAnswersKept one_question;   // the guides ask the same of the same arguments

    // After any deduction-guide path produces a deduced TemplateId,
    // the synthetic head NameRef may have lost the original
    // qualifier (`std::vector` → bare `vector`). Restore the
    // original qualifier shape before handing the type back to the
    // instantiator: `instantiate_all`'s class lookup uses the head
    // as-is, and a bare NameRef won't reach a primary that lives
    // in a non-current namespace. We swap in a deep-copy of the
    // original `type_n` and pin its `resolved_decl` to the same
    // primary `d`.
    auto rebind_head = [&](NodePtr& deduced) {
        if (!deduced || deduced->kind != NodeKind::TemplateId) return;
        if (deduced->children.empty()) return;
        if (type_n.kind != NodeKind::QualifiedName) return;
        deduced->children[0] = deep_copy(type_n);
        // Make sure the new head is resolvable to the primary so
        // `lower_type` / `instantiate_all` can pin it. Walk to the
        // leaf NameRef and set resolved_decl.
        Node* head = deduced->children[0].get();
        if (head->kind == NodeKind::QualifiedName
            && !head->children.empty()
            && head->children.back()
            && head->children.back()->kind == NodeKind::NameRef) {
            head->children.back()->resolved_decl =
                const_cast<Declaration*>(d);
            head->resolved_decl = const_cast<Declaration*>(d);
        }
    };

    // All guides compete. Where one of them, or an argument, is not read, the first that fits is taken below.
    if (std::all_of(args_holder.children.begin(), args_holder.children.end(), [&](const NodePtr& a) {
            return a && ctad_argument_type(*a, st, scope); })) {
        DeducedClass chosen = deduce_class(st, *d, args_holder, is_brace, copied ? ClassInit::Copy : ClassInit::Direct, scope);
        if (chosen.known) {
            rebind_head(chosen.type);
            return std::move(chosen.type);
        }
        // `priority_queue(from_range, v)`: whether `less<int>` is an allocator is known when it is made. The first guide
        // that fits would be `priority_queue(Compare, Container)`.
        if (chosen.waits && !semantics::in_final_fold()) return nullptr;
    }

    // 0) The copy deduction candidate outranks every guide below
    //    ([over.match.best]/2.10), so try it first.
    if (NodePtr deduced = try_copy_deduction_candidate(st, scope, *d,
                                                          args_holder)) {
        rebind_head(deduced);
        return deduced;
    }

    // 0b) [over.match.list]/1 — for a BRACED initializer the first
    //     phase of list-initialization considers only the
    //     initializer-list candidates; the element-wise ones are
    //     reached only if that phase finds nothing viable. #710 built
    //     that two-pass sweep inside `try_implicit_ctor_guide`, but the
    //     EXPLICIT guides below ran unconditionally BEFORE it, so an
    //     element-wise explicit guide whose arity happens to match the
    //     brace element count won outright: once std/vector's
    //     `vector(InputIt, InputIt, Allocator = Allocator())` guide
    //     started folding (#1225), `std::vector v{3,1,4}` deduced
    //     `InputIt = int, Allocator = int`. Run the whole first phase —
    //     explicit initializer-list guides, then the initializer-list
    //     CTORS — ahead of every second-phase candidate. #1225.
    bool waits = false;   // the type a guide gives is not known yet
    if (is_brace && !args_holder.children.empty()) {
        for (const Node* guide : d->deduction_guides) {
            if (!guide || !guide_is_init_list_candidate(*guide)) continue;
            if (NodePtr deduced = try_apply_guide(st, scope, *guide,
                                                     args_holder, waits)) {
                rebind_head(deduced);
                return deduced;
            }
            if (waits) return nullptr;
        }
        if (NodePtr deduced = try_implicit_ctor_guide(
                st, scope, *d, args_holder, is_brace,
                /*init_list_phase_only=*/true)) {
            rebind_head(deduced);
            return deduced;
        }
    }

    // 1) Try explicit deduction guides.
    // Of two that give different classes each instance takes the better one: `view v(a);` with `const A<T>& a`, and the
    // guides of an `A<T>&` and of a `const A<T>&`.
    const auto left_to_the_instance = [&](const Node* taken, const Node& deduced) {
        if (!scope_inside_template(scope) || std::none_of(args_holder.children.begin(), args_holder.children.end(), [&](const NodePtr& a) {
                const NodePtr type = a ? ctad_argument_type(*a, st, scope) : nullptr;
                return type && tree_has_dependent_name_ref(*type); })) return false;
        bool after = false;
        for (const Node* const guide : d->deduction_guides) {
            after |= guide == taken;
            if (!guide || !after || guide == taken || (converting_only && declared_explicit(*guide))) continue;
            const NodePtr other = try_apply_guide(st, scope, *guide, args_holder, waits);
            if (waits || (other && !same_canonical_type(*other, deduced, st.target_info()))) return true;
        }
        return false;
    };
    for (const Node* guide : d->deduction_guides) {
        if (!guide || (converting_only && declared_explicit(*guide))) continue;
        NodePtr deduced = try_apply_guide(st, scope, *guide, args_holder, waits);
        if (deduced) {
            if (left_to_the_instance(guide, *deduced)) return nullptr;
            rebind_head(deduced);
            return deduced;
        }
        if (waits) return nullptr;
    }

    // `S s;`, `S{}`, `new S`: nothing is deduced, by the guide of the default constructor or of
    // one with default arguments, so each parameter takes its default, and a pack nothing.
    if (args_holder.children.empty()) {
        const Node* const params = d->template_decl_node ? first_child_of_kind(*d->template_decl_node, NodeKind::TemplateParamList) : nullptr;
        if (!params || std::any_of(params->children.begin(), params->children.end(), [](const NodePtr& p) {
                return !p || (!p->is_pack && !ast_helpers::template_param_default(*p)); })) return nullptr;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->start_loc = type_n.start_loc;
        args->end_loc = type_n.end_loc;
        if (template_constraints_fail(*d, *args, st, scope)) return nullptr;
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->start_loc = type_n.start_loc;
        tid->end_loc = type_n.end_loc;
        tid->children.push_back(deep_copy(type_n));
        tid->children.push_back(std::move(args));
        return tid;
    }

    // 2) Constructor-derived implicit guides per
    //    [over.match.class.deduct]/1.7 — synthesise a guide from
    //    each non-template ctor and try to deduce against the call.
    //    Its constraints are those of the class: `split_view(V, P)` is no guide for a `V` that is no view.
    if (NodePtr deduced = try_implicit_ctor_guide(st, scope, *d, args_holder, is_brace,
                                                  /*init_list_phase_only=*/false, converting_only);
        deduced && !(deduced->kind == NodeKind::TemplateId && template_constraints_fail(*d, *deduced->children[1], st, scope))) {
        rebind_head(deduced);
        return deduced;
    }

    // 3) Aggregate-deduction candidate per
    //    [over.match.class.deduct]/1.8. Only runs for brace-init,
    //    matching the call args against the class's public data
    //    members in declaration order. Skipped when explicit guides
    //    or ctor-based implicit guides already produced a match.
    if (is_brace) {
        if (NodePtr deduced = try_implicit_aggregate_guide(
                st, scope, *d, args_holder)) {
            rebind_head(deduced);
            return deduced;
        }
    }

    // 3) Aggregate single-array-field fallback (covers std::array
    //    even when its explicit guide uses `1 + sizeof...(U)` which
    //    the simple deduction-substitution path above can't fold).
    if (is_brace) {
        std::string_view tparam, nparam;
        if (!match_array_shape(*d, tparam, nparam)) return nullptr;
        if (!args_holder.children[0]) return nullptr;
        NodePtr t_arg = ctad_argument_type(*args_holder.children[0], st, scope);
        if (!t_arg) return nullptr;
        t_arg = deep_copy(*ast_helpers::peel_cv(t_arg.get()));
        auto n_arg = std::make_unique<Node>();
        n_arg->kind = NodeKind::IntegerLit;
        n_arg->int_value = static_cast<std::int64_t>(args_holder.children.size());
        n_arg->start_loc = args_holder.start_loc;
        n_arg->end_loc = args_holder.end_loc;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->start_loc = type_n.start_loc;
        args->end_loc = type_n.end_loc;
        args->children.push_back(std::move(t_arg));
        args->children.push_back(std::move(n_arg));
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->start_loc = type_n.start_loc;
        tid->end_loc = type_n.end_loc;
        tid->children.push_back(deep_copy(type_n));
        tid->children.push_back(std::move(args));
        return tid;
    }
    return nullptr;
}

// [dcl.type.class.deduct]/1: the placeholder for a deduced class
// type may be cv-qualified — `const B cb(42L);` declares `cb` as
// `const B<long>`, `new const B(42L)` allocates a `const B<long>`. The
// parser wraps the template name in one `QualifiedType` per cv keyword
// (child 0 is the qualified type), so deduction runs on the innermost
// slot and only that slot is replaced, keeping the cv wrappers around
// the deduced specialisation (#2796).
NodePtr& cv_peeled_type_slot(NodePtr& type_slot) {
    NodePtr* slot = &type_slot;
    while (*slot && (*slot)->kind == NodeKind::QualifiedType
           && !(*slot)->children.empty() && (*slot)->children[0]) {
        slot = &(*slot)->children[0];
    }
    return *slot;
}

bool any_deduced = false;   // in this walk

// The class of an object without an initializer, or with an empty one.
void apply_without_arguments(SymbolTable& st, NodePtr& slot, const Scope* scope) {
    if (!slot || !names_undeduced_class(*slot, scope)) return;
    Node none;
    none.kind = NodeKind::ArgList;
    NodePtr deduced = deduce_class_template_id(st, scope, *slot, none, /*is_brace=*/false);
    if (!deduced) return;
    slot = std::move(deduced);
    any_deduced = true;
}

void apply_one(SymbolTable& st, Node& var_decl, const Scope* scope, bool of_class) {
    if (var_decl.children.empty() || !var_decl.children[0]) return;
    NodePtr& slot = cv_peeled_type_slot(var_decl.children[0]);
    if (var_decl.children.size() < 3 || !var_decl.children[2]) {
        if (!of_class) apply_without_arguments(st, slot, scope);
        return;
    }
    const Node& type_n = *slot;
    const Node& init_n = *var_decl.children[2];
    bool is_brace = false;
    const Node* args_holder = call_args_of_init(init_n, is_brace);
    if (!args_holder) {
        // `B b = e;`: `e` is the one argument ([over.match.class.deduct]/1).
        if (!names_undeduced_class(type_n, scope)) return;
        Node args;
        args.kind = NodeKind::ArgList;
        args.start_loc = init_n.start_loc;
        args.end_loc = init_n.end_loc;
        args.children.push_back(std::move(var_decl.children[2]));
        NodePtr deduced = deduce_class_template_id(st, scope, type_n, args, /*is_brace=*/false,
                                                   /*copied=*/true);
        var_decl.children[2] = std::move(args.children[0]);
        if (deduced) {
            slot = std::move(deduced);
            any_deduced = true;
        }
        return;
    }
    if (args_holder->children.empty()) {
        if (!of_class) apply_without_arguments(st, slot, scope);
        return;
    }
    if (NodePtr deduced = deduce_class_template_id(st, scope, type_n, *args_holder, is_brace,
                                                   is_brace && args_holder->punct_id == PunctuatorId::Assign)) {
        slot = std::move(deduced);
        any_deduced = true;
    }
}

// A functional cast / explicit temporary spelled with a bare class
// template name — `return W(7);`, `f(W{1,2})`, `new W(7)` — is a CTAD
// context too ([dcl.type.class.deduct]/1), not just a variable
// declaration. Both shapes park the callee in child 0 and the argument
// holder (ArgList for parens, InitList for braces) in child 1, so the
// same deduction that fills a VarDecl's type slot fills the callee; the
// placement form `new (p) W(7)` has both one further.
// A new-type-id may carry cv (`new const W(7)`) — a functional cast
// may not — and the parser then folds a single parenthesised
// initialiser as a `ParenExpr`, the VarDecl init shape.
void apply_functional_cast(SymbolTable& st, Node& call, const Scope* scope) {
    const bool is_new = call.kind == NodeKind::NewExpr;
    const std::size_t at = is_new && call.is_pack ? 1 : 0;
    if (call.children.size() <= at || !call.children[at]) return;
    if (call.children.size() == at + 1 || !call.children[at + 1]) {
        if (is_new) apply_without_arguments(st, cv_peeled_type_slot(call.children[at]), scope);
        return;
    }
    NodePtr& slot = is_new ? cv_peeled_type_slot(call.children[at])
                           : call.children[at];
    const Node& callee = *slot;
    const Node* args_holder = call.children[at + 1].get();
    bool is_brace = false;
    if (args_holder->kind == NodeKind::InitList) is_brace = true;
    else if (is_new && args_holder->kind != NodeKind::ArgList) {
        args_holder = call_args_of_init(*args_holder, is_brace);
        if (!args_holder) return;
    } else if (args_holder->kind != NodeKind::ArgList) return;
    if (args_holder->children.empty()) {
        apply_without_arguments(st, slot, scope);
        return;
    }
    if (NodePtr deduced = deduce_class_template_id(st, scope, callee,
                                                   *args_holder, is_brace)) {
        slot = std::move(deduced);
        any_deduced = true;
    }
}

void walk(SymbolTable& st, Node& n, const Scope* scope) {
    const Scope* here = scope;
    if (auto* s = st.scope_for(&n)) here = s;
    replace_injected_base_name(st, n, here);
    for (auto& c : n.children) {
        if (c) walk(st, *c, here);
    }
    if (n.kind == NodeKind::VarDecl) {
        // A member is initialized here only when it is static and inline.
        apply_one(st, n, here, here && here->kind == ScopeKind::Class);
    } else if (n.kind == NodeKind::DeclModifierList && here && here->kind == ScopeKind::Class) {
        const auto has = [&](KeywordId k) {
            return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
                return c && c->kind == NodeKind::TokenKw && c->keyword_id == k; });
        };
        if (has(KeywordId::Static) && has(KeywordId::Inline))
            for (auto& c : n.children) if (c && c->kind == NodeKind::VarDecl) apply_one(st, *c, here, false);
    } else if (n.kind == NodeKind::CallExpr || n.kind == NodeKind::NewExpr) {
        apply_functional_cast(st, n, here);
    }
}

}  // namespace

bool apply_ctad(SymbolTable& st, Node& root) {
    // The pass writes types and adds no declaration: the constraints of the guides fold with one set of maps.
    const FoldMapWindow fold_maps(st, "apply_ctad");
    any_deduced = false;
    LambdaSites sites;
    collect_lambda_sites(st, root, nullptr, sites);
    g_lambda_sites = &sites;
    walk(st, root, nullptr);
    g_lambda_sites = nullptr;
    return any_deduced;
}

bool is_undeduced_class(const Node& type, const Scope* scope) {
    const Node* t = &type;
    while ((t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::PointerType)
           && !t->children.empty() && t->children[0])
        t = t->children[0].get();
    // A name made for an instance, `Four<int>`, is that class.
    const Node* const leaf = t->kind == NodeKind::QualifiedName && !t->children.empty() ? t->children.back().get() : t;
    if (leaf && leaf->kind == NodeKind::NameRef && leaf->text.find('<') != std::string_view::npos) return false;
    return names_undeduced_class(*t, scope);
}

bool holds_missing_member(const Node& n, SymbolTable& st, const Scope* scope) {
    return substituted_member_provably_missing(n, st, scope, 0);
}

bool has_undeduced_argument(const Node& type, const Scope* scope) {
    if (type.kind == NodeKind::DecltypeExpr || type.kind == NodeKind::LambdaExpr) return false;
    if (type.kind == NodeKind::TemplateId && type.children.size() > 1 && type.children[0] && type.children[1]) {
        const Node& head = *type.children[0];
        const Declaration* named = head.resolved_decl;
        if (!named && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            named = head.children.back()->resolved_decl;
        const Node* const td = named ? named->template_decl_node.get() : nullptr;
        const Node* const params = td && !td->children.empty() ? td->children[0].get() : nullptr;
        const auto& args = type.children[1]->children;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (!args[i]) continue;
            if (type_contains_auto_anchor(*args[i])) return true;
            // `Holder<std::vector>`: a template is an argument too.
            const Node* const param = params && !params->children.empty()
                ? params->children[std::min(i, params->children.size() - 1)].get() : nullptr;
            if (param && param->kind == NodeKind::TemplateTypeParam && is_undeduced_class(*args[i], scope)) return true;
        }
    }
    return std::any_of(type.children.begin(), type.children.end(),
                       [&](const NodePtr& c) { return c && has_undeduced_argument(*c, scope); });
}

bool class_provably_not_deduced(SymbolTable& st, const Node& n, const Scope* scope, std::string& why) {
    const bool object = n.kind == NodeKind::VarDecl;
    const std::size_t at = n.kind == NodeKind::NewExpr && n.is_pack ? 1 : 0;
    if ((!object && n.kind != NodeKind::CallExpr && n.kind != NodeKind::NewExpr) || n.children.size() <= at
        || !n.children[at] || (object && scope && scope->kind == ScopeKind::Class)) return false;
    const Node& named = *ast_helpers::peel_cv(n.children[at].get());
    if ((named.kind != NodeKind::NameRef && named.kind != NodeKind::QualifiedName) || !names_undeduced_class(named, scope))
        return false;
    const Declaration* const primary = resolved_class_template_primary(named);
    if (!primary) return false;
    // `D::B` for a `struct D : B<int>` is the injected-class-name of the base ([temp.local]/1), a class.
    if (named.kind == NodeKind::QualifiedName && named.children.size() > 1) {
        const Node* const of = named.children[named.children.size() - 2].get();
        const Declaration* const cls = of ? of->resolved_decl : nullptr;
        if ((!cls || cls->kind != DeclKind::Namespace)
            && (!primary->owning_scope || primary->owning_scope->kind != ScopeKind::Class)) return false;
    }
    const std::size_t slot = object ? 2 : at + 1;
    const Node* const init = n.children.size() > slot ? n.children[slot].get() : nullptr;
    bool braced = init && init->kind == NodeKind::InitList;
    bool copied = object && braced && init->punct_id == PunctuatorId::Assign;
    const Node* args = !init || init->kind == NodeKind::ArgList ? init : call_args_of_init(*init, braced);
    Node value;   // `B b = e;`
    if (init && !args) {
        if (!object) return false;
        value.kind = NodeKind::ArgList;
        value.children.push_back(deep_copy(*init));
        args = &value;
        copied = true;
    }
    const std::string name = "'" + std::string(primary->name) + "'";
    if (!args || args->children.empty()) {   // each parameter has to have a default argument
        if (!primary->deduction_guides.empty()) return false;
        why = "the template arguments of " + name + " are not deduced without an initializer";
        return true;
    }
    if (std::any_of(args->children.begin(), args->children.end(), [&](const NodePtr& a) {
            return !a || !ctad_argument_type(*a, st, scope); })) return false;
    const DeducedClass chosen = deduce_class(st, *primary, *args, braced, copied ? ClassInit::Copy : ClassInit::Direct, scope);
    if (!chosen.known || chosen.type) return false;
    why = "the template arguments of " + name + " are not deduced: "
        + (chosen.ambiguous ? "two of its deduction guides are equally good" : "none of its deduction guides takes the initializer");
    return true;
}

// An argument's type can make an instance, whose own classes are deduced then: `any_deduced` is put back.
bool deduce_classes_in(SymbolTable& st, Node& tree, const Scope* scope) {
    const bool before = std::exchange(any_deduced, false);
    walk(st, tree, scope);
    return std::exchange(any_deduced, before);
}

bool apply_ctad_in_instance(SymbolTable& st, Node& tree) { return deduce_classes_in(st, tree, nullptr); }

bool apply_ctad_with_instances(SymbolTable& st, Node& root, InstanceRegistry& registry) {
    const FoldMapWindow fold_maps(st, "apply_ctad_with_instances");
    bool changed = apply_ctad(st, root);
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        Instance* const inst = registry.entries()[i].get();
        if (!inst || inst->pruned || !inst->tree || !apply_ctad_in_instance(st, *inst->tree)) continue;
        inst->scan_done = false;   // for the class that it names now
        changed = true;
    }
    return changed;
}

}  // namespace semantics
