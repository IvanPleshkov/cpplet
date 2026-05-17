#include "semantics/fold_variable_templates.h"

#include "parser/ast.h"
#include "semantics/substitute.h"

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
// for `X<args>::value`. Returns null otherwise.
const Node* extract_value_expr(const Node& class_decl) {
    // Path A — inherits from `bool_constant<EXPR>` /
    // `integral_constant<T, V>`. Take the last template arg.
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::BaseSpec) continue;
        if (c->children.empty()) break;
        const Node& spec = *c->children[0];
        if (spec.kind != NodeKind::TemplateId
            || spec.children.size() < 2) break;
        const Node& head = *spec.children[0];
        std::string_view base_name;
        if (head.kind == NodeKind::NameRef) base_name = head.text;
        else if (head.kind == NodeKind::QualifiedName
                  && !head.children.empty()
                  && head.children.back()->kind == NodeKind::NameRef) {
            base_name = head.children.back()->text;
        }
        if (base_name != "bool_constant"
            && base_name != "integral_constant") break;
        const Node& args = *spec.children[1];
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
};

void collect(const Node& n, TargetMaps& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (const Node* vd = var_decl_from_template(n)) {
            std::string_view nm = var_decl_name(*vd);
            if (!nm.empty()
                && out.var_templates.find(nm) == out.var_templates.end()) {
                out.var_templates[nm] = &n;
            }
        } else if (const Node* cd = class_decl_from_template(n)) {
            if (extract_value_expr(*cd)) {
                std::string_view nm = class_decl_name(*cd);
                if (!nm.empty()
                    && out.value_alias_classes.find(nm)
                        == out.value_alias_classes.end()) {
                    out.value_alias_classes[nm] = &n;
                }
            }
        }
    } else if (n.kind == NodeKind::UsingAliasDecl
                && n.children.size() >= 2) {
        // Shape: [NameRef alias-name, target-type].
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
        if (c) collect(*c, out);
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
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        out[name_node->text] = args.children[i].get();
    }
    return true;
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
    const Node* head = qname.children[qname.children.size() - 2].get();
    // Peel through `using` type aliases pointing at TemplateIds. The
    // `using` is collected as `alias_name → TemplateId`; one hop
    // suffices for the `using two_t = integral_constant<int, 2>`
    // pattern std/type_traits uses.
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
    auto it = maps.value_alias_classes.find(nm);
    if (it == maps.value_alias_classes.end()) return nullptr;
    const Node* cd = class_decl_from_template(*it->second);
    if (!cd) return nullptr;
    const Node* expr = extract_value_expr(*cd);
    if (!expr) return nullptr;
    SubstitutionMap mapping;
    if (!build_mapping(*it->second, *head, mapping)) return nullptr;
    SubstitutionResult sub = substitute(*expr, mapping);
    if (!sub.ok || !sub.tree) return nullptr;
    sub.tree->start_loc = qname.start_loc;
    sub.tree->end_loc = qname.end_loc;
    return std::move(sub.tree);
}

// Walk `n` and, for every TemplateId child whose name maps to a
// variable template, replace the child in-place with the var-template's
// initializer expression after substituting the template arguments.
// Additionally, after the substitution we re-walk the replacement — so
// chains like `is_class_v<T>` → `is_class<T>::value` → `__is_class(T)`
// collapse to the intrinsic in one fold pass.
void rewrite(Node& n, const TargetMaps& maps) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        Node* child = n.children[i].get();
        if (!child) continue;
        // 1) Variable-template inline expansion.
        if (child->kind == NodeKind::TemplateId && child->children.size() >= 2) {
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
                                rewrite(*n.children[i], maps);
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
                rewrite(*n.children[i], maps);
                continue;
            }
        }
        rewrite(*child, maps);
    }
}

}  // namespace

void fold_variable_templates(Node& root) {
    TargetMaps maps;
    collect(root, maps);
    if (maps.var_templates.empty() && maps.value_alias_classes.empty()) {
        return;
    }
    rewrite(root, maps);
}

}  // namespace semantics
