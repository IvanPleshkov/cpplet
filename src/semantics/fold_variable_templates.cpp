#include "semantics/fold_variable_templates.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <string_view>
#include <unordered_map>
#include <utility>

namespace semantics {

namespace {

// Find the bare `VarDecl` inside a TemplateDecl's wrapped decl slot.
// Variable templates parse as either `TemplateDecl(params, VarDecl)`
// or, when modifiers are present (`constexpr`, `static`), as
// `TemplateDecl(params, DeclModifierList(modifiers..., VarDecl))`.
// Returns null if the wrapped decl is not a var-template shape.
const Node* var_decl_from_template(const Node& tdecl) {
    const Node* wrapped = template_wrapped_decl(tdecl);
    if (!wrapped) return nullptr;
    if (wrapped->kind == NodeKind::VarDecl) return wrapped;
    if (wrapped->kind == NodeKind::DeclModifierList) {
        // The actual declaration trails any modifier tokens — walk
        // back-to-front so we find the latest VarDecl child.
        for (std::size_t i = wrapped->children.size(); i > 0; --i) {
            const auto& c = wrapped->children[i - 1];
            if (c && c->kind == NodeKind::VarDecl) return c.get();
        }
    }
    return nullptr;
}

// Find the ClassDecl inside a TemplateDecl wrapping a class template.
const Node* class_decl_from_template(const Node& tdecl) {
    const Node* wrapped = template_wrapped_decl(tdecl);
    if (!wrapped) return nullptr;
    if (wrapped->kind == NodeKind::ClassDecl) return wrapped;
    return nullptr;
}

// If `class_decl` is `struct X : bool_constant<EXPR> {}` (or
// `: integral_constant<T, EXPR>`), or has a `static constexpr T
// value = EXPR;` member directly, return the EXPR node to inline
// for `X<args>::value`. The optional `type_aliases` map lets the
// matcher peel through `using true_type = bool_constant<true>;`-
// style aliases, both when the base is a bare `NameRef` (`: true_type`)
// and when its head is itself an alias (`: bool_constant<…>`). The
// returned expression is borrowed from the AST — when peeling
// produced a synthetic literal, the location pointer stays valid for
// the alias-target's lifetime, which spans the whole compile.
const Node* extract_value_expr(
    const Node& class_decl,
    const std::unordered_map<std::string_view, const Node*>* type_aliases = nullptr) {
    auto peel_alias = [&](std::string_view name) -> const Node* {
        if (!type_aliases) return nullptr;
        auto it = type_aliases->find(name);
        return it == type_aliases->end() ? nullptr : it->second;
    };

    // Path A — inherits from `bool_constant<EXPR>` /
    // `integral_constant<T, V>`. Take the last template arg. When
    // the base is `true_type` / `false_type` (or any other
    // alias-onto-bool_constant), peel one hop through the alias map
    // and try again. The peel only fires when the head's args reach
    // a concrete leaf — chains that bottom out at another alias
    // template are out of scope for this cheap fold.
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::BaseSpec) continue;
        if (c->children.empty()) break;
        const Node* spec = c->children[0].get();
        // Bare alias base — `: true_type` parses as a NameRef
        // BaseSpec child. Hop through the alias map once and
        // re-try; the alias body is itself a TemplateId.
        if (spec && spec->kind == NodeKind::NameRef) {
            if (const Node* aliased = peel_alias(spec->text)) {
                spec = aliased;
            } else {
                break;
            }
        }
        if (!spec || spec->kind != NodeKind::TemplateId
            || spec->children.size() < 2) break;
        const Node& head = *spec->children[0];
        std::string_view base_name;
        if (head.kind == NodeKind::NameRef) base_name = head.text;
        else if (head.kind == NodeKind::QualifiedName
                  && !head.children.empty()
                  && head.children.back()->kind == NodeKind::NameRef) {
            base_name = head.children.back()->text;
        }
        if (base_name != "bool_constant"
            && base_name != "integral_constant") break;
        const Node& args = *spec->children[1];
        if (args.kind != NodeKind::TemplateArgList
            || args.children.empty()) break;
        return args.children.back().get();
    }

    // Path B — own `static constexpr T value = EXPR;` member.
    // Used by `integral_constant<T, V>` itself: not derived from
    // anyone, defines `value` directly in the class body.
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            const Node* probe = member.get();
            // Walk through DeclModifierList wrapper (the modifier
            // tokens come first; the actual VarDecl is the last
            // child).
            if (probe->kind == NodeKind::DeclModifierList
                && !probe->children.empty()) {
                probe = probe->children.back().get();
                if (!probe) continue;
            }
            if (probe->kind != NodeKind::VarDecl) continue;
            if (probe->children.size() < 3) continue;
            const Node& name = *probe->children[1];
            if (name.kind != NodeKind::NameRef
                || name.text != "value") continue;
            return probe->children[2].get();
        }
        break;
    }
    return nullptr;
}

// Pull the variable's name out of a VarDecl ([Type, NameRef, Init?]).
std::string_view var_decl_name(const Node& var_decl) {
    if (var_decl.children.size() < 2) return {};
    const Node& name = *var_decl.children[1];
    if (name.kind != NodeKind::NameRef) return {};
    return name.text;
}

// Pull the initializer out of a VarDecl (children[2] when present).
const Node* var_decl_init(const Node& var_decl) {
    if (var_decl.children.size() < 3) return nullptr;
    return var_decl.children[2].get();
}

// Pull the name out of a ClassDecl ([NameRef, BaseSpec?, ClassBody]).
std::string_view class_decl_name(const Node& class_decl) {
    if (class_decl.children.empty()) return {};
    const Node& name = *class_decl.children[0];
    if (name.kind != NodeKind::NameRef) return {};
    return name.text;
}

// Collected target maps: variable templates by name (→ TemplateDecl),
// class templates that act as "::value-aliases" — their primary
// definition is `: bool_constant<EXPR>` or `: integral_constant<T, EXPR>`,
// and type aliases (`using name = ...;`) that map to a TemplateId so
// `alias::value` can re-target onto the underlying class template.
struct TargetMaps {
    std::unordered_map<std::string_view, const Node*> var_templates;
    std::unordered_map<std::string_view, const Node*> value_alias_classes;
    std::unordered_map<std::string_view, const Node*> type_aliases;
    // Optional SymbolTable handle used by the value-alias fold to
    // call `select_specialization`. Null disables the spec-picker
    // step — the fold then collapses through the primary template
    // directly, as the pre-spec-picker version of this pass did.
    const SymbolTable* st = nullptr;
};

// First pass — type_aliases only. The class-template classifier
// needs these to peel `: true_type` / `: false_type` bases, so we
// build the alias map up-front before deciding which class
// templates are value-aliases.
void collect_type_aliases(const Node& n, TargetMaps& out) {
    if (n.kind == NodeKind::UsingAliasDecl && n.children.size() >= 2) {
        const Node& name = *n.children[0];
        const Node* target = n.children[1].get();
        if (name.kind == NodeKind::NameRef
            && target
            && target->kind == NodeKind::TemplateId) {
            if (out.type_aliases.find(name.text) == out.type_aliases.end()) {
                out.type_aliases[name.text] = target;
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_type_aliases(*c, out);
    }
}

// Second pass — variable templates and value-alias class
// templates. Relies on `out.type_aliases` already being populated.
void collect_templates(const Node& n, TargetMaps& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (const Node* vd = var_decl_from_template(n)) {
            std::string_view nm = var_decl_name(*vd);
            if (!nm.empty()
                && out.var_templates.find(nm) == out.var_templates.end()) {
                out.var_templates[nm] = &n;
            }
        } else if (const Node* cd = class_decl_from_template(n)) {
            if (extract_value_expr(*cd, &out.type_aliases)) {
                std::string_view nm = class_decl_name(*cd);
                if (!nm.empty()
                    && out.value_alias_classes.find(nm)
                        == out.value_alias_classes.end()) {
                    out.value_alias_classes[nm] = &n;
                }
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_templates(*c, out);
    }
}

// Match a TemplateId's name against a map. Accepts both `NameRef` and
// `QualifiedName(..., NameRef)` heads — `std::is_class<…>` uses the
// qualified shape.
std::string_view template_id_name(const Node& tid) {
    if (tid.children.empty()) return {};
    const Node& head = *tid.children[0];
    if (head.kind == NodeKind::NameRef) return head.text;
    if (head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()->kind == NodeKind::NameRef) {
        return head.children.back()->text;
    }
    return {};
}

// Build a `name -> arg-node` mapping by zipping the TemplateDecl's
// TemplateParamList with the TemplateId's TemplateArgList. Mirrors
// `build_mapping` in instantiate.cpp but specialised for the inline-
// substitution case: no pack support, type-params only.
bool build_mapping(const Node& tdecl, const Node& tid, SubstitutionMap& out) {
    if (tdecl.children.size() < 2) return false;
    if (tid.children.size() < 2) return false;
    const Node& params = *tdecl.children[0];
    const Node& args = *tid.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;
    if (params.children.size() != args.children.size()) return false;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        const Node& p = *params.children[i];
        const Node* name_node = nullptr;
        if (p.kind == NodeKind::TemplateTypeParam) {
            if (!p.children.empty()) name_node = p.children[0].get();
        } else if (p.kind == NodeKind::TemplateNonTypeParam) {
            if (p.children.size() >= 2) name_node = p.children[1].get();
        }
        // Unnamed template parameter (`template<class>`) — nothing in
        // the body can reference it, so just skip without aborting.
        // build_mapping is for fold-time inlining; an unbound name
        // entry would be ignored by substitute either way.
        if (!name_node || name_node->kind != NodeKind::NameRef) continue;
        out[name_node->text] = args.children[i].get();
    }
    return true;
}

// Resolve a syntactic "head" into the TemplateId of a known value-
// alias class. Accepts the TemplateId directly, or a NameRef that
// `using` aliases onto one. Returns null when the head doesn't
// reach a recognised value-alias class.
const Node* resolve_value_alias_head(const Node* head, const TargetMaps& maps) {
    if (head && head->kind == NodeKind::NameRef) {
        auto it = maps.type_aliases.find(head->text);
        if (it != maps.type_aliases.end()) head = it->second;
    }
    if (!head
        || head->kind != NodeKind::TemplateId
        || head->children.size() < 2) {
        return nullptr;
    }
    std::string_view nm = template_id_name(*head);
    // `bool_constant<EXPR>` / `integral_constant<…, V>` short-
    // circuit — `inline_value_alias_expr` will treat the last arg
    // as the value directly without needing a class-decl lookup.
    if (nm == "bool_constant" || nm == "integral_constant") {
        return head;
    }
    if (maps.value_alias_classes.find(nm) == maps.value_alias_classes.end()) {
        return nullptr;
    }
    return head;
}

// Substitute the value-expr of a value-alias class against a
// TemplateId's args. Caller already resolved `head` via
// `resolve_value_alias_head`. Locations on the result are pinned to
// `loc_from` so diagnostics still point at the original site.
NodePtr inline_value_alias_expr(const Node& head, const Node& loc_from,
                                const TargetMaps& maps) {
    std::string_view nm = template_id_name(head);
    // Direct short-circuit — when the head IS `integral_constant<…,V>`
    // or `bool_constant<EXPR>`, the underlying class would just
    // re-extract the last arg. Skip the class-template lookup so the
    // fold succeeds without value_alias_classes carrying an entry for
    // the template alias itself.
    if ((nm == "bool_constant" || nm == "integral_constant")
        && head.children.size() >= 2) {
        const Node& args = *head.children[1];
        if (args.kind == NodeKind::TemplateArgList
            && !args.children.empty()
            && args.children.back()) {
            NodePtr copy = deep_copy(*args.children.back());
            copy->start_loc = loc_from.start_loc;
            copy->end_loc = loc_from.end_loc;
            return copy;
        }
    }
    auto it = maps.value_alias_classes.find(nm);
    if (it == maps.value_alias_classes.end()) return nullptr;
    const Node* primary_tdecl = it->second;
    // Default body source = the primary template. With a SymbolTable
    // in hand, try to find a more-specialised partial / explicit spec
    // first — this is what makes `is_const<const T>::value` evaluate
    // to `true` (spec wins) instead of `false` (primary's default).
    // Lifetime: `spec_match.mapping_storage` owns the NodePtrs that
    // `spec_mapping` borrows from, so we keep `spec_match` alive
    // through the `substitute` call below.
    const Node* body_tdecl = primary_tdecl;
    SpecMatch spec_match;
    bool used_spec = false;
    if (maps.st) {
        Declaration* primary =
            maps.st->primary_for_template_decl(primary_tdecl);
        if (primary && head.children.size() >= 2
            && head.children[1]
            && head.children[1]->kind == NodeKind::TemplateArgList) {
            std::vector<const Node*> requested;
            for (const auto& c : head.children[1]->children) {
                requested.push_back(c.get());
            }
            spec_match = select_specialization(*maps.st, *primary, requested);
            if (spec_match.spec && spec_match.spec->ast_node) {
                body_tdecl = spec_match.spec->ast_node;
                used_spec = true;
            }
        }
    }
    const Node* cd = class_decl_from_template(*body_tdecl);
    if (!cd) return nullptr;
    const Node* expr = extract_value_expr(*cd, &maps.type_aliases);
    if (!expr) return nullptr;
    SubstitutionMap mapping;
    if (used_spec) {
        // Spec already deduced its own parameter bindings — use those
        // directly. Pack mapping is ignored here: the value-alias
        // bodies we recognise (`bool_constant<…>` / `integral_constant<…,V>`)
        // never reference a parameter pack in the value expression.
        mapping = std::move(spec_match.spec_mapping);
    } else {
        if (!build_mapping(*primary_tdecl, head, mapping)) return nullptr;
    }
    SubstitutionResult sub = substitute(*expr, mapping);
    if (!sub.ok || !sub.tree) return nullptr;
    sub.tree->start_loc = loc_from.start_loc;
    sub.tree->end_loc = loc_from.end_loc;
    return std::move(sub.tree);
}

// Try to recognise `<head>::value` where head ends up being a
// TemplateId for a value-alias class. The head may itself be a
// TemplateId directly, or a NameRef that re-targets onto one via a
// `using` alias (e.g. `using two_t = integral_constant<int, 2>`).
// On match, returns the EXPR with template parameters substituted
// by the call args.
NodePtr try_inline_value_alias(
    const Node& qname,
    const TargetMaps& maps) {
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    const Node& leaf = *qname.children.back();
    if (leaf.kind != NodeKind::NameRef || leaf.text != "value") {
        return nullptr;
    }
    const Node* head =
        resolve_value_alias_head(
            qname.children[qname.children.size() - 2].get(), maps);
    if (!head) return nullptr;
    return inline_value_alias_expr(*head, qname, maps);
}

// `T()` where `T` is a value-alias class (or a `using` alias onto
// one) — value-initialised temporary of `integral_constant<…,V>` is
// observably `V` once the implicit `operator T() const` runs.
// Same substrate as `T::value`; we collapse the construct + convert
// chain directly so the tree-interp doesn't need to model
// constructor / conversion-operator dispatch on this pattern.
NodePtr try_inline_value_alias_default_ctor(
    const Node& call_expr,
    const TargetMaps& maps) {
    if (call_expr.kind != NodeKind::CallExpr
        || call_expr.children.size() < 2) {
        return nullptr;
    }
    // Empty arg list — only the default `T()` shape is safe. A
    // single-arg `T(x)` would be a copy/conversion construction
    // that we don't yet model.
    const Node& args = *call_expr.children[1];
    if (args.kind != NodeKind::ArgList || !args.children.empty()) {
        return nullptr;
    }
    const Node* head =
        resolve_value_alias_head(call_expr.children[0].get(), maps);
    if (!head) return nullptr;
    return inline_value_alias_expr(*head, call_expr, maps);
}

// Walk `n` and, for every TemplateId child whose name maps to a
// variable template, replace the child in-place with the var-template's
// initializer expression after substituting the template arguments.
// Additionally, after the substitution we re-walk the replacement — so
// chains like `is_class_v<T>` → `is_class<T>::value` → `__is_class(T)`
// collapse to the intrinsic in one fold pass.
void rewrite(Node& n, const TargetMaps& maps) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        // Re-attempt at this slot until no rule fires. Variable-
        // template inlining can produce a `QualifiedName(Cls<...>,
        // value)` shape that path (2) folds further; without the
        // loop the surrounding `continue` skipped the second
        // check, leaving `is_X_v<T>` expansions stuck at the
        // intermediate `::value` shape.
        bool changed = true;
        while (changed) {
            changed = false;
            Node* child = n.children[i].get();
            if (!child) break;
            // 1) Variable-template inline expansion.
            if (child->kind == NodeKind::TemplateId
                && child->children.size() >= 2) {
                std::string_view nm = template_id_name(*child);
                auto it = maps.var_templates.find(nm);
                if (it != maps.var_templates.end()) {
                    const Node* vd = var_decl_from_template(*it->second);
                    if (vd) {
                        const Node* init = var_decl_init(*vd);
                        if (init) {
                            SubstitutionMap mapping;
                            if (build_mapping(*it->second, *child, mapping)) {
                                SubstitutionResult sub = substitute(*init, mapping);
                                if (sub.ok && sub.tree) {
                                    sub.tree->start_loc = child->start_loc;
                                    sub.tree->end_loc = child->end_loc;
                                    n.children[i] = std::move(sub.tree);
                                    changed = true;
                                    continue;
                                }
                            }
                        }
                    }
                }
            }
            // 2) `Cls<args>::value` inlining for bool_constant-shaped
            // class templates, plus alias-peeling for `using
            // name = …<…>;`-headed accesses.
            if (child->kind == NodeKind::QualifiedName) {
                if (auto inlined = try_inline_value_alias(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    continue;
                }
            }
            // 3) `Cls<args>()` value-init temp on a value-alias class —
            // collapses to the same `value` expression as path (2).
            if (child->kind == NodeKind::CallExpr) {
                if (auto inlined =
                        try_inline_value_alias_default_ctor(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    continue;
                }
            }
        }
        if (n.children[i]) rewrite(*n.children[i], maps);
    }
}

}  // namespace

void fold_variable_templates(Node& root, const SymbolTable* st) {
    TargetMaps maps;
    maps.st = st;
    collect_type_aliases(root, maps);
    collect_templates(root, maps);
    if (maps.var_templates.empty() && maps.value_alias_classes.empty()) {
        return;
    }
    rewrite(root, maps);
}

}  // namespace semantics
