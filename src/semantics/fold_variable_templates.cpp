#include "semantics/fold_variable_templates.h"

#include "semantics/ast_helpers.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/default_args.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <functional>
#include <limits>
#include <string_view>
#include <unordered_set>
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

// Find the UsingAliasDecl inside a TemplateDecl wrapping an alias
// template: `template<class T> using Name = TARGET;` parses as
// `TemplateDecl(params, UsingAliasDecl(NameRef Name, TARGET))`.
const Node* alias_decl_from_template(const Node& tdecl) {
    const Node* wrapped = template_wrapped_decl(tdecl);
    if (!wrapped) return nullptr;
    if (wrapped->kind == NodeKind::UsingAliasDecl) return wrapped;
    return nullptr;
}

// A class-body member qualifies for the `Cls<args>::name` value folds
// below only when it is a STATIC data member. Those folds REPLACE the
// qualified-name node with the member's initializer, which is the
// member's value only for a static member. A NON-static data member
// with a default member initializer (`template<class T> struct One {
// int x = 3; };`) matched the same walk, so every `One<int>::x`
// spelling — including the `d.One<int>::x` subobject designator that
// [expr.ref] gives an OBJECT operand — collapsed to `3` before the
// lowerer ever saw it, and the member access died as a Placeholder
// (#581). Returns the member's VarDecl, or null when the member is
// not a static data member.
//
// `static` may sit on any level of a nested DeclModifierList chain
// (`static inline constexpr T m = …;`), matching the same walk in
// `Lowerer::collect_static_data_members`.
const Node* static_data_member_decl(const Node& member) {
    const Node* probe = &member;
    bool has_static = false;
    while (probe && probe->kind == NodeKind::DeclModifierList
           && !probe->children.empty()) {
        for (const auto& kw : probe->children) {
            if (kw && kw->kind == NodeKind::TokenKw
                && kw->keyword_id == KeywordId::Static) {
                has_static = true;
            }
        }
        probe = probe->children.back().get();
    }
    if (!has_static || !probe || probe->kind != NodeKind::VarDecl) {
        return nullptr;
    }
    return probe;
}

// `select_specialization` returns a `Declaration*` whose `ast_node`
// points at the wrapped decl (ClassDecl / FuncDef) rather than the
// surrounding TemplateDecl — `make_specialization` is wired with
// `&wrapped` at scope-build time. The fold sites here want the
// ClassDecl directly, so peel through a TemplateDecl if that's what
// we were handed and otherwise pass the node through.
const Node* class_decl_from_spec_or_template(const Node& tdecl_or_class) {
    if (tdecl_or_class.kind == NodeKind::ClassDecl) return &tdecl_or_class;
    return class_decl_from_template(tdecl_or_class);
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
            // Static data members only — a non-static `value` with a
            // default member initializer names a subobject, not a
            // constant (#581).
            const Node* probe = static_data_member_decl(*member);
            if (!probe) continue;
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

// If `class_decl` has a `using type = X;` (or `typedef T type;`) member
// directly in its body, return X. Used by the `Cls<args>::type` fold
// path (sibling of `extract_value_expr`).
const Node* extract_type_alias_target(const Node& class_decl) {
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            const Node* probe = member.get();
            if (probe->kind == NodeKind::DeclModifierList
                && !probe->children.empty()) {
                probe = probe->children.back().get();
                if (!probe) continue;
            }
            if (probe->kind == NodeKind::UsingAliasDecl
                && probe->children.size() >= 2) {
                const Node& name = *probe->children[0];
                if (name.kind == NodeKind::NameRef && name.text == "type") {
                    return probe->children[1].get();
                }
            }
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

// Pad `requested` with primary template's default args so a partial
// spec that names every position still has a chance to match when
// the call site omits trailing default-bearing args. Example:
// `extent<int[3]>` calls into `extent<T, unsigned N = 0>` primary;
// the partial spec `extent<T[N], 0>` has 2 args, the requested has
// 1 — without padding `try_match_spec` rejects on arity and the
// primary's `value = 0` wins. CB-50.
void pad_requested_with_primary_defaults(
        std::vector<const Node*>& requested,
        const Node* primary_tdecl,
        std::vector<NodePtr>& storage);

// #2033 — true when an argument in a NON-TYPE parameter's position of
// `primary_tdecl` is not a VALUE yet: not a literal, and not something
// the pipeline's constant folder (`fold_template_arg`, the evaluator
// `select_specialization`'s own `reduce_arg_once` uses) turns into one
// — `__is_same(int, double)` before the intrinsic fold,
// `is_same_v<int, double>` before the var-template fold, `Tr<int>::value`
// before its inline. When NO specialisation matched such a request the
// answer is "undecided", not "the primary": a value pattern
// (`conditional<false, T, F>`) cannot match an unevaluated argument.
// The callers decline the slot instead; the fold loop revisits it once
// the argument is a value.
bool nttp_arg_not_yet_a_value(
        const Node& primary_tdecl,
        const std::vector<const Node*>& requested,
        const std::function<bool(const Node&)>& fold_pending) {
    if (primary_tdecl.kind != NodeKind::TemplateDecl
        || primary_tdecl.children.empty() || !primary_tdecl.children[0]
        || primary_tdecl.children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const Node& params = *primary_tdecl.children[0];
    if (params.children.empty()) return false;
    for (std::size_t i = 0; i < requested.size(); ++i) {
        const Node* a = requested[i];
        if (!a) continue;
        const std::size_t pi = std::min(i, params.children.size() - 1);
        const Node* p = params.children[pi].get();
        if (!p || p->kind != NodeKind::TemplateNonTypeParam) continue;
        if (i >= params.children.size() && !p->is_pack) continue;
        if (a->kind == NodeKind::PackExpansion) continue;
        if (semantics::is_template_arg_literal(*a)
            || a->kind == NodeKind::NullPtrLit) {
            continue;
        }
        if (semantics::fold_template_arg(*a)) continue;
        // Only an argument a LATER fold of this pipeline will turn into
        // a value (a var-template reference, an intrinsic call) is
        // "undecided". Anything else (a local constexpr name, a static
        // member the fold does not inline) never becomes a literal
        // here, and declining would only lose the answer the primary
        // gave before — keep that behaviour for it.
        if (!fold_pending(*a)) continue;
        return true;
    }
    return false;
}

void pad_requested_with_primary_defaults(
        std::vector<const Node*>& requested,
        const Node* primary_tdecl,
        std::vector<NodePtr>& storage) {
    if (!primary_tdecl
        || primary_tdecl->kind != NodeKind::TemplateDecl
        || primary_tdecl->children.empty()
        || !primary_tdecl->children[0]
        || primary_tdecl->children[0]->kind
               != NodeKind::TemplateParamList) {
        return;
    }
    const Node& tpl = *primary_tdecl->children[0];
    // #735: a default may name an EARLIER parameter (`bool Small =
    // (N < 10)`), so bind the parameters already covered by
    // `requested` and substitute them into each default before it is
    // matched — then fold, so `(30 < 10)` meets the specialisation's
    // `false` as a literal. The unnamed defaulted type parameter
    // (`class = void`) parses as a one-child TemplateTypeParam whose
    // only child is the default; it used to read as "no default" and
    // stop the padding, which is why every `void_t` detection trait
    // matched the primary.
    SubstitutionMap bound;
    std::size_t ti = 0;
    for (const auto& pp : tpl.children) {
        if (!pp) continue;
        if (pp->kind != NodeKind::TemplateTypeParam
            && pp->kind != NodeKind::TemplateNonTypeParam) {
            continue;
        }
        // [name, default] / [name] / [default] — the ONE shape rule.
        const Node* name = ast_helpers::template_param_name_node(*pp);
        const Node* def = ast_helpers::template_param_default(*pp);
        if (ti < requested.size()) {
            if (name && requested[ti]) bound[name->text] = requested[ti];
        } else {
            if (!def) break;
            const Node* value = def;
            if (!bound.empty()) {
                SubstitutionResult sub =
                    substitute(*def, bound, SubstitutionPackMap{});
                if (sub.ok && sub.tree) {
                    if (NodePtr folded = semantics::fold_template_arg(*sub.tree)) {
                        storage.push_back(std::move(folded));
                    } else {
                        storage.push_back(std::move(sub.tree));
                    }
                    value = storage.back().get();
                }
            } else if (NodePtr folded = semantics::fold_template_arg(*def)) {
                storage.push_back(std::move(folded));
                value = storage.back().get();
            }
            requested.push_back(value);
            if (name) bound[name->text] = value;
        }
        ++ti;
    }
}

// Read the direct base of `class_decl` and, when it's a TemplateId
// (optionally reached via a `using` alias on a bare-NameRef base),
// return the trailing name of the TemplateId's head. Empty when no
// such shape. Used by the value-alias classifier to recognise the
// indirect "inherits from another value-alias class template" shape
// — e.g. `uses_allocator<T, A> : __impl<T, A>` where `__impl` is
// itself a value-alias class template.
std::string_view class_decl_base_template_name(
    const Node& class_decl,
    const std::unordered_map<std::string_view, const Node*>& type_aliases) {
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::BaseSpec) continue;
        if (c->children.empty()) return {};
        const Node* base = c->children[0].get();
        if (base && base->kind == NodeKind::NameRef) {
            auto it = type_aliases.find(base->text);
            if (it != type_aliases.end()) base = it->second;
            else return {};
        }
        if (!base || base->kind != NodeKind::TemplateId
            || base->children.empty()) {
            return {};
        }
        const Node& head = *base->children[0];
        if (head.kind == NodeKind::NameRef) return head.text;
        if (head.kind == NodeKind::QualifiedName
            && !head.children.empty()
            && head.children.back()
            && head.children.back()->kind == NodeKind::NameRef) {
            return head.children.back()->text;
        }
        return {};
    }
    return {};
}

// Collected target maps: variable templates by name (→ TemplateDecl),
// class templates that act as "::value-aliases" — their primary
// definition is `: bool_constant<EXPR>` or `: integral_constant<T, EXPR>`,
// and type aliases (`using name = ...;`) that map to a TemplateId so
// `alias::value` can re-target onto the underlying class template.
struct TargetMaps {
    std::unordered_map<std::string_view, const Node*> var_templates;
    // Namespace-qualified spellings for the entries above, keyed by the
    // same bare name. `var_templates` is first-wins, so `a::V` and
    // `b::V` collide there and every use site folds to whichever
    // declaration the walk reached first (#377). A QUALIFIED use site
    // (`b::V<int>`) consults this list to pick its own declaration;
    // unqualified uses keep the historical bare-name behaviour.
    std::unordered_map<std::string_view,
                        std::vector<std::pair<std::string, const Node*>>>
        var_template_quals;
    std::unordered_map<std::string_view, const Node*> value_alias_classes;
    // Class templates with a `using type = X;` member — picked up by the
    // `Cls<args>::type` fold sibling to `value_alias_classes`.
    std::unordered_map<std::string_view, const Node*> type_alias_classes;
    // Alias templates: `template<class T> using Name = TARGET;` keyed by
    // `Name` to the wrapping TemplateDecl. `TemplateId<args>` use sites
    // get rewritten with TARGET-after-substitution.
    std::unordered_map<std::string_view, const Node*> alias_templates;
    // Subset of `alias_templates` whose primary template was declared
    // INSIDE a class body (`allocator_traits::rebind_alloc<U>` and
    // friends). Bare-name inlining of a class-member alias-template
    // would substitute its body without binding the OUTER class's
    // template parameters — the result references unbound names
    // (`typename Alloc::template rebind<U>::other` keeps `Alloc`
    // dangling) and the rewrite loop keeps re-walking the bogus tree.
    // The `try_inline_alias_template` path requires a
    // `Cls<X>::alias<U>` QualifiedName head for these aliases.
    std::unordered_set<std::string_view> class_member_alias_templates;
    std::unordered_map<std::string_view, const Node*> type_aliases;
    // All class templates by leaf name, regardless of value-alias /
    // type-alias classification. Used by the generic-member fold
    // (`Tmpl<args>::scalar_member` where `scalar_member` is a
    // `static constexpr` field with a literal initialiser) so traits
    // like `std::ratio<3, 4>::num` can collapse to `3` at fold time.
    std::unordered_map<std::string_view, const Node*> class_templates;
    // Nodes displaced by an in-place rewrite that one of the maps
    // above may still point at: `type_aliases` stores the target slot
    // of a `UsingAliasDecl`, and the alias fixpoint in `rewrite`
    // overwrites exactly that slot. Parking the old node here keeps
    // the map's pointer valid for the rest of the pass instead of
    // leaving it dangling (#377).
    mutable std::vector<NodePtr> retired;
    // Optional SymbolTable handle used by the value-alias fold to
    // call `select_specialization`. Null disables the spec-picker
    // step — the fold then collapses through the primary template
    // directly, as the pre-spec-picker version of this pass did.
    SymbolTable* st = nullptr;
};

// First pass — type_aliases only. The class-template classifier
// needs these to peel `: true_type` / `: false_type` bases, so we
// build the alias map up-front before deciding which class
// templates are value-aliases.
void collect_type_aliases(const Node& n, TargetMaps& out) {
    if (n.kind == NodeKind::UsingAliasDecl && n.children.size() >= 2) {
        const Node& name = *n.children[0];
        const Node* target = n.children[1].get();
        // Register aliases whose target is a TemplateId (canonical
        // class-template shape) OR a QualifiedName that points to a
        // member alias (`using Sum = ratio_add<A,B>::type;`). The
        // QualifiedName form's downstream consumer (`Sum::num`)
        // re-inlines the member alias before doing its own member
        // lookup. CB-44.
        if (name.kind == NodeKind::NameRef
            && target
            && (target->kind == NodeKind::TemplateId
                || target->kind == NodeKind::QualifiedName)) {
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
//
// `in_class_body` tracks whether the current walk position is inside
// a class body — used to mark alias-templates declared as class
// members so `try_inline_alias_template` can refuse bare-name
// inlining of them.
//
// `ns_prefix` is the enclosing namespace path (`"a::"`, `"x::b::"`,
// empty at global scope). It only feeds `var_template_quals`, the
// tie-break list a qualified use site consults when several
// namespaces declare the same variable-template name (#377).
void collect_templates(const Node& n, TargetMaps& out,
                        bool in_class_body = false,
                        const std::string& ns_prefix = std::string()) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (const Node* vd = var_decl_from_template(n)) {
            std::string_view nm = var_decl_name(*vd);
            if (!nm.empty()) {
                // First-wins per qualified spelling, mirroring the
                // bare-name map below: a later specialisation of the
                // same template declares the same qualified name and
                // must not displace the primary here (the fold picks
                // specs via `select_specialization`).
                auto& quals = out.var_template_quals[nm];
                std::string qual = ns_prefix + std::string(nm);
                bool seen = false;
                for (const auto& q : quals) {
                    if (q.first == qual) { seen = true; break; }
                }
                if (!seen) quals.emplace_back(std::move(qual), &n);
                if (out.var_templates.find(nm) == out.var_templates.end()) {
                    out.var_templates[nm] = &n;
                }
            }
        } else if (const Node* ad = alias_decl_from_template(n)) {
            // `template<class T> using Foo = …;` — the UsingAliasDecl's
            // first child is the NameRef. (Bare `using Foo = …;` already
            // sits in `collect_type_aliases` as a non-templated alias.)
            if (!ad->children.empty()
                && ad->children[0]->kind == NodeKind::NameRef) {
                std::string_view nm = ad->children[0]->text;
                if (!nm.empty()
                    && out.alias_templates.find(nm)
                        == out.alias_templates.end()) {
                    out.alias_templates[nm] = &n;
                    if (in_class_body) {
                        out.class_member_alias_templates.insert(nm);
                    }
                }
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
            if (extract_type_alias_target(*cd)) {
                std::string_view nm = class_decl_name(*cd);
                if (!nm.empty()
                    && out.type_alias_classes.find(nm)
                        == out.type_alias_classes.end()) {
                    out.type_alias_classes[nm] = &n;
                }
            }
            // Generic class-template registry. Drives the
            // `Tmpl<args>::static_constexpr_member` fold; only the
            // primary template is recorded so specialisations don't
            // overwrite the entry (the inline-folder picks specs via
            // `select_specialization` separately).
            std::string_view nm = class_decl_name(*cd);
            if (!nm.empty()
                && out.class_templates.find(nm)
                    == out.class_templates.end()) {
                out.class_templates[nm] = &n;
            }
        }
    }
    const bool descend_in_class =
        in_class_body || n.kind == NodeKind::ClassBody;
    std::string child_prefix = ns_prefix;
    if (n.kind == NodeKind::NamespaceDecl && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !n.children[0]->text.empty()) {
        child_prefix += std::string(n.children[0]->text) + "::";
    }
    for (const auto& c : n.children) {
        if (c) collect_templates(*c, out, descend_in_class, child_prefix);
    }
}

// Collect class templates whose direct base is itself a registered
// value-alias class template (transitively). Runs to fixpoint so a
// chain `A : B<…>; B : C<…>; C : bool_constant<…>;` registers all
// three. Walks the AST a second time per iteration; cheap because
// `value_alias_classes` is small relative to the AST.
void collect_indirect_value_aliases(const Node& n, TargetMaps& out,
                                     bool& changed) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (const Node* cd = class_decl_from_template(n)) {
            std::string_view nm = class_decl_name(*cd);
            if (!nm.empty()
                && out.value_alias_classes.find(nm)
                    == out.value_alias_classes.end()) {
                std::string_view base_name =
                    class_decl_base_template_name(*cd, out.type_aliases);
                if (!base_name.empty()
                    && (out.value_alias_classes.count(base_name)
                        || base_name == "bool_constant"
                        || base_name == "integral_constant")) {
                    out.value_alias_classes[nm] = &n;
                    changed = true;
                }
            }
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_indirect_value_aliases(*c, out, changed);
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

// #2033 — does `a` hold something a later fold of this pipeline turns
// into a value: a variable-template reference (`is_same_v<int,
// double>`, folded by this pass) or an intrinsic call (`__is_same(int,
// double)`, folded by `fold_intrinsics`)? Used by
// `nttp_arg_not_yet_a_value`.
bool arg_has_pending_fold(const Node& a, const TargetMaps& maps) {
    if (a.kind == NodeKind::TemplateId
        && maps.var_templates.count(template_id_name(a)) != 0) {
        return true;
    }
    if (a.kind == NodeKind::CallExpr && !a.children.empty()
        && a.children[0] && a.children[0]->kind == NodeKind::NameRef
        && a.children[0]->text.size() > 2
        && a.children[0]->text[0] == '_' && a.children[0]->text[1] == '_') {
        return true;
    }
    for (const auto& c : a.children) {
        if (c && arg_has_pending_fold(*c, maps)) return true;
    }
    return false;
}

// Spell a TemplateId's head when it is written qualified
// (`b::V<int>` → `"b::V"`). Returns an empty string for a bare
// NameRef head or for any head component that isn't a plain NameRef
// (a nested TemplateId head like `Cls<X>::alias` has no meaningful
// namespace spelling for the var-template picker).
std::string qualified_head_spelling(const Node& tid) {
    if (tid.children.empty() || !tid.children[0]) return {};
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.empty()) {
        return {};
    }
    std::string out;
    for (const auto& c : head.children) {
        if (!c || c->kind != NodeKind::NameRef || c->text.empty()) return {};
        if (!out.empty()) out += "::";
        out += std::string(c->text);
    }
    return out;
}

// Pick the variable template a use site actually names. A qualified
// spelling (`b::V`) beats the first-wins bare-name map when it names
// a collected declaration: the use site's own namespace path is tried
// first and then peeled outwards, so `b::V` inside `namespace x`
// finds `x::b::V` before the global `b::V`. An unqualified use, or a
// spelling nothing matches, keeps the historical bare-name entry
// (#377).
const Node* pick_var_template(const Node& tid, std::string_view nm,
                               const TargetMaps& maps,
                               const std::string& use_ns) {
    auto it = maps.var_templates.find(nm);
    const Node* fallback = it == maps.var_templates.end() ? nullptr
                                                          : it->second;
    const std::string spelled = qualified_head_spelling(tid);
    if (spelled.empty() || !fallback) return fallback;
    auto qit = maps.var_template_quals.find(nm);
    if (qit == maps.var_template_quals.end()) return fallback;
    // Enclosing scopes, innermost first: "x::y::", "x::", "".
    std::string scope = use_ns;
    for (;;) {
        const std::string want = scope + spelled;
        for (const auto& q : qit->second) {
            if (q.first == want) return q.second;
        }
        if (scope.empty()) break;
        // Drop the innermost component (`"x::y::"` → `"x::"`).
        const std::size_t cut = scope.rfind("::", scope.size() - 3);
        scope = cut == std::string::npos ? std::string()
                                          : scope.substr(0, cut + 2);
    }
    return fallback;
}

bool any_dependent_name_ref(const Node& n);  // defined below
bool has_unpinned_decltype_call(const Node& n);  // defined below

// Build a `name -> arg-node` mapping by zipping the TemplateDecl's
// TemplateParamList with the TemplateId's TemplateArgList. Mirrors
// `build_mapping` in instantiate.cpp but specialised for the inline-
// substitution case: no pack support, type-params only.
//
// #1341 — a DEPENDENT default (`template<class T, class U = T>`) must be
// substituted with the bindings built for the EARLIER parameters before it
// is bound ([temp.param]/15), exactly as instantiate.cpp's `build_mapping`
// does on the request path. Binding the default AS WRITTEN put the alias's
// own parameter name into the substituted body — `first_t<char>` inlined to
// `pick_first<char, T>::type` with `T` unbound, so the enclosing
// `Counter<first_t<char>>` stayed dependent, was never requested, and the
// call lowered to `Placeholder "call target unresolved"`. A non-dependent
// default (`= int`) is its own substitution, which is why only the
// dependent form was ever wrong.
//
// The substituted tree is NEW and the map holds non-owning `const Node*`,
// so the caller supplies the home: `out_owned` must outlive the
// `substitute(body, out)` call it feeds. A caller that passes none keeps
// the as-written binding (correct whenever no default is dependent).
bool build_mapping(const Node& tdecl, const Node& tid, SubstitutionMap& out,
                    SubstitutionPackMap* out_packs = nullptr,
                    std::vector<NodePtr>* out_owned = nullptr) {
    if (tdecl.children.size() < 2) return false;
    if (tid.children.size() < 2) return false;
    const Node& params = *tdecl.children[0];
    const Node& args = *tid.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;
    // A trailing template parameter pack (`template<class T, class...
    // Args>`) absorbs any tail args; the fold path only inlines the
    // head fixed-position params, the substituted body never
    // references the pack name in fold-eligible value expressions
    // (the predicate `any_dependent_name_ref` keeps body expressions
    // that read pack names off the fold list). Count fixed (non-pack)
    // params so an arg-count overshoot on a pack-tailed template is
    // accepted, while an overshoot on a non-variadic template still
    // fails. CB-204 (P1/tree-interp-placeholder: variable templates
    // with a parameter pack don't fold for the single-fixed-arg case
    // like `std::is_constructible_v<T>`).
    std::size_t fixed_params = params.children.size();
    bool has_pack = false;
    const Node* pack_param = nullptr;
    if (fixed_params > 0
        && params.children.back()
        && params.children.back()->is_pack) {
        has_pack = true;
        pack_param = params.children.back().get();
        --fixed_params;
    }
    // Allow fewer args than params iff each missing trailing param
    // carries a default. Per [temp.param]/14: a template parameter
    // with a default can be left off at use sites, in which case the
    // default supplies the value. Used by traits like
    // `template<class T, unsigned N = 0> struct extent` so the
    // single-arg form `extent<int>` resolves with `N` bound to `0`.
    if (!has_pack && args.children.size() > params.children.size()) {
        return false;
    }
    for (std::size_t i = 0; i < fixed_params; ++i) {
        const Node& p = *params.children[i];
        const Node* name_node = nullptr;
        const Node* default_node = nullptr;
        if (p.kind == NodeKind::TemplateTypeParam
            || p.kind == NodeKind::TemplateNonTypeParam) {
            name_node = ast_helpers::template_param_name_node(p);
            default_node = ast_helpers::template_param_default(p);
        }
        // Unnamed template parameter (`template<class>`) — nothing in
        // the body can reference it, so just skip without aborting.
        // build_mapping is for fold-time inlining; an unbound name
        // entry would be ignored by substitute either way.
        if (!name_node || name_node->kind != NodeKind::NameRef) continue;
        if (i < args.children.size()) {
            out[name_node->text] = args.children[i].get();
        } else {
            if (!default_node) return false;
            // #1341 — the default may name an EARLIER parameter of the
            // same list; `out` already holds those bindings (the loop
            // runs in declaration order), so one `substitute` turns
            // `U = T` into `U = char`. Only a dependent default needs
            // it, and a substitution that fails leaves the as-written
            // node — the behaviour every caller had before.
            //
            // #1375 — the substitution itself is the shared core
            // (`fill_default_arg`, semantics/default_args.h), the same
            // one instantiate.cpp's request-time `build_mapping` runs.
            // What stays here is this path's OWN policy: only a
            // dependent default is filled (a non-dependent one is its
            // own substitution), the home is the caller's
            // `owned_defaults`, and a substitution that fails leaves
            // the as-written node.
            const Node* bound = default_node;
            if (out_owned && any_dependent_name_ref(*default_node)) {
                if (NodePtr filled = fill_default_arg(*default_node, out,
                                                      nullptr,
                                                      *default_node)) {
                    out_owned->push_back(std::move(filled));
                    bound = out_owned->back().get();
                }
            }
            out[name_node->text] = bound;
        }
    }
    // Pack mapping: collect any tail args (positions [fixed_params,
    // args.size())) into the pack's name slot. The mapping carries
    // pointers into `args` (no copy), matching the convention used
    // by the rest of substitute. Empty pack (zero tail args) is the
    // common case for traits like `is_constructible_v<T>` instantiated
    // with the single fixed param. CB-204.
    if (has_pack && out_packs && pack_param) {
        const Node* pack_name_node = nullptr;
        if (pack_param->kind == NodeKind::TemplateTypeParam
            && !pack_param->children.empty()) {
            pack_name_node = pack_param->children[0].get();
        } else if (pack_param->kind == NodeKind::TemplateNonTypeParam
                    && pack_param->children.size() >= 2) {
            pack_name_node = pack_param->children[1].get();
        }
        if (pack_name_node && pack_name_node->kind == NodeKind::NameRef) {
            std::vector<const Node*>& pack_slot =
                (*out_packs)[pack_name_node->text];
            for (std::size_t k = fixed_params; k < args.children.size(); ++k) {
                if (args.children[k]) pack_slot.push_back(args.children[k].get());
            }
        }
    }
    // w11-r2 — the inlined body sees each non-type parameter typed as
    // declared ([temp.arg.nontype]/2); only a caller that owns storage.
    if (out_owned) stamp_nttp_arguments({&params}, out, *out_owned, out_packs);
    return true;
}

// #1624 — what a NameRef HEAD of `head::member` denotes, as the target
// of the alias it names. `type_aliases` is keyed by SPELLING over the
// whole TU and the FIRST alias of a name wins, so with `struct V1 {
// using t = R<3, 3>; }; struct V2 { using t = R<3, 40>; };` the fold
// read `V2::t::b` through V1's `t` (3, not 40). The ENTITY decides
// first: the head's own pin, then the head looked up in the scope its
// pinned QUALIFIER introduces (`V2` in `V2::t::b`); the by-name map
// answers only a head that nothing bound.
const Node* alias_head_target(const Node* head, const Node* qualifier,
                              const TargetMaps& maps) {
    if (!head || head->kind != NodeKind::NameRef) return head;
    auto target_of = [](const Declaration* d) -> const Node* {
        if (!d || !d->ast_node || d->is_template) return nullptr;
        const Node& ad = *d->ast_node;
        if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
            return ad.children[1].get();
        }
        if (ad.kind == NodeKind::TypedefDecl && ad.children.size() >= 2) {
            return ad.children[0].get();
        }
        return nullptr;
    };
    if (head->resolved_decl) {
        if (const Node* t = target_of(head->resolved_decl)) return t;
        return head;  // bound to a non-alias entity: no alias to peel
    }
    if (qualifier && qualifier->kind == NodeKind::NameRef
        && qualifier->resolved_decl
        && qualifier->resolved_decl->introduced_scope) {
        const Scope* sc = qualifier->resolved_decl->introduced_scope;
        if (qualifier->resolved_decl->kind == DeclKind::Type
            && sc->kind != ScopeKind::Class) {
            for (const Scope* c : sc->children) {
                if (c && c->kind == ScopeKind::Class) { sc = c; break; }
            }
        }
        if (const auto* hit = sc->find_direct(head->text)) {
            for (const Declaration* d : *hit) {
                if (const Node* t = target_of(d)) return t;
            }
            if (!hit->empty()) return head;
        }
    }
    auto it = maps.type_aliases.find(head->text);
    return it != maps.type_aliases.end() ? it->second : head;
}

// Resolve a syntactic "head" into the TemplateId of a known value-
// alias class. Accepts the TemplateId directly, or a NameRef that
// `using` aliases onto one. Returns null when the head doesn't
// reach a recognised value-alias class.
const Node* resolve_value_alias_head(const Node* head, const TargetMaps& maps,
                                     const Node* qualifier = nullptr) {
    head = alias_head_target(head, qualifier, maps);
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
bool any_dependent_name_ref(const Node& n);  // defined below

// True when `n` holds a pack expansion that still references a
// dependent template parameter — i.e. a pack whose ELEMENT COUNT is
// not yet known. Distinct from `any_dependent_name_ref`, which only
// reports that some name is unresolved: a lone dependent `T` can be
// substituted one-for-one, an unexpanded `Ts...` cannot.
bool any_dependent_pack_expansion(const Node& n) {
    if (n.kind == NodeKind::PackExpansion && any_dependent_name_ref(n)) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && any_dependent_pack_expansion(*c)) return true;
    }
    return false;
}

// #2028 / #2029 / #2030 — the two `Cls<args>::member` folds below
// (`inline_value_alias_expr`, `try_inline_class_member`) LIFT a static
// data member's initializer out of its class and inline it at the use
// site. Names in that initializer are looked up in the CLASS's scope
// ([basic.scope.class], [class.static.data]/4): a sibling static
// (`value = a ? 41 : 0`), a member alias (`__is_same(a, d)` with
// `using a = T;`), a member alias as a nested-name-specifier
// (`b::count` with `using b = C<T, Ts...>;`). Substitution replaces
// only the template PARAMETERS, so a lifted sibling name used to reach
// the use site bare and was looked up THERE — "ambiguous or unresolved
// name: a (no decl)". The ONE rewrite below gives every such name the
// meaning it had in the class: a member ALIAS becomes its target
// substituted under the same mapping (recursively, so `using c = a;`
// chains resolve), any other member (static data member, enumerator,
// member function, nested type) becomes `Head::name` — which the fold
// loop then folds again through the same paths. It supersedes CB-43's
// by-text alias rewrite in `try_inline_class_member`, which also
// rewrote qualified-name LEAVES (`X::type`) and member-access names
// that merely shared an alias's spelling.
struct ClassScopeNames {
    struct Alias { const Node* target; int ordinal; };
    struct Member { int ordinal; };
    std::unordered_map<std::string_view, Alias> aliases;
    std::unordered_map<std::string_view, Member> members;
};

// Only the members declared BEFORE the member whose initializer is
// `stop_init`: a static data member's initializer is not a
// complete-class context ([class.mem]/7), so a later sibling is not
// visible there (`value = a; static const bool a = …;` is ill-formed —
// it must not start folding to the later member). Each name records its
// declaration ORDINAL, so an alias's own target sees only the members
// declared before THAT alias (`using c = a;` — see
// `requalify_class_scope_names`).
ClassScopeNames class_scope_names(const Node& cd, const Node* stop_init) {
    ClassScopeNames out;
    int ordinal = 0;
    for (const auto& c : cd.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            ++ordinal;
            if (const Node* sd = static_data_member_decl(*member)) {
                if (sd->children.size() >= 3
                    && sd->children[2].get() == stop_init) {
                    return out;
                }
            }
            const Node* m = member.get();
            while (m && m->kind == NodeKind::DeclModifierList
                   && !m->children.empty()) {
                m = m->children.back().get();
            }
            if (!m) continue;
            auto name_at = [&](std::size_t i) -> const Node* {
                return m->children.size() > i && m->children[i]
                       && m->children[i]->kind == NodeKind::NameRef
                    ? m->children[i].get() : nullptr;
            };
            auto add_member = [&](std::string_view nm) {
                out.members.emplace(nm, ClassScopeNames::Member{ordinal});
            };
            switch (m->kind) {
            case NodeKind::UsingAliasDecl:
                if (const Node* nm = name_at(0)) {
                    if (m->children.size() >= 2 && m->children[1]) {
                        out.aliases.emplace(
                            nm->text, ClassScopeNames::Alias{
                                          m->children[1].get(), ordinal});
                    }
                }
                break;
            case NodeKind::TypedefDecl:
                if (const Node* nm = name_at(1)) {
                    if (m->children[0]) {
                        out.aliases.emplace(
                            nm->text, ClassScopeNames::Alias{
                                          m->children[0].get(), ordinal});
                    }
                }
                break;
            case NodeKind::VarDecl:
                if (const Node* nm = name_at(1)) add_member(nm->text);
                break;
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
                if (const Node* nm = name_at(1)) add_member(nm->text);
                break;
            case NodeKind::ClassDecl:
                if (const Node* nm = name_at(0)) add_member(nm->text);
                break;
            case NodeKind::EnumDecl: {
                const bool scoped = m->keyword_id == KeywordId::Class;
                for (const auto& e : m->children) {
                    if (!e) continue;
                    if (e->kind == NodeKind::NameRef) {
                        add_member(e->text);
                    } else if (!scoped && e->kind == NodeKind::Enumerator
                               && !e->children.empty() && e->children[0]
                               && e->children[0]->kind == NodeKind::NameRef) {
                        add_member(e->children[0]->text);
                    }
                }
                break;
            }
            default:
                break;
            }
        }
    }
    return out;
}

// The LEXICAL scope a name in the lifted initializer is judged in
// (w88 round 2). A name the initializer itself declares — a
// requires-expression parameter, a lambda parameter / capture /
// template parameter, a local, a structured binding, a range-for
// variable, a nested class's member — HIDES the class member of the
// same spelling from its point of declaration to the end of its scope
// ([basic.scope.block], [basic.lookup.unqual]). This is decided from
// the DECLARATIONS in the tree, never from `resolved_decl` alone: a
// name declared with a DEPENDENT type (`requires(T a) { a.f(); }`)
// carries no `resolved_decl`, and reading its absence as "the class
// member" rewrote `a` to the int sibling `R<H>::a`, silently folding a
// satisfied requirement to false. `resolved_decl` stays a second
// witness only (a name the resolver bound to a non-class entity).
using ShadowSet = std::vector<std::string_view>;

bool shadowed(const ShadowSet& s, std::string_view nm) {
    for (std::string_view x : s) if (x == nm) return true;
    return false;
}

// Kinds whose declarations do not outlive the node: a copy of the
// shadow set is taken on entry.
bool opens_scope(const Node& n) {
    switch (n.kind) {
    case NodeKind::LambdaExpr: case NodeKind::RequiresExpr:
    case NodeKind::Block: case NodeKind::ForStmt:
    case NodeKind::RangeForStmt: case NodeKind::TemplateForStmt:
    case NodeKind::IfStmt: case NodeKind::WhileStmt:
    case NodeKind::DoStmt: case NodeKind::SwitchStmt:
    case NodeKind::CatchClause: case NodeKind::TryStmt:
    case NodeKind::FuncDef: case NodeKind::FuncDecl:
    case NodeKind::CtorDef: case NodeKind::CtorDecl:
    case NodeKind::DtorDef: case NodeKind::TemplateDecl:
    case NodeKind::ClassBody:
        return true;
    default:
        return false;
    }
}

// Is child `i` of `n` a NameRef that DECLARES a name (it is not looked
// up) — and, when `declares` is set, does it enter the current scope?
bool declarator_slot(const Node& n, std::size_t i, bool& declares) {
    declares = true;
    switch (n.kind) {
    case NodeKind::VarDecl: case NodeKind::ParamDecl:
    case NodeKind::FieldDecl: case NodeKind::BitFieldDecl:
    case NodeKind::TypedefDecl: case NodeKind::TemplateNonTypeParam:
        return i == 1;
    case NodeKind::FuncDef: case NodeKind::FuncDecl:
        return i == 1;
    case NodeKind::UsingAliasDecl: case NodeKind::ClassDecl:
    case NodeKind::TemplateTypeParam: case NodeKind::Enumerator:
    case NodeKind::CtorDef: case NodeKind::CtorDecl:
    case NodeKind::DtorDef: case NodeKind::DtorDecl:
        return i == 0;
    case NodeKind::EnumDecl:
        return i == 0;   // the enum's own name
    case NodeKind::MemInit: case NodeKind::DesignatedInit:
    case NodeKind::LabelStmt: case NodeKind::GotoStmt:
        declares = false;   // a member / label name, not an outer lookup
        return i == 0;
    default:
        declares = false;
        return false;
    }
}

void add_binding_names(const Node& slot, ShadowSet& shadow) {
    if (slot.kind == NodeKind::NameRef) { shadow.push_back(slot.text); return; }
    for (const auto& b : slot.children)   // a structured binding's names
        if (b && b->kind == NodeKind::NameRef) shadow.push_back(b->text);
}

// Rewrites the CHILDREN of `n` (the caller wraps a lone tree in a
// holder node so the root slot can be replaced too). `limit` is the
// declaration ordinal below which a class member is visible: the
// initializer sees every member before it, an ALIAS's target only the
// members before that alias — so a chain always descends and ends
// without a depth bound, and a later or cyclic alias name is not a
// class member here at all.
void requalify_class_scope_names(Node& n, const ClassScopeNames& names,
                                 const Node& head,
                                 const SubstitutionMap& mapping,
                                 const SubstitutionPackMap& pack_map,
                                 int limit, ShadowSet& shadow) {
    // A nested class: every member name hides the outer one inside it.
    if (n.kind == NodeKind::ClassBody) {
        for (const auto& m : n.children) {
            if (!m) continue;
            const Node* d = m.get();
            while (d && d->kind == NodeKind::DeclModifierList
                   && !d->children.empty()) d = d->children.back().get();
            if (!d) continue;
            for (std::size_t k = 0; k < d->children.size(); ++k) {
                bool decl = false;
                const Node* c = d->children[k].get();
                if (c && c->kind == NodeKind::NameRef
                    && declarator_slot(*d, k, decl) && decl) {
                    shadow.push_back(c->text);
                }
                if (c && c->kind == NodeKind::Enumerator && !c->children.empty()
                    && c->children[0] && d->keyword_id != KeywordId::Class) {
                    shadow.push_back(c->children[0]->text);
                }
            }
        }
    }
    // Names whose scope starts only AFTER a later child: a range-for
    // variable (after the range), a structured binding / an init-capture
    // (after the initializer).
    ShadowSet deferred;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        NodePtr& slot = n.children[i];
        if (!slot) continue;
        if ((n.kind == NodeKind::RangeForStmt
             || n.kind == NodeKind::TemplateForStmt) && i == 3) {
            shadow.insert(shadow.end(), deferred.begin(), deferred.end());
            deferred.clear();
        }
        if ((n.kind == NodeKind::RangeForStmt
             || n.kind == NodeKind::TemplateForStmt
             || n.kind == NodeKind::StructuredBindingDecl) && i == 1) {
            add_binding_names(*slot, deferred);
            continue;
        }
        if (n.kind == NodeKind::Capture && i == 0) {
            if (slot->kind == NodeKind::NameRef) deferred.push_back(slot->text);
            continue;
        }
        bool declares = false;
        if (slot->kind == NodeKind::NameRef && declarator_slot(n, i, declares)) {
            if (declares) shadow.push_back(slot->text);
            continue;
        }
        // Positions where a NameRef is not looked up in the enclosing
        // scope: a qualified name's later components, a member-access
        // member, a template-id's head (a member template stays as
        // written).
        const bool not_a_lookup =
            (n.kind == NodeKind::QualifiedName && i > 0)
            || (n.kind == NodeKind::MemberAccess && i == 1)
            || (n.kind == NodeKind::TemplateId && i == 0);
        if (slot->kind == NodeKind::NameRef && !not_a_lookup
            && !shadowed(shadow, slot->text)) {
            // Second witness: a name the resolver bound to a non-class
            // entity is not the class member it spells.
            const Declaration* rd = slot->resolved_decl;
            const bool bound_elsewhere =
                rd && rd->owning_scope
                && rd->owning_scope->kind != ScopeKind::Class;
            if (!bound_elsewhere) {
                auto ait = names.aliases.find(slot->text);
                if (ait != names.aliases.end()
                    && ait->second.ordinal < limit) {
                    SubstitutionResult sa =
                        substitute(*ait->second.target, mapping, pack_map);
                    if (sa.ok && sa.tree) {
                        // The target may itself name EARLIER members
                        // (`using c = a;`, `using b = C<a>;`), judged
                        // in the class scope — no initializer-local
                        // name is visible there.
                        auto holder = std::make_unique<Node>();
                        holder->children.push_back(std::move(sa.tree));
                        ShadowSet none;
                        requalify_class_scope_names(
                            *holder, names, head, mapping, pack_map,
                            ait->second.ordinal, none);
                        NodePtr rep = std::move(holder->children[0]);
                        rep->start_loc = slot->start_loc;
                        rep->end_loc = slot->end_loc;
                        slot = std::move(rep);
                    }
                    continue;
                }
                auto mit = names.members.find(slot->text);
                // (A member function too: in a class TEMPLATE the
                // initializer is instantiated with the class, when the
                // function is defined — `f() + 12` is a constant.)
                if (mit != names.members.end()
                    && mit->second.ordinal < limit) {
                    auto qn = std::make_unique<Node>();
                    qn->kind = NodeKind::QualifiedName;
                    qn->start_loc = slot->start_loc;
                    qn->end_loc = slot->end_loc;
                    qn->children.push_back(deep_copy(head));
                    auto leaf = std::make_unique<Node>();
                    leaf->kind = NodeKind::NameRef;
                    leaf->text = slot->text;
                    leaf->start_loc = slot->start_loc;
                    leaf->end_loc = slot->end_loc;
                    qn->children.push_back(std::move(leaf));
                    slot = std::move(qn);
                    continue;
                }
            }
        }
        // A scoped enumeration's enumerators stay inside it; its NAME
        // (and an unscoped one's enumerators) enter the current scope.
        const bool scoped_enumerator =
            n.kind == NodeKind::EnumDecl && n.keyword_id == KeywordId::Class
            && slot->kind == NodeKind::Enumerator;
        if (opens_scope(*slot) || scoped_enumerator) {
            ShadowSet inner = shadow;
            requalify_class_scope_names(*slot, names, head, mapping, pack_map,
                                        limit, inner);
        } else {
            requalify_class_scope_names(*slot, names, head, mapping, pack_map,
                                        limit, shadow);
        }
    }
    shadow.insert(shadow.end(), deferred.begin(), deferred.end());
}

// Applies the rewrite to a lifted initializer `tree` of class `cd`.
NodePtr requalify_lifted_initializer(NodePtr tree, const Node& cd,
                                     const Node* init, const Node& head,
                                     const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_map) {
    const ClassScopeNames names = class_scope_names(cd, init);
    if (names.aliases.empty() && names.members.empty()) return tree;
    auto holder = std::make_unique<Node>();
    holder->children.push_back(std::move(tree));
    ShadowSet shadow;
    requalify_class_scope_names(*holder, names, head, mapping, pack_map,
                                std::numeric_limits<int>::max(), shadow);
    return std::move(holder->children[0]);
}

// True when `expr` is the initializer of one of `cd`'s own static data
// members (and not, e.g., the last argument of a `: bool_constant<EXPR>`
// base, whose names are NOT looked up in the class's scope).
bool is_member_initializer_of(const Node& cd, const Node* expr) {
    for (const auto& c : cd.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            const Node* probe = static_data_member_decl(*member);
            if (probe && probe->children.size() >= 3
                && probe->children[2].get() == expr) {
                return true;
            }
        }
    }
    return false;
}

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
            // w11-r2 — `integral_constant<T, v>::value` is a `T`
            // ([temp.arg.nontype]/2 converts `v` to the parameter type
            // `T`): `integral_constant<long, 2147483647>::value + 1`
            // must not wrap as an `int`.
            if (nm == "integral_constant" && args.children.size() == 2
                && args.children[0]) {
                stamp_literal_as_type(*copy, *args.children[0]);
            }
            copy->start_loc = loc_from.start_loc;
            copy->end_loc = loc_from.end_loc;
            return copy;
        }
    }
    auto it = maps.value_alias_classes.find(nm);
    if (it == maps.value_alias_classes.end()) return nullptr;
    const Node* primary_tdecl = it->second;
    // An UNEXPANDED dependent pack in the request defers the fold
    // unconditionally — a stronger bail than the spec check below,
    // and independent of it. `build_mapping` binds the pack parameter
    // to the request's arg list verbatim, so a single
    // `PackExpansion(Ts)` node reads as a one-element pack: the body's
    // `sizeof...(Ts)` substitutes to 1 and any arity-driven partial
    // spec picks the wrong arm. Because this rewrites the PRIMARY
    // template's own body in place, every later instantiation
    // inherits the wrong constant. Wait for the enclosing template's
    // substitution to expand the pack. (#223 / CB-236.)
    if (head.children.size() >= 2 && head.children[1]
        && any_dependent_pack_expansion(*head.children[1])) {
        return nullptr;
    }
    // Defer the fold ONLY when the trait has explicit / partial
    // specs AND any requested arg is still dependent. Folding to
    // the primary's body in that state would lock in
    // `Trait<T>::value = primary_default` before the outer
    // template's substitution swaps T for a concrete type that
    // might match a spec. Traits with no specs (e.g. pure
    // intrinsic-folded ones) can fold against the primary
    // unconditionally — that's the path concept bodies like
    // `signed_integral<T>` rely on. CB-execution-policies.
    if (maps.st && head.children.size() >= 2 && head.children[1]
        && (any_dependent_name_ref(*head.children[1])
            || has_unpinned_decltype_call(*head.children[1]))) {
        Declaration* primary =
            maps.st->primary_for_template_decl(primary_tdecl);
        if (primary
            && !maps.st->specializations_of(primary).empty()) {
            return nullptr;
        }
    }
    // Lifetime: `spec_match.mapping_storage` owns the NodePtrs that
    // `spec_mapping` borrows from, so we keep `spec_match` alive
    // through the `substitute` call below.
    const Node* body_tdecl = primary_tdecl;
    SpecMatch spec_match;
    std::vector<NodePtr> pad_storage;   // #735: owns substituted defaults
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
            pad_requested_with_primary_defaults(requested, primary_tdecl, pad_storage);
            spec_match = select_specialization(*maps.st, *primary, requested);
            if (spec_match.spec && spec_match.spec->ast_node) {
                body_tdecl = spec_match.spec->ast_node;
                used_spec = true;
            } else if (!maps.st->specializations_of(primary).empty()
                       && nttp_arg_not_yet_a_value(
                              *primary_tdecl, requested,
                              [&](const Node& x) {
                                  return arg_has_pending_fold(x, maps);
                              })) {
                return nullptr;   // #2033 — undecided, not the primary
            }
        }
    }
    const Node* cd = class_decl_from_spec_or_template(*body_tdecl);
    if (!cd) return nullptr;
    const Node* expr = extract_value_expr(*cd, &maps.type_aliases);
    // Fallback for the indirection chain `: AnotherValueAliasClass<...>`
    // — used by traits like `uses_allocator<T, A>` whose body is
    // `: __impl<T, A>` where `__impl` is itself a value-alias class
    // template. Synthesize `<base>::value` as the value expression so
    // the trait-fold's `rewrite` loop can re-fold one more hop.
    NodePtr synth_expr;
    if (!expr) {
        for (const auto& c : cd->children) {
            if (!c || c->kind != NodeKind::BaseSpec) continue;
            if (c->children.empty()) break;
            const Node* base = c->children[0].get();
            if (!base) break;
            // Peel a bare-NameRef base through `using` aliases —
            // mirrors `extract_value_expr` Path A. Important so e.g.
            // `: my_alias` (where `my_alias` resolves to a TemplateId
            // of a value-alias class) lands on the same path.
            if (base->kind == NodeKind::NameRef) {
                auto it_a = maps.type_aliases.find(base->text);
                if (it_a != maps.type_aliases.end()) {
                    base = it_a->second;
                } else {
                    break;
                }
            }
            if (!base || base->kind != NodeKind::TemplateId) break;
            std::string_view base_name = template_id_name(*base);
            if (base_name.empty()) break;
            // Only fall back when the base is registered as a
            // value-alias class — otherwise we'd produce a
            // QualifiedName the downstream fold can't reduce.
            // `bool_constant` / `integral_constant` aren't in the
            // map (they're handled by the path-A short-circuit
            // above) but they don't reach this fallback because
            // `extract_value_expr` already returned non-null.
            if (!maps.value_alias_classes.count(base_name)) break;
            auto qn = std::make_unique<Node>();
            qn->kind = NodeKind::QualifiedName;
            qn->start_loc = base->start_loc;
            qn->end_loc = base->end_loc;
            qn->children.push_back(deep_copy(*base));
            auto vleaf = std::make_unique<Node>();
            vleaf->kind = NodeKind::NameRef;
            vleaf->text = "value";
            vleaf->start_loc = base->end_loc;
            vleaf->end_loc = base->end_loc;
            qn->children.push_back(std::move(vleaf));
            synth_expr = std::move(qn);
            expr = synth_expr.get();
            break;
        }
    }
    if (!expr) return nullptr;
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    // #1341 — home for a substituted DEPENDENT default arg; the
    // mapping below borrows from it, so it must outlive `substitute`.
    std::vector<NodePtr> owned_defaults;
    if (used_spec) {
        // Spec already deduced its own parameter bindings — use those
        // directly. Pack mapping populated from the request's tail
        // args so a value-expr like
        // `__is_constructible(T, Args...)` (e.g. is_constructible_v's
        // body when reached through this fold) expands the
        // pack to its concrete (possibly empty) element list during
        // substitute. Without it the substituted body retains
        // `PackExpansion(NameRef Args dependent)` and downstream
        // tree-interp fails on the unbound pack reference.
        // CB-204 (P1/tree-interp-placeholder).
        mapping = std::move(spec_match.spec_mapping);
        // The spec-deduce path doesn't surface a pack_map; rebuild
        // from the primary template using the request head to pick
        // up tail-arg → pack bindings.
        SubstitutionMap throwaway;
        build_mapping(*primary_tdecl, head, throwaway, &pack_map,
                      &owned_defaults);
    } else {
        if (!build_mapping(*primary_tdecl, head, mapping, &pack_map,
                           &owned_defaults)) {
            return nullptr;
        }
    }
    SubstitutionResult sub = substitute(*expr, mapping, pack_map);
    if (!sub.ok || !sub.tree) return nullptr;
    if (is_member_initializer_of(*cd, expr)) {
        sub.tree = requalify_lifted_initializer(std::move(sub.tree), *cd,
                                                expr, head, mapping,
                                                pack_map);
    }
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
NodePtr try_inline_type_alias(const Node& qname, const TargetMaps& maps);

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
            qname.children[qname.children.size() - 2].get(), maps,
            qname.children.size() >= 3
                ? qname.children[qname.children.size() - 3].get() : nullptr);
    if (!head) return nullptr;
    return inline_value_alias_expr(*head, qname, maps);
}

// Generic `Tmpl<args>::scalar_member` fold. Sibling of
// `try_inline_value_alias` for the case where the leaf name is not
// `value` — covers traits like `std::ratio<3, 4>::num` /
// `std::tuple_size<T>::value`-shaped members under other names. The
// leaf must reach a `static constexpr T <leaf-name> = EXPR;` field
// in the class body (or its picked specialisation) for the fold to
// fire; missing-member / non-literal-init cases stay as a placeholder
// at lower-time so unmodelled corners surface visibly.
bool any_dependent_name_ref(const Node& n);  // defined below
NodePtr try_inline_class_member(
    const Node& qname,
    const TargetMaps& maps) {
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    const Node& leaf = *qname.children.back();
    if (leaf.kind != NodeKind::NameRef) return nullptr;
    const Node* head_raw = qname.children[qname.children.size() - 2].get();
    if (!head_raw) return nullptr;
    // Peel `using` aliases on a bare-NameRef head one hop. The
    // alias's target may itself be a QualifiedName-of-TemplateId
    // (`using Sum = ratio_add<A,B>::type;`); inline that member-
    // alias step to recover the underlying TemplateId.
    NodePtr inlined_owner;
    head_raw = alias_head_target(
        head_raw,
        qname.children.size() >= 3
            ? qname.children[qname.children.size() - 3].get() : nullptr,
        maps);
    if (head_raw && head_raw->kind == NodeKind::QualifiedName) {
        if (NodePtr inlined = try_inline_type_alias(*head_raw, maps)) {
            inlined_owner = std::move(inlined);
            head_raw = inlined_owner.get();
        }
    }
    if (!head_raw || head_raw->kind != NodeKind::TemplateId) return nullptr;
    if (head_raw->children.size() < 2) return nullptr;
    const Node& head = *head_raw;
    // Bail when the head's args still reference a dependent template
    // parameter (a NameRef with `is_dependent` set). Otherwise
    // `select_specialization` can't pick the matching explicit /
    // partial spec and we'd silently fold to the primary template's
    // member value — `numeric_limits<T>::digits` inside `width<T>()`
    // would collapse to the primary's `0` instead of the spec's
    // bit-width. Defer the fold: it re-fires after instantiation
    // substitutes the dependent NameRef with the concrete type.
    if (head.children.size() >= 2 && head.children[1]
        && (any_dependent_name_ref(*head.children[1])
            || has_unpinned_decltype_call(*head.children[1]))) {
        return nullptr;
    }
    std::string_view tmpl_nm = template_id_name(head);
    if (tmpl_nm.empty()) return nullptr;
    auto it = maps.class_templates.find(tmpl_nm);
    if (it == maps.class_templates.end()) return nullptr;
    const Node* primary_tdecl = it->second;
    const Node* body_tdecl = primary_tdecl;
    SpecMatch spec_match;
    std::vector<NodePtr> pad_storage;   // #735: owns substituted defaults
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
            pad_requested_with_primary_defaults(requested, primary_tdecl, pad_storage);
            spec_match = select_specialization(*maps.st, *primary, requested);
            if (spec_match.spec && spec_match.spec->ast_node) {
                body_tdecl = spec_match.spec->ast_node;
            } else if (!maps.st->specializations_of(primary).empty()
                       && nttp_arg_not_yet_a_value(
                              *primary_tdecl, requested,
                              [&](const Node& x) {
                                  return arg_has_pending_fold(x, maps);
                              })) {
                return nullptr;   // #2033 — undecided, not the primary
            }
        }
    }
    const Node* cd = class_decl_from_spec_or_template(*body_tdecl);
    if (!cd) return nullptr;
    // Walk the class body for a matching `static constexpr T <leaf> = …`
    // member. The DeclModifierList wraps `static` / `constexpr`; the
    // wrapped VarDecl owns the init.
    const Node* init = nullptr;
    for (const auto& c : cd->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            // Static data members only (#581) — see
            // `static_data_member_decl`.
            const Node* probe = static_data_member_decl(*member);
            if (!probe) continue;
            if (probe->children.size() < 3) continue;
            const Node& name = *probe->children[1];
            if (name.kind != NodeKind::NameRef
                || name.text != leaf.text) continue;
            init = probe->children[2].get();
            break;
        }
        if (init) break;
    }
    if (!init) return nullptr;
    // Substitute the template params with the request's args. Reuse
    // build_mapping which already fills defaults and supports the
    // partial-spec mapping when one was chosen.
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    // #1341 — home for a substituted DEPENDENT default arg; the
    // mapping below borrows from it, so it must outlive `substitute`.
    std::vector<NodePtr> owned_defaults;
    if (body_tdecl != primary_tdecl
        && (!spec_match.spec_mapping.empty()
            || !spec_match.spec_pack_mapping.empty())) {
        // Partial spec chosen: use its OWN deduced bindings, scalar AND
        // pack. CB-218: the pack binding was dropped here (pack_map left
        // empty), so a spec body referencing the pack — `static
        // constexpr int value = sizeof...(T);` or a recursive
        // `next<I+1, T...>::value` (the get<T>/index_of shape) — never
        // expanded `T...` and the `::value` read Placeholdered. (A
        // primary rebuild would also be wrong: the primary's trailing
        // pack absorbs ALL tail args, giving the wrong arity for the
        // spec body's pack.)
        mapping = std::move(spec_match.spec_mapping);
        pack_map = std::move(spec_match.spec_pack_mapping);
    } else if (!build_mapping(*primary_tdecl, head, mapping, &pack_map,
                              &owned_defaults)) {
        return nullptr;
    }
    // #745 — a MEMBER class template of a class template:
    // `Outer<6>::Inner<7>::v`. `head` is `Inner<7>` and the mapping
    // above binds only Inner's own `M`; the member's initialiser
    // (`N * M`) also names the ENCLOSING template's `N`, which the
    // qualifier `Outer<6>` supplies. Bind the qualifier's arguments
    // too (the inner binding wins on a clash). Without this the fold
    // produced `N * 7` with `N` still dependent, and the use lowered
    // to "ambiguous or unresolved name".
    if (head.children[0] && head.children[0]->kind == NodeKind::QualifiedName
        && !head.children[0]->children.empty()
        && head.children[0]->children[0]
        && head.children[0]->children[0]->kind == NodeKind::TemplateId) {
        const Node& outer_tid = *head.children[0]->children[0];
        std::string_view outer_nm = template_id_name(outer_tid);
        auto oit = outer_nm.empty() ? maps.class_templates.end()
                                    : maps.class_templates.find(outer_nm);
        if (oit != maps.class_templates.end()
            && !(outer_tid.children.size() >= 2 && outer_tid.children[1]
                 && any_dependent_name_ref(*outer_tid.children[1]))) {
            SubstitutionMap outer_map;
            SubstitutionPackMap outer_pack;
            if (build_mapping(*oit->second, outer_tid, outer_map,
                              &outer_pack, &owned_defaults)) {
                for (const auto& kv : outer_map) mapping.insert(kv);
                for (const auto& kv : outer_pack) pack_map.insert(kv);
            }
        }
    }
    SubstitutionResult sub = substitute(*init, mapping, pack_map);
    if (!sub.ok || !sub.tree) return nullptr;
    // In-class names — CB-43's `struct radd { using type = rat<…>;
    // static constexpr int num = type::num; };` and #2028–#2030's
    // sibling statics / member aliases: the ONE rewrite shared with
    // `inline_value_alias_expr`.
    sub.tree = requalify_lifted_initializer(std::move(sub.tree), *cd, init,
                                            head, mapping, pack_map);
    sub.tree->start_loc = qname.start_loc;
    sub.tree->end_loc = qname.end_loc;
    // Post-substitute literal-init unwrap. `static constexpr T name
    // = T(literal);` (canonical `<string_view>::npos = size_type(-1)`
    // shape) lands here as `CallExpr(NameRef T-alias,
    // ArgList(IntegerLit | UnaryOp(-/+/~, IntegerLit)))`. The
    // substituted CallExpr inlined verbatim into the consumer body
    // fails downstream because the T-alias NameRef is class-scope
    // only — the lowerer outside that scope can't resolve it as a
    // functional cast. Peel the CallExpr down to the bare
    // (possibly sign-applied) literal so the inlined value is a
    // plain constant the lowerer always understands. CB-32.
    if (sub.tree->kind == NodeKind::CallExpr
        && sub.tree->children.size() >= 2
        && sub.tree->children[1]
        && sub.tree->children[1]->kind == NodeKind::ArgList
        && sub.tree->children[1]->children.size() == 1
        && sub.tree->children[1]->children[0]) {
        Node* arg = sub.tree->children[1]->children[0].get();
        const bool is_lit =
            (arg->kind == NodeKind::IntegerLit)
            || (arg->kind == NodeKind::UnaryOp
                && !arg->children.empty()
                && arg->children[0]
                && arg->children[0]->kind == NodeKind::IntegerLit);
        // #741: only a functional CAST may be peeled to its operand.
        // After substitution the callee can be a real function —
        // `static constexpr int v = N` with `N = sq(5)` lands here as
        // `CallExpr(NameRef sq -> Function, ArgList(5))` — and peeling
        // that returned the ARGUMENT as the member's value (`Box<sq(5)>
        // ::v` == 5). A callee pinned to a function keeps its call.
        const Node& callee = *sub.tree->children[0];
        const bool callee_is_function =
            callee.resolved_decl
            && callee.resolved_decl->kind == DeclKind::Function;
        if (is_lit && !callee_is_function) {
            NodePtr lit_owned =
                std::move(sub.tree->children[1]->children[0]);
            lit_owned->start_loc = qname.start_loc;
            lit_owned->end_loc = qname.end_loc;
            return lit_owned;
        }
    }
    return std::move(sub.tree);
}

// Resolve a syntactic "head" into the TemplateId of a known type-alias
// class. Accepts the TemplateId directly, or a NameRef that re-targets
// onto one via a `using` alias.
const Node* resolve_type_alias_head(const Node* head, const TargetMaps& maps,
                                    const Node* qualifier = nullptr) {
    head = alias_head_target(head, qualifier, maps);
    if (!head
        || head->kind != NodeKind::TemplateId
        || head->children.size() < 2) {
        return nullptr;
    }
    std::string_view nm = template_id_name(*head);
    // Primary check: class templates whose own ClassDecl body carries
    // `using type = X;` directly (e.g. `add_lvalue_reference` partial
    // specs, `add_const`, etc.).
    if (maps.type_alias_classes.find(nm) != maps.type_alias_classes.end()) {
        return head;
    }
    // Fallback: traits whose PRIMARY is an empty forward declaration
    // (`template<class T> struct make_signed;`) but whose explicit
    // specs carry the `using type = X;` member
    // (`template<> struct make_signed<unsigned int> { using type =
    // int; };`). The primary lives in `class_templates`; the
    // downstream `inline_type_alias_target` calls
    // `select_specialization` to pick the matching spec and reads the
    // spec's `using type`. CB-52 (make_signed/make_unsigned), CB-53
    // (enable_if).
    if (maps.class_templates.find(nm) != maps.class_templates.end()) {
        return head;
    }
    return nullptr;
}

// Sibling of `inline_value_alias_expr` for the `Cls<args>::type` shape.
// Consults `select_specialization` (when a SymbolTable is available)
// to pick a partial/explicit spec, then substitutes the spec's
// `using type = X;` target with the deduced mapping. `loc_from` pins
// locations on the result for diagnostics.
// Walks `n` reporting whether any subtree references a dependent
// template parameter (a NameRef with `is_dependent` set). Used by the
// `::type` and alias-template folds to bail out when the input args
// are still unbound — folding then would substitute the primary's
// `using type = T;` body with the dependent NameRef, replacing the
// outer `Cls<T>::type` shape with a bare `T` and destroying the
// alias body for any later use-site fold.
bool any_dependent_name_ref(const Node& n) {
    if (n.kind == NodeKind::NameRef && n.is_dependent) return true;
    // #1493 — `decltype(value)` for `const U& value` is TYPE-dependent
    // ([temp.dep.expr]/3) while no NameRef under it carries the flag:
    // `value` names a variable, not a parameter. Its declared type is
    // what depends, so read it. Without this `s::decay_t<decltype(
    // value)>` in a primary body folded to `decay<const U>::type`
    // (the PRIMARY parameter's type baked in, the head's namespace
    // dropped), and no instance of the enclosing template could
    // reach `decay<const int>`'s `type` through it again.
    if (n.kind == NodeKind::DecltypeExpr && !n.children.empty()
        && n.children[0]) {
        const Node* inner = n.children[0].get();
        while (inner->kind == NodeKind::ParenExpr
               && !inner->children.empty() && inner->children[0]) {
            inner = inner->children[0].get();
        }
        const Declaration* d = inner->kind == NodeKind::NameRef
            ? inner->resolved_decl : nullptr;
        if (d && d->kind == DeclKind::Variable && d->ast_node
            && (d->ast_node->kind == NodeKind::VarDecl
                 || d->ast_node->kind == NodeKind::ParamDecl
                 || d->ast_node->kind == NodeKind::FieldDecl)
            && !d->ast_node->children.empty()
            && d->ast_node->children[0]
            && any_dependent_name_ref(*d->ast_node->children[0])) {
            return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && any_dependent_name_ref(*c)) return true;
    }
    return false;
}

// #2031 — a `decltype` of a call whose callee is still UNPINNED
// (`same<decltype(g(5)), S1>` with `S1 g(int); S2 g(S2);` written
// directly as a template argument): its type is the answer of overload
// resolution at the USE site, which this pass cannot run — it has no
// scope, and `select_specialization`'s scope-less reduction of the
// argument declines on an overload set, so the spec pick fell to the
// primary and the member folded to its `false` for good. Defer the
// fold: `resolve_overloads` pins the call inside `instantiate_all`, and
// the instantiation's own spec pick then reads the pinned callee.
bool has_unpinned_decltype_call(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr && !n.children.empty()
        && n.children[0]) {
        const Node* inner = n.children[0].get();
        while (inner->kind == NodeKind::ParenExpr
               && !inner->children.empty() && inner->children[0]) {
            inner = inner->children[0].get();
        }
        if (inner->kind == NodeKind::CallExpr && !inner->children.empty()
            && inner->children[0]) {
            const Node* callee = inner->children[0].get();
            if (callee->kind == NodeKind::QualifiedName
                && !callee->children.empty() && callee->children.back()) {
                callee = callee->children.back().get();
            }
            if (callee->kind == NodeKind::NameRef && !callee->resolved_decl
                && !callee->is_dependent) {
                return true;
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && has_unpinned_decltype_call(*c)) return true;
    }
    return false;
}

NodePtr inline_type_alias_target(const Node& head, const Node& loc_from,
                                  const TargetMaps& maps) {
    // Bail out if any requested arg still references a dependent
    // template param — see `any_dependent_name_ref` rationale above.
    if (head.children.size() >= 2 && head.children[1]) {
        for (const auto& c : head.children[1]->children) {
            if (c && any_dependent_name_ref(*c)) return nullptr;
        }
    }
    std::string_view nm = template_id_name(head);
    // Look up the primary template's TemplateDecl. Prefer the
    // `type_alias_classes` entry when present (primary carries
    // `using type = X;` directly). Fall back to the generic
    // `class_templates` entry — needed for traits whose primary is
    // empty and `using type` lives only in specs (CB-52
    // make_signed/make_unsigned, CB-53 enable_if). The downstream
    // `select_specialization` then picks the matching spec and
    // `extract_type_alias_target` reads from the spec's class body.
    const Node* primary_tdecl = nullptr;
    {
        auto it = maps.type_alias_classes.find(nm);
        if (it != maps.type_alias_classes.end()) {
            primary_tdecl = it->second;
        } else {
            auto cit = maps.class_templates.find(nm);
            if (cit == maps.class_templates.end()) return nullptr;
            primary_tdecl = cit->second;
        }
    }
    const Node* body_tdecl = primary_tdecl;
    SpecMatch spec_match;
    std::vector<NodePtr> pad_storage;   // #735: owns substituted defaults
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
            pad_requested_with_primary_defaults(requested, primary_tdecl, pad_storage);
            spec_match = select_specialization(*maps.st, *primary, requested);
            if (spec_match.spec && spec_match.spec->ast_node) {
                body_tdecl = spec_match.spec->ast_node;
                used_spec = true;
            } else if (!maps.st->specializations_of(primary).empty()
                       && nttp_arg_not_yet_a_value(
                              *primary_tdecl, requested,
                              [&](const Node& x) {
                                  return arg_has_pending_fold(x, maps);
                              })) {
                return nullptr;   // #2033 — undecided, not the primary
            }
        }
    }
    const Node* cd = class_decl_from_spec_or_template(*body_tdecl);
    if (!cd) return nullptr;
    const Node* target = extract_type_alias_target(*cd);
    if (!target) return nullptr;
    SubstitutionMap mapping;
    // #736 — a VARIADIC partial specialisation (`Id<L<Ts...>>`) binds
    // `Ts` in the spec's PACK mapping; substituting the alias target
    // (`L<Ts...>`) with the single-value mapping alone left the pack
    // expansion dependent, and the reduced argument lowered to
    // "qualified-name: unresolved". Carry the pack mapping too.
    SubstitutionPackMap pack_mapping;
    // #1341 — home for a substituted DEPENDENT default arg; the
    // mapping below borrows from it, so it must outlive `substitute`.
    std::vector<NodePtr> owned_defaults;
    if (used_spec) {
        mapping = std::move(spec_match.spec_mapping);
        pack_mapping = std::move(spec_match.spec_pack_mapping);
    } else {
        if (!build_mapping(*primary_tdecl, head, mapping, nullptr,
                           &owned_defaults)) {
            return nullptr;
        }
    }
    SubstitutionResult sub = substitute(*target, mapping, pack_mapping);
    if (!sub.ok || !sub.tree) return nullptr;
    sub.tree->start_loc = loc_from.start_loc;
    sub.tree->end_loc = loc_from.end_loc;
    return std::move(sub.tree);
}

// Try to recognise a `TemplateId` whose head names a registered alias
// template (`template<class T> using Foo = TARGET;`). Returns
// TARGET-after-substitution. The substituted result may itself be a
// `Cls<args>::type` shape (e.g. `remove_reference_t<T>` expands to
// `typename remove_reference<T>::type`) — the fixpoint loop in
// `rewrite` re-attempts the slot so that fold collapses transitively.
NodePtr try_inline_alias_template(const Node& tid, const TargetMaps& maps) {
    if (tid.kind != NodeKind::TemplateId) return nullptr;
    if (tid.children.size() < 2) return nullptr;
    // Bail when args are still dependent — same reasoning as
    // `inline_type_alias_target`; otherwise we'd rewrite the alias's
    // own definition site with an identity body.
    if (tid.children[1]) {
        for (const auto& c : tid.children[1]->children) {
            if (c && any_dependent_name_ref(*c)) {
                return nullptr;
            }
        }
    }
    std::string_view nm = template_id_name(tid);
    auto it = maps.alias_templates.find(nm);
    if (it == maps.alias_templates.end()) {
        return nullptr;
    }
    const Node* tdecl = it->second;
    const Node* ad = alias_decl_from_template(*tdecl);
    if (!ad || ad->children.size() < 2) return nullptr;
    // Confirm the user's head actually resolves to *this* alias. The
    // alias_templates map is keyed by bare name, so a primary class
    // template that shares its identifier with a same-named alias
    // (`std::vector` vs `std::pmr::vector`) collides here. Without
    // this check, `std::vector<int>` would get rewritten through the
    // pmr alias body and pick up `polymorphic_allocator<int>` as
    // its second arg.
    const Node& head = *tid.children[0];
    const Declaration* head_decl = nullptr;
    if (head.kind == NodeKind::NameRef) {
        head_decl = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName) {
        head_decl = head.resolved_decl;
        if (!head_decl
            && !head.children.empty()
            && head.children.back()) {
            head_decl = head.children.back()->resolved_decl;
        }
    }
    if (head_decl && head_decl->ast_node && head_decl->ast_node != ad) {
        return nullptr;
    }
    // CLASS-MEMBER alias-templates (`allocator_traits::rebind_alloc<U>`,
    // `pointer_traits::rebind<U>`) only resolve INSIDE a concrete
    // outer-class instance — the alias body references the outer
    // class's template params (`Alloc`, `T`). A bare TemplateId
    // (`rebind_alloc<int>` with no `AT::` qualifier on the head)
    // means we have no outer-class binding, so substituting the body
    // would leave those outer-template names dangling. The dangling
    // tree then gets re-folded by the surrounding `while (changed)`
    // loop into yet another bare-named alias-template (the
    // post-substitution tree mentions `rebind`, `other`, … —
    // those names match other class-member entries in
    // `alias_templates` whose own substitutions leave further
    // names dangling), exploding wall-clock time on `<memory>` /
    // `<iterator>` translation units that pin neither side of the
    // chain.
    const bool is_class_member =
        maps.class_member_alias_templates.count(nm) > 0;
    // The qualifier naming the outer class-template specialisation:
    // written directly (`Cls<X>::alias<U>`) or through an alias of it
    // (`using AT = allocator_traits<A>; AT::rebind_alloc<U>` — the
    // alias denotes the aliased type, [dcl.typedef]/2; #1657). The
    // alias hop is the same entity-first `alias_head_target` the
    // `head::type` / `head::value` folds use.
    const Node* outer_q = nullptr;
    if (head.kind == NodeKind::QualifiedName && head.children.size() >= 2
        && head.children[0]) {
        if (head.children[0]->kind == NodeKind::TemplateId) {
            outer_q = head.children[0].get();
        } else {
            const std::size_t qi = head.children.size() - 2;
            const Node* q = head.children[qi].get();
            const Node* qq = qi >= 1 ? head.children[qi - 1].get() : nullptr;
            for (int hop = 0; q && q->kind == NodeKind::NameRef && hop < 16;
                 ++hop) {
                const Node* nx = alias_head_target(q, qq, maps);
                if (nx == q) break;
                q = nx;
                qq = nullptr;
            }
            // A peeled qualifier whose args are still dependent is a
            // use inside a template definition: no binding yet.
            if (q && q != head.children[qi].get()
                && q->kind == NodeKind::TemplateId
                && q->children.size() >= 2 && q->children[1]
                && !any_dependent_name_ref(*q->children[1])) {
                outer_q = q;
            }
        }
    }
    const bool has_outer_template_context = outer_q != nullptr;
    if (is_class_member && !has_outer_template_context) {
        return nullptr;
    }
    const Node* target = ad->children[1].get();
    SubstitutionMap mapping;
    // Outer-template substitution: when the user wrote
    // `Cls<X>::alias_template<U>`, the alias body references
    // `Cls`'s own template params (e.g. `Alloc` in
    // `using rebind_alloc = typename Alloc::template rebind<U>::other;`
    // inside `allocator_traits<Alloc>`). Bind those names to the
    // outer TemplateId's args BEFORE the alias's own param binding
    // so the substituted target lowers to a fully-concrete chain.
    // Head shape: QualifiedName(TemplateId(OuterHead, <X>),
    // NameRef alias_name).
    if (outer_q && outer_q->children.size() >= 2) {
        const Node& outer_tid = *outer_q;
        const Node* outer_head_inner = outer_tid.children[0].get();
        const Declaration* outer_primary = nullptr;
        if (outer_head_inner) {
            if (outer_head_inner->kind == NodeKind::NameRef) {
                outer_primary = outer_head_inner->resolved_decl;
            } else if (outer_head_inner->kind == NodeKind::QualifiedName
                       && !outer_head_inner->children.empty()
                       && outer_head_inner->children.back()) {
                outer_primary =
                    outer_head_inner->children.back()->resolved_decl;
            }
        }
        // Fallback: look up the outer template name in
        // `maps.class_templates` when the resolver hasn't pinned
        // `resolved_decl` yet. The map is keyed by bare leaf name
        // (`allocator_traits`), independent of any namespace
        // prefix the user wrote.
        const Node* outer_tdecl = nullptr;
        if (outer_primary && outer_primary->template_decl_node) {
            outer_tdecl = outer_primary->template_decl_node;
        } else if (outer_head_inner) {
            std::string_view outer_nm;
            if (outer_head_inner->kind == NodeKind::NameRef) {
                outer_nm = outer_head_inner->text;
            } else if (outer_head_inner->kind == NodeKind::QualifiedName
                       && !outer_head_inner->children.empty()
                       && outer_head_inner->children.back()
                       && outer_head_inner->children.back()->kind
                            == NodeKind::NameRef) {
                outer_nm =
                    outer_head_inner->children.back()->text;
            }
            if (!outer_nm.empty()) {
                auto it_ct = maps.class_templates.find(outer_nm);
                if (it_ct != maps.class_templates.end()) {
                    outer_tdecl = it_ct->second;
                }
            }
        }
        if (outer_tdecl) {
            if (outer_tdecl->kind == NodeKind::TemplateDecl
                && outer_tdecl->children.size() >= 2) {
                const Node& outer_params = *outer_tdecl->children[0];
                const Node& outer_args = *outer_tid.children[1];
                if (outer_params.kind == NodeKind::TemplateParamList
                    && outer_args.kind == NodeKind::TemplateArgList) {
                    for (std::size_t i = 0;
                         i < outer_params.children.size()
                            && i < outer_args.children.size(); ++i) {
                        const Node& p = *outer_params.children[i];
                        const Node* name_node = nullptr;
                        if (p.kind == NodeKind::TemplateTypeParam
                            && !p.children.empty()
                            && p.children[0]->kind == NodeKind::NameRef) {
                            name_node = p.children[0].get();
                        } else if (p.kind == NodeKind::TemplateNonTypeParam
                                   && p.children.size() >= 2
                                   && p.children[1]->kind == NodeKind::NameRef) {
                            name_node = p.children[1].get();
                        }
                        if (!name_node) continue;
                        mapping[name_node->text] =
                            outer_args.children[i].get();
                    }
                }
            }
        }
    }
    SubstitutionPackMap pack_map_target;
    // #1341 — home for a substituted DEPENDENT default arg; the
    // mapping below borrows from it, so it must outlive `substitute`.
    std::vector<NodePtr> owned_defaults;
    if (!build_mapping(*tdecl, tid, mapping, &pack_map_target,
                       &owned_defaults)) {
        return nullptr;
    }
    SubstitutionResult sub = substitute(*target, mapping, pack_map_target);
    if (!sub.ok || !sub.tree) {
        return nullptr;
    }
    // c6f4 — the copy leaves the alias's definition context here; bind
    // its argument-less dependent calls first (instantiate.h,
    // `bind_zero_arg_calls_at_definition` — the same step the
    // instantiator's own alias expander takes).
    if (maps.st && head_decl && head_decl->owning_scope) {
        bind_zero_arg_calls_at_definition(*sub.tree, head_decl->owning_scope,
                                          *maps.st);
    }
    sub.tree->start_loc = tid.start_loc;
    sub.tree->end_loc = tid.end_loc;
    return std::move(sub.tree);
}

// Try to recognise `<head>::type` where head is a TemplateId (or a
// `using` alias onto one) for a class template that has a `using type
// = X;` member. On match, returns X with template parameters
// substituted by the call args (and partial-spec mapping merged in
// when a more-specialised spec matched).
NodePtr try_inline_type_alias(const Node& qname, const TargetMaps& maps) {
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    const Node& leaf = *qname.children.back();
    if (leaf.kind != NodeKind::NameRef || leaf.text != "type") {
        return nullptr;
    }
    const Node* head =
        resolve_type_alias_head(
            qname.children[qname.children.size() - 2].get(), maps,
            qname.children.size() >= 3
                ? qname.children[qname.children.size() - 3].get() : nullptr);
    if (!head) {
        return nullptr;
    }
    NodePtr res = inline_type_alias_target(*head, qname, maps);
    return res;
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
// Unwrap a var-template specialisation's registered ast_node down to
// the VarDecl. `make_specialization` stores the TemplateDecl's
// wrapped child, which for `template<...> constexpr T name<args> =
// init;` is a DeclModifierList around the VarDecl; a modifier-less
// spec stores the VarDecl directly.
const Node* var_decl_from_spec_node(const Node& n) {
    if (n.kind == NodeKind::VarDecl) return &n;
    if (n.kind == NodeKind::TemplateDecl) return var_decl_from_template(n);
    if (n.kind == NodeKind::DeclModifierList) {
        for (std::size_t i = n.children.size(); i > 0; --i) {
            const auto& c = n.children[i - 1];
            if (c && c->kind == NodeKind::VarDecl) return c.get();
        }
    }
    return nullptr;
}

// Path (1) of the rewrite loop: `name<args>` where `name` is a
// registered variable template → the (spec-selected) initializer
// with template parameters substituted. Returns null when the fold
// doesn't apply (unknown name, dependent args with specs pending,
// substitution failure).
NodePtr try_inline_var_template(const Node& tid, const TargetMaps& maps,
                                 const std::string& use_ns) {
    std::string_view nm = template_id_name(tid);
    const Node* primary_tdecl = pick_var_template(tid, nm, maps, use_ns);
    if (!primary_tdecl) return nullptr;
    if (tid.children.size() < 2 || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    // Defer the fold when any requested arg is still dependent AND
    // the template has specialisations (mirrors the value-alias
    // fold): inlining the primary's init in that state would lock in
    // the primary before the outer template's substitution swaps the
    // arg for a concrete type that might match a spec.
    Declaration* primary = maps.st
        ? maps.st->primary_for_template_decl(primary_tdecl)
        : nullptr;
    const bool has_specs =
        primary && !maps.st->specializations_of(primary).empty();
    if (has_specs && any_dependent_name_ref(*tid.children[1])) {
        return nullptr;
    }
    // Const-fold NTTP args (`fact<(4 - 1)>` → `fact<3>`) before
    // matching and mapping. A recursive template's substituted init
    // reuses itself with an arithmetic arg; without folding, the
    // spec matcher compares expression spellings (never equal to the
    // spec's literal pattern), the terminating spec is never picked,
    // and the chain runs into the depth cap instead of bottoming
    // out.
    NodePtr folded_tid;
    const Node* use_tid = &tid;
    {
        NodePtr copy = deep_copy(tid);
        bool any_folded = false;
        if (copy && copy->children.size() >= 2 && copy->children[1]) {
            for (auto& a : copy->children[1]->children) {
                if (!a) continue;
                if (NodePtr lit = fold_template_arg(*a)) {
                    a = std::move(lit);
                    any_folded = true;
                }
            }
        }
        if (any_folded) {
            folded_tid = std::move(copy);
            use_tid = folded_tid.get();
        }
    }
    // Specialisation dispatch (#365): pick the matching explicit /
    // partial spec; fall back to the primary when none matches.
    const Node* body_vd = nullptr;
    SpecMatch spec_match;
    std::vector<NodePtr> pad_storage;   // #735: owns substituted defaults
    bool used_spec = false;
    if (has_specs) {
        std::vector<const Node*> requested;
        for (const auto& c : use_tid->children[1]->children) {
            requested.push_back(c.get());
        }
        pad_requested_with_primary_defaults(requested, primary_tdecl, pad_storage);
        spec_match = select_specialization(*maps.st, *primary, requested);
        if (spec_match.spec && spec_match.spec->ast_node) {
            body_vd = var_decl_from_spec_node(*spec_match.spec->ast_node);
            used_spec = body_vd != nullptr;
        }
    }
    if (!body_vd) body_vd = var_decl_from_template(*primary_tdecl);
    if (!body_vd) return nullptr;
    const Node* init = var_decl_init(*body_vd);
    if (!init) return nullptr;
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    // #1341 — home for a substituted DEPENDENT default arg; the
    // mapping below borrows from it, so it must outlive `substitute`.
    std::vector<NodePtr> owned_defaults;
    if (used_spec) {
        // The matcher already deduced the spec's own parameter
        // bindings from its pattern — use those. (Explicit specs
        // yield an empty mapping; their body is concrete.)
        mapping = std::move(spec_match.spec_mapping);
        pack_map = std::move(spec_match.spec_pack_mapping);
    } else if (!build_mapping(*primary_tdecl, *use_tid, mapping, &pack_map,
                              &owned_defaults)) {
        return nullptr;
    }
    SubstitutionResult sub = substitute(*init, mapping, pack_map);
    if (!sub.ok || !sub.tree) return nullptr;
    NodePtr replacement = std::move(sub.tree);
    // CB-197: for class-typed var templates initialised with an
    // empty brace `template<...> Type name{};` (the canonical "tag"
    // variable-template idiom — e.g. `std::in_place_type<T>`), the
    // bare substituted `InitList()` strips type information and the
    // call-site picker can no longer deduce against a `Tag<T>`
    // parameter. Wrap the substituted init with the substituted
    // declared type as a functional-cast `Type{...}` so the result
    // carries the typed shape the picker expects.
    if (replacement->kind == NodeKind::InitList
        && body_vd->children.size() >= 1
        && body_vd->children[0]) {
        SubstitutionResult ty_sub =
            substitute(*body_vd->children[0], mapping, pack_map);
        if (ty_sub.ok && ty_sub.tree) {
            auto wrap = std::make_unique<Node>();
            wrap->kind = NodeKind::CallExpr;
            wrap->start_loc = tid.start_loc;
            wrap->end_loc = tid.end_loc;
            ty_sub.tree->start_loc = tid.start_loc;
            ty_sub.tree->end_loc = tid.end_loc;
            wrap->children.push_back(std::move(ty_sub.tree));
            wrap->children.push_back(std::move(replacement));
            replacement = std::move(wrap);
        }
    }
    replacement->start_loc = tid.start_loc;
    replacement->end_loc = tid.end_loc;
    return replacement;
}

// A recursive variable template (`fact<N> = N * fact<N-1>`) makes
// the fold self-feeding: each inline can produce a fresh use of the
// same template. Two guards keep that finite (#365): the per-slot
// retry loop is capped (same-slot cycles like `loop<N> = loop<N>`),
// and `inline_depth` counts chained slot-replacements down the
// recursive `rewrite` descent (growing shapes like
// `x<N> = x<N> + 0`). On cap hit the node is left unfolded — the
// interpreter then reports it instead of the compiler hanging.
// #480: `inline_depth` gates EVERY inline path in `rewrite`, not
// only the variable-template one — a recursive CLASS template
// (`R<N>::v = R<N-1>::v + 1`, `R<N>::type = typename R<N-1>::type`)
// folds through paths 2/2b/2c and is self-feeding in exactly the
// same way; ungated it grew the tree until the stack blew.
constexpr int kMaxSlotRetries = 64;
constexpr int kMaxInlineDepth = 64;

void rewrite(Node& n, const TargetMaps& maps, int inline_depth = 0,
              const std::string& ns_prefix = std::string()) {
    std::string child_prefix = ns_prefix;
    if (n.kind == NodeKind::NamespaceDecl && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !n.children[0]->text.empty()) {
        child_prefix += std::string(n.children[0]->text) + "::";
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        // The body of a `UsingAliasDecl` is the alias's *definition* —
        // `type_aliases` stores it by pointer so use-site folds can
        // peel through the alias name. Don't REPLACE the slot
        // pointer (that would dangle every `type_aliases` entry
        // pointing at it), but DO recurse into the body so any
        // nested TemplateId gets a chance to inline through the
        // standard alias-template / value-alias paths. Specifically
        // needed for `using B = Cls<X>::alias_template<U>;` where
        // the alias body's TemplateId needs inlining to recover
        // the underlying class type.
        if (n.kind == NodeKind::UsingAliasDecl && i == 1) {
            // When the alias's target is a *member* alias-template
            // of a class-template instance (`using B = Cls<X>::
            // alias_template<U>;`), inline the alias body in place
            // so `instantiate_all` sees the concrete inner class
            // instance and materialises it. Required for `using
            // B = AT::rebind_alloc<U>` shapes — the inlined target
            // carries `UserAlloc<int>::rebind<long>` for scan_for_
            // requests to queue.
            //
            // RESTRICTED to the QualifiedName(TemplateId, …) head
            // shape. Simple alias-of-alias (`using TrueT =
            // bool_constant<true>;`) intentionally stays as-is so
            // the value-alias-fold matcher (which keys off the
            // `bool_constant` name) keeps firing.
            if (n.children[i]
                && n.children[i]->kind == NodeKind::TemplateId
                && !n.children[i]->children.empty()
                && n.children[i]->children[0]
                && n.children[i]->children[0]->kind
                    == NodeKind::QualifiedName) {
                // Fixpoint: chain alias-template-id → QualifiedName
                // (...)::type → final substituted type. Each pass
                // recognises the new shape (CB-62: `using R =
                // remove_reference_t<const int&>;` peels through
                // `remove_reference<const int&>::type` to the
                // concrete `const int`).
                bool changed = true;
                while (changed) {
                    changed = false;
                    Node* child = n.children[i].get();
                    if (!child) break;
                    // `maps.type_aliases` registered THIS slot as the
                    // alias's target, so the node being displaced must
                    // outlive the map, not the assignment (#377).
                    if (child->kind == NodeKind::TemplateId
                        && child->children.size() >= 2) {
                        if (auto inlined =
                                try_inline_alias_template(*child, maps)) {
                            maps.retired.push_back(std::move(n.children[i]));
                            n.children[i] = std::move(inlined);
                            changed = true;
                            continue;
                        }
                    }
                    if (child->kind == NodeKind::QualifiedName) {
                        if (auto inlined =
                                try_inline_type_alias(*child, maps)) {
                            maps.retired.push_back(std::move(n.children[i]));
                            n.children[i] = std::move(inlined);
                            changed = true;
                            continue;
                        }
                    }
                }
            }
            continue;
        }
        // A VarDecl whose name slot is a TemplateId is a variable-
        // template SPECIALISATION declarator (`bool is_ptr_v<T*>`,
        // `int f<0>`) — the TemplateId is the declaration's pattern,
        // not a use. Folding it would replace the node that the
        // spec's registered `specialization_args` point into,
        // silently breaking every later `select_specialization`
        // call for that template. Skip the slot entirely.
        if (n.kind == NodeKind::VarDecl && i == 1
            && n.children[i]
            && n.children[i]->kind == NodeKind::TemplateId) {
            continue;
        }
        // Re-attempt at this slot until no rule fires. Variable-
        // template inlining can produce a `QualifiedName(Cls<...>,
        // value)` shape that path (2) folds further; without the
        // loop the surrounding `continue` skipped the second
        // check, leaving `is_X_v<T>` expansions stuck at the
        // intermediate `::value` shape. The retry count is capped —
        // a self-referential inline (`loop<N> = loop<N>`) otherwise
        // spins this loop forever (#365).
        bool changed = true;
        bool slot_inlined = false;
        int retries = 0;
        while (changed && ++retries <= kMaxSlotRetries) {
            changed = false;
            Node* child = n.children[i].get();
            if (!child) break;
            // #480: the depth cap gates EVERY inline path, not just
            // the variable-template one. All of them can synthesise a
            // fresh use of the same template into the slot, which the
            // `rewrite` descent below then folds again — a recursive
            // class template (`R<N>::v = R<N-1>::v + 1`, `R<N>::type
            // = typename R<N-1>::type`) grows the tree without bound
            // and blows the stack. Marking `slot_inlined` for each
            // path is what makes `inline_depth` actually count those
            // chains.
            if (inline_depth >= kMaxInlineDepth) break;
            // 1) Variable-template inline expansion (with
            // specialisation dispatch — see the helper).
            if (child->kind == NodeKind::TemplateId
                && child->children.size() >= 2) {
                if (auto inlined =
                        try_inline_var_template(*child, maps, child_prefix)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
            // 1b) Alias-template inline expansion: `Foo<args>` where
            // `template<...> using Foo = TARGET;` rewrites to TARGET
            // with args substituted. The substituted form may itself
            // contain `Cls<args>::type` / `::value` shapes that
            // paths (2) / (2b) then collapse on the next loop pass.
            if (child->kind == NodeKind::TemplateId
                && child->children.size() >= 2) {
                if (auto inlined = try_inline_alias_template(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
            // 2) `Cls<args>::value` inlining for bool_constant-shaped
            // class templates, plus alias-peeling for `using
            // name = …<…>;`-headed accesses.
            if (child->kind == NodeKind::QualifiedName) {
                if (auto inlined = try_inline_value_alias(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
            // 2b) `Cls<args>::type` inlining for class templates with
            // a `using type = X;` member. Same shape as path (2) but
            // produces a type tree from the spec body's alias target.
            if (child->kind == NodeKind::QualifiedName) {
                if (auto inlined = try_inline_type_alias(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
            // 2c) Generic `Cls<args>::scalar_member` — any class
            // template with a `static constexpr T name = EXPR;`
            // member, where `name` is the qualified-leaf. Handles
            // traits like `std::ratio<N, D>::num` /
            // `std::numeric_limits<int>::digits` that don't fit the
            // value-alias / type-alias shapes above.
            if (child->kind == NodeKind::QualifiedName) {
                if (auto inlined = try_inline_class_member(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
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
                    slot_inlined = true;
                    continue;
                }
            }
        }
        if (n.children[i]) {
            rewrite(*n.children[i], maps,
                    slot_inlined ? inline_depth + 1 : inline_depth,
                    child_prefix);
        }
    }
}

}  // namespace

void fold_variable_templates(Node& root, SymbolTable* st) {
    TargetMaps maps;
    maps.st = st;
    collect_type_aliases(root, maps);
    collect_templates(root, maps);
    // Fixpoint pass for transitive value-alias classes:
    // `A : B<…>; B : bool_constant<…>;` needs `A` registered too so
    // `A<X>::value` synthesises `<B<X>>::value` and the next fold
    // pass collapses through B. Bounded by depth of inheritance.
    for (int pass = 0; pass < 8; ++pass) {
        bool changed = false;
        collect_indirect_value_aliases(root, maps, changed);
        if (!changed) break;
    }
    if (maps.var_templates.empty()
        && maps.value_alias_classes.empty()
        && maps.type_alias_classes.empty()
        && maps.alias_templates.empty()
        && maps.class_templates.empty()) {
        return;
    }
    rewrite(root, maps);
}

void fold_variable_templates_in(Node& subtree,
                                 const std::vector<const Node*>& decl_sources,
                                 SymbolTable* st) {
    TargetMaps maps;
    maps.st = st;
    // Same two-phase collection as above (aliases first — the class-
    // template classifier peels `: true_type` bases through them),
    // but over the caller-supplied declarations rather than over the
    // tree being rewritten.
    for (const Node* src : decl_sources) {
        if (src) collect_type_aliases(*src, maps);
    }
    for (const Node* src : decl_sources) {
        if (src) collect_templates(*src, maps);
    }
    for (int pass = 0; pass < 8; ++pass) {
        bool changed = false;
        for (const Node* src : decl_sources) {
            if (src) collect_indirect_value_aliases(*src, maps, changed);
        }
        if (!changed) break;
    }
    if (maps.var_templates.empty()
        && maps.value_alias_classes.empty()
        && maps.type_alias_classes.empty()
        && maps.alias_templates.empty()
        && maps.class_templates.empty()) {
        return;
    }
    rewrite(subtree, maps);
}

}  // namespace semantics
