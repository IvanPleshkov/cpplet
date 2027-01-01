#include "semantics/fold_variable_templates.h"
#include "semantics/types_over_calls.h"
#include "semantics/requirement_parameters.h"

#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"

#include "parser/ast.h"
#include "parser/rules/intrinsic_names.h"
#include "semantics/declaration.h"
#include "semantics/default_args.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/merge_out_of_line_template_members.h"
#include "semantics/intrinsics.h"
#include "semantics/object_class.h"
#include "semantics/overload.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_member_access.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <set>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <unordered_map>
#include <utility>

namespace instantiate_internal {
bool names_constant_of_an_instance(const Node& a);   // instantiate_values.cpp
void append_decltype_contexts(const Node& n, std::string& out);   // instantiate_members.cpp
}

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

// #2058 — a static data member whose VALUE is its initialiser for the
// whole program: one usable in constant expressions ([expr.const]/4).
// Only those may be REPLACED by their initialiser. A non-const static
// (`static inline int count = 0;`) is an OBJECT: folding it made
// `S<int>::count += 5` assign to the constant `0` (a run-time trap),
// and once the NTTP pick folds its own arguments first it would have
// accepted the ill-formed `K<S<int>::count>` with the member's INITIAL
// value. Left unfolded, such a name lowers as the static member it is,
// and as a template argument it is refused where the key is spelled.
//
// Round 2 (F3) — the answer comes from the DECLARATION, not from where
// a token happens to sit:
//   - `constexpr` among its decl-specifiers (a specifier, not a type);
//   - its TYPE is const-qualified, read through every typedef / alias
//     (`static cint n = 6;` with `using cint = const int;`);
//   - a `const` decl-specifier the parser left as the member's
//     preceding ClassBody sibling (`const static int n = 5;` parses as
//     `(TokenKw const) (DeclModifierList static (VarDecl int n 5))` —
//     the type node then carries no `const` at all);
//   - [class.static.data]/4: an in-class initialiser on a static data
//     member that is NOT `inline` is allowed only for a const member of
//     integral or enumeration type (or a constexpr one), so such a
//     member IS const in every well-formed program, whatever the parse
//     kept of its `const`.
// `body` is the ClassBody, `idx` the member's position in it.
bool type_is_const_through_aliases(const Node* t) {
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Const) return true;
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (t->is_dependent) return false;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        if (!d || !d->ast_node) return false;
        t = ast_helpers::alias_target_of(*d->ast_node);
    }
    return false;
}

bool is_array_through_aliases(const Node* t);
bool is_class_through_aliases(const Node* t);
bool has_modifier(const Node* n, KeywordId k);

// Is the initialiser of a constant proven to run at run time — no constant
// expression ([expr.const]/5)? `template<class T> const int id = next();` is one
// variable, initialised once: a use names it and is not one more `next()`.
// One-sided: false when it is not known. `scope`: where the template stands.
class RunTimeInitializer {
public:
    // `assume`: what a call of a function of a template parameter counts for.
    RunTimeInitializer(const SymbolTable* st, Scope* scope, bool assume = false)
        : st_(st), scope_(scope), assume_(assume) {}

    // `value`: the value of `e` is taken, not only its address.
    bool runs(const Node* e, bool value = true) {
        e = e ? ast_helpers::peel_parens(e) : nullptr;
        if (!e || depth_ > 32) return false;
        ++depth_;
        const bool yes = runs_inner(*e, value);
        --depth_;
        return yes;
    }

private:
    static const Declaration* declaration_of(const Node& name) {
        const Node* n = &name;
        if (n->kind == NodeKind::TemplateId && !n->children.empty() && n->children[0])
            n = n->children[0].get();
        if (!n->resolved_decl && n->kind == NodeKind::QualifiedName && !n->children.empty()
            && n->children.back()) {
            n = n->children.back().get();
            if (n->kind == NodeKind::TemplateId && !n->children.empty() && n->children[0])
                n = n->children[0].get();
        }
        return n->resolved_decl;
    }

    // The type of `n`, `s.v`, `a[i]` where the object, of static storage, is one
    // that the program may change; null otherwise.
    static const Node* changeable_type(const Node& part) {
        const Node& e = *ast_helpers::peel_parens(&part);
        const Node* type = nullptr;
        if (e.kind == NodeKind::SubscriptExpr && !e.children.empty() && e.children[0]) {
            type = changeable_type(*e.children[0]);
            if (!type || type->kind != NodeKind::ArrayType || type->children.empty()) return nullptr;
            type = type->children[0].get();
        } else if (e.kind == NodeKind::MemberAccess) {
            if (e.punct_id != PunctuatorId::Dot || e.children.size() < 2 || !e.children[0]
                || !e.children[1]) return nullptr;
            type = changeable_type(*e.children[0]);
            const Scope* const members = type && type->resolved_decl
                ? class_scope_of(*type->resolved_decl) : nullptr;
            const auto* const found = members ? members->find_direct(e.children[1]->text) : nullptr;
            const Declaration* const d = found && found->size() == 1 ? found->front() : nullptr;
            if (!d || d->kind != DeclKind::Variable || d->is_static_member || !d->ast_node
                || d->ast_node->children.empty()) return nullptr;
            type = d->ast_node->children[0].get();
        } else {
            const Declaration* const d = declaration_of(e);
            if (!d || d->kind != DeclKind::Variable || d->is_constexpr || !d->owning_scope
                || (d->owning_scope->kind != ScopeKind::Namespace
                    && d->owning_scope->kind != ScopeKind::Global && !d->is_static_member))
                return nullptr;
            const Node* const vd = d->is_template && d->template_decl_node
                ? var_decl_from_template(*d->template_decl_node) : d->ast_node;
            if (!vd || vd->kind != NodeKind::VarDecl || vd->children.empty()
                || (d->is_template && has_modifier(d->template_decl_node, KeywordId::Constexpr)))
                return nullptr;
            type = vd->children[0].get();
        }
        return type && !type->is_dependent && !type_is_const_through_aliases(type)
            ? ast_helpers::peel_cv(type) : nullptr;
    }

    static bool is_changeable_object(const Node& e) {
        const Node* const type = changeable_type(e);
        return type && !is_array_through_aliases(type) && !is_class_through_aliases(type)
            && (type->kind == NodeKind::BuiltinType || type->kind == NodeKind::PointerType
                || type->kind == NodeKind::MemberPointerType
                || (type->kind != NodeKind::ReferenceType && type->resolved_decl));
    }

    // The class of the function object `f`: `F{}`, `f`.
    static const Declaration* class_of_object(const Node& f) {
        const Node* named = nullptr;
        if (f.kind == NodeKind::CallExpr && !f.children.empty()) {
            named = f.children[0].get();
        } else if (const Declaration* const d = declaration_of(f);
                   d && d->kind == DeclKind::Variable && !d->is_template && d->ast_node
                   && d->ast_node->kind == NodeKind::VarDecl && !d->ast_node->children.empty()) {
            named = ast_helpers::peel_cv(d->ast_node->children[0].get());
        }
        const Declaration* const cls = named ? declaration_of(*named) : nullptr;
        return cls && cls->kind == DeclKind::Type ? cls : nullptr;
    }

    // No constructor of the class, or not its destructor, is `constexpr`.
    static bool is_built_at_run_time(const Declaration& cls) {
        const Node* def = cls.ast_node;
        if (def && def->kind == NodeKind::TemplateDecl) def = class_decl_from_template(*def);
        if (!def || def->kind != NodeKind::ClassDecl) return false;
        bool plain = false;
        for (const auto& body : def->children) {
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const auto& c : body->children) {
                const Node* m = c.get();
                if (m && m->kind == NodeKind::TemplateDecl) m = template_wrapped_decl(*m);
                const bool constant = has_modifier(c.get(), KeywordId::Constexpr)
                    || has_modifier(c.get(), KeywordId::Consteval);
                while (m && m->kind == NodeKind::DeclModifierList && !m->children.empty())
                    m = m->children.back().get();
                if (!m) continue;
                const bool ends = m->kind == NodeKind::DtorDecl || m->kind == NodeKind::DtorDef;
                const bool starts = m->kind == NodeKind::CtorDecl || m->kind == NodeKind::CtorDef;
                if (m->kind == NodeKind::UsingDecl || (starts && constant)) return false;
                if (m->is_defaulted || m->is_deleted) continue;
                if (ends && !constant) return true;
                plain |= starts;
            }
        }
        return plain;
    }

    // `f`, called: a function without `constexpr`, or one whose body, up to its
    // first branch, does such a thing.
    bool runs_function(const Declaration& f) {
        if (f.kind == DeclKind::Type) return is_built_at_run_time(f);
        if (f.kind != DeclKind::Function) return false;
        const Node* def = f.ast_node;
        if (def && def->is_defaulted) return false;
        const bool constant = f.is_constexpr || f.is_consteval
            || (f.is_template && (has_modifier(f.template_decl_node, KeywordId::Constexpr)
                                  || has_modifier(f.template_decl_node, KeywordId::Consteval)));
        if (!constant) return !f.has_specialization;
        if (def && def->kind == NodeKind::TemplateDecl) def = template_wrapped_decl(*def);
        while (def && def->kind == NodeKind::DeclModifierList && !def->children.empty())
            def = def->children.back().get();
        if (!def || def->kind != NodeKind::FuncDef || f.has_specialization) return false;
        for (const auto& c : def->children)
            if (c && c->kind == NodeKind::Block) return runs_block(*c);
        return false;
    }

    bool runs_block(const Node& block) {
        const bool outer = in_body_;
        in_body_ = true;
        bool yes = false;
        for (const auto& s : block.children) {
            if (!s || yes) break;
            const Node* e = s.get();
            if (e->kind == NodeKind::VarDecl) {
                if (e->children.size() >= 3 && e->children[0]
                    && e->children[0]->kind != NodeKind::ReferenceType)
                    yes = runs(e->children[2].get());
            } else if (e->kind == NodeKind::ExprStmt || e->kind == NodeKind::ReturnStmt) {
                yes = !e->children.empty() && runs(e->children[0].get());
                if (e->kind == NodeKind::ReturnStmt) break;
            } else if (e->kind != NodeKind::EmptyStmt) {
                break;
            }
        }
        in_body_ = outer;
        return yes;
    }

    // Each of the functions a name may mean.
    template <class Declarations>
    bool all_run(const Declarations& found) {
        for (const Declaration* c : found)
            if (!c || c->kind != DeclKind::Function || !runs_function(*c)) return false;
        return !found.empty();
    }

    bool runs_call(const Node& call) {
        const Node* f = call.children.empty() || !call.children[0]
            ? nullptr : ast_helpers::peel_parens(call.children[0].get());
        if (!f) return false;
        if (f->kind == NodeKind::LambdaExpr) {
            for (const auto& c : f->children)
                if (c && c->kind == NodeKind::Block) return runs_block(*c);
            return false;
        }
        const bool of_object = f->kind == NodeKind::MemberAccess && f->children.size() >= 2;
        if (of_object && runs(f->children[0].get(), f->punct_id != PunctuatorId::Dot)) return true;
        const Node& name = of_object && f->children[1] ? *f->children[1] : *f;
        const std::vector<Declaration*>* found = nullptr;
        if (const Declaration* const cls = of_object ? nullptr : class_of_object(*f)) {
            const Scope* const members = class_scope_of(*cls);
            found = members ? members->find_direct("operator()") : nullptr;
            return found && all_run(*found);
        }
        const Declaration* d = call.resolved_decl ? call.resolved_decl : declaration_of(name);
        if (d) return runs_function(*d);
        if (of_object || !st_) return false;
        const Node* id = f->kind == NodeKind::TemplateId && !f->children.empty()
            ? f->children[0].get() : f;
        if (id && id->kind == NodeKind::QualifiedName && id->children.size() == 2
            && id->children[0] && id->children[1]) {
            const Declaration* cls = declaration_of(*id->children[0]);
            if (!cls || cls->is_dependent) return assume_;
            const Scope* members = cls->kind == DeclKind::Type ? class_scope_of(*cls) : nullptr;
            const Node* leaf = id->children[1]->kind == NodeKind::TemplateId
                ? id->children[1]->children[0].get() : id->children[1].get();
            found = members && leaf ? members->find_direct(leaf->text) : nullptr;
        } else if (id && id->kind == NodeKind::NameRef && scope_) {
            LookupRequest req;
            req.path = {id->text};
            req.from_scope = scope_;
            return all_run(lookup(*st_, req).candidates);
        }
        return found && all_run(*found);
    }

    bool runs_inner(const Node& e, bool value) {
        switch (e.kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
            return value && is_changeable_object(e);
        case NodeKind::MemberAccess:
        case NodeKind::SubscriptExpr:
            if (value && is_changeable_object(e)) return true;
            if (e.children.size() < 2) return false;
            return runs(e.children[0].get(), e.punct_id == PunctuatorId::Arrow)
                || (e.kind == NodeKind::SubscriptExpr && runs(e.children[1].get()));
        // Not evaluated, or evaluated somewhere else.
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::SizeofPack:
        case NodeKind::DecltypeExpr:
        case NodeKind::NoexceptExpr:
        case NodeKind::TypeidExpr:
        case NodeKind::RequiresExpr:
        case NodeKind::LambdaExpr:
            return false;
        case NodeKind::CallExpr:
            if (runs_call(e)) return true;
            // What a reference parameter names is not read.
            for (std::size_t i = 1; i < e.children.size(); ++i) {
                if (!e.children[i]) continue;
                for (const auto& a : e.children[i]->children)
                    if (runs(a.get(), e.children[0] && e.children[0]->kind == NodeKind::BuiltinType))
                        return true;
            }
            return false;
        case NodeKind::TernaryExpr:
            return e.children.size() == 3
                && (runs(e.children[0].get())
                    || (runs(e.children[1].get(), value) && runs(e.children[2].get(), value)));
        case NodeKind::CommaExpr:
            return e.children.size() == 2
                && (runs(e.children[0].get(), false) || runs(e.children[1].get(), value));
        case NodeKind::PostfixUnaryOp:
            return !e.children.empty() && e.children[0]
                && (is_changeable_object(*e.children[0]) || runs(e.children[0].get(), false));
        case NodeKind::UnaryOp:
            if (e.children.empty() || !e.children[0]) return false;
            if (e.punct_id == PunctuatorId::Amp) return runs(e.children[0].get(), false);
            return runs(e.children[0].get());
        case NodeKind::BinaryOp: {
            if (e.children.size() != 2) return false;
            const bool lazy = e.punct_id == PunctuatorId::LogicalAnd
                || e.punct_id == PunctuatorId::LogicalOr;
            return runs(e.children[0].get()) || (!lazy && runs(e.children[1].get()));
        }
        case NodeKind::CastExpr:
        case NodeKind::NamedCast: {
            if (e.children.size() != 2 || !e.children[0]) return false;
            const bool reads = value && e.children[0]->kind != NodeKind::ReferenceType;
            return runs(e.children[1].get(), reads);
        }
        case NodeKind::NewExpr:
            // A function may free what it allocates.
            return !in_body_;
        case NodeKind::InitList:
        case NodeKind::DesignatedInit:
            for (const auto& c : e.children)
                if (runs(c.get(), value)) return true;
            return false;
        default:
            return false;
        }
    }

    const SymbolTable* st_;
    Scope* scope_;
    bool assume_;
    bool in_body_ = false;
    int depth_ = 0;
};

const Node* constant_static_data_member_decl(const Node& body,
                                             std::size_t idx) {
    if (idx >= body.children.size() || !body.children[idx]) return nullptr;
    const Node& member = *body.children[idx];
    const Node* vd = static_data_member_decl(member);
    if (!vd) return nullptr;
    bool is_inline = false;
    for (const Node* probe = &member;
         probe && probe->kind == NodeKind::DeclModifierList
         && !probe->children.empty();
         probe = probe->children.back().get()) {
        for (const auto& kw : probe->children) {
            if (!kw || kw->kind != NodeKind::TokenKw) continue;
            if (kw->keyword_id == KeywordId::Constexpr) return vd;
            if (kw->keyword_id == KeywordId::Inline) is_inline = true;
        }
    }
    if (vd->children.size() >= 3
        && RunTimeInitializer(nullptr, nullptr).runs(vd->children[2].get())) return nullptr;
    if (!vd->children.empty()
        && type_is_const_through_aliases(vd->children[0].get())) {
        return vd;
    }
    for (std::size_t k = idx; k > 0; --k) {
        const Node* prev = body.children[k - 1].get();
        if (!prev || prev->kind != NodeKind::TokenKw) break;
        if (prev->keyword_id == KeywordId::Const) return vd;
    }
    const bool has_init = vd->children.size() >= 3 && vd->children[2];
    // [class.static.data]/4 — unless the initialiser is an out-of-line
    // definition the merge pass spliced into the class.
    if (has_init && !is_inline && !vd->is_out_of_line_static_def) return vd;
    return nullptr;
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

// A base may name a qualified alias or an alias chain. Follow the bound
// entity before the historical bare-name map; namespace-local aliases
// with the same leaf name must never borrow each other's target.
const Node* value_alias_base(const Node* base,
    const std::unordered_map<std::string_view, const Node*>* aliases) {
    for (int hop = 0; base && hop < 16; ++hop) {
        const Node* next = value_category::alias_hop_through_pin(base);
        if (!next && !base->resolved_decl
            && base->kind == NodeKind::QualifiedName
            && !base->children.empty() && base->children.back())
            next = value_category::alias_hop_through_pin(base->children.back().get());
        if (!next && base->kind == NodeKind::NameRef
            && !base->resolved_decl && aliases) {
            auto it = aliases->find(base->text);
            if (it != aliases->end()) next = it->second;
        }
        if (!next || next == base) return base;
        base = next;
    }
    return base;
}

bool standard_constant_template(const Node& head) {
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back())
        d = head.children.back()->resolved_decl;
    if (!d || (d->name != "bool_constant" && d->name != "integral_constant"))
        return false;
    const Scope* scope = d->owning_scope;
    return scope && scope->kind == ScopeKind::Namespace
        && scope->parent && scope->parent->kind == ScopeKind::Global
        && scope->ast_node && !scope->ast_node->children.empty()
        && scope->ast_node->children[0]
        && scope->ast_node->children[0]->text == "std";
}

bool declares_own_value(const Node& cd);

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
    // Own members hide inherited members, including the value shortcut.
    // Used by `integral_constant<T, V>` itself: not derived from
    // anyone, defines `value` directly in the class body.
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (std::size_t mi = 0; mi < c->children.size(); ++mi) {
            if (!c->children[mi]) continue;
            // Static data members only — a non-static `value` with a
            // default member initializer names a subobject, not a
            // constant (#581); and a CONSTANT one (#2058).
            const Node* probe = constant_static_data_member_decl(*c, mi);
            if (!probe) continue;

            if (probe->children.size() < 3) continue;
            const Node& name = *probe->children[1];
            if (name.kind != NodeKind::NameRef
                || name.text != "value") continue;
            return probe->children[2].get();
        }
        break;
    }
    if (declares_own_value(class_decl)) return nullptr;

    // Otherwise inspect inheritance from `bool_constant<EXPR>` /
    // `integral_constant<T, V>`. Take the last template arg. When
    // the base is `true_type` / `false_type` (or any other
    // alias-onto-bool_constant), peel one hop through the alias map
    // and try again. The peel only fires when the head's args reach
    // a concrete leaf — chains that bottom out at another alias
    // template are out of scope for this cheap fold.
    for (const auto& c : class_decl.children) {
        if (!c || c->kind != NodeKind::BaseSpec) continue;
        if (c->children.empty()) break;
        const Node* spec = value_alias_base(c->children[0].get(), type_aliases);
        if (!spec || spec->kind != NodeKind::TemplateId
            || spec->children.size() < 2) break;
        const Node& head = *spec->children[0];
        if (!standard_constant_template(head)) break;
        const Node& args = *spec->children[1];
        if (args.kind != NodeKind::TemplateArgList
            || args.children.empty()) break;
        return args.children.back().get();
    }

    return nullptr;
}

// If `class_decl` has a `using type = X;` (or `typedef T type;`) member
// directly in its body, return X. Used by the `Cls<args>::type` fold
// path (sibling of `extract_value_expr`).
const Node* extract_type_alias_target(const Node& class_decl,
                                      std::string_view alias_name = "type") {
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
                if (name.kind == NodeKind::NameRef && name.text == alias_name) {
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
        std::vector<NodePtr>& storage, const target::TargetInfo& ti,
        SymbolTable* st = nullptr);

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
const Node* class_template_decl_of(const Node& tid);   // below

bool nttp_arg_not_yet_a_value(
        const Node& primary_tdecl,
        const std::vector<const Node*>& requested,
        const std::function<bool(const Node&)>& fold_pending, const target::TargetInfo& ti);

// #2848 — the same question one level down, for a TYPE argument: a
// class template-id written inside it (`box<L<int>::n>` in `same<box<
// L<int>::n>, box<3>>`) whose own non-type argument is not a value yet.
// That argument decides which TYPE the outer argument is — `box<3>` —
// so a pick that compares types (`same<A, A>`) is undecided until it
// is a value, exactly as for a non-type slot of the pick itself.
bool nested_nttp_arg_not_yet_a_value(
        const Node& arg, const std::function<bool(const Node&)>& fold_pending,
        const target::TargetInfo& ti, int depth = 0) {
    if (depth > 8) return false;
    if (arg.kind == NodeKind::DecltypeExpr) return false;
    // #3167 — an array BOUND decides the type the same way
    // ([dcl.array]/1): `X<int[K<char>::n]>` is `X<int[2]>` only once the
    // member read is a value, which this very pass folds one level down
    // (the pick is pre-order). Until then the pick is undecided, never
    // the primary, and the evaluated copy (`evaluate_arg_copies`, whose
    // `fold_template_arg_constants` reduces the bound) is matched again.
    if (arg.kind == NodeKind::ArrayType && arg.children.size() >= 2
        && arg.children[1]
        && !semantics::is_template_arg_literal(*arg.children[1])
        && !semantics::fold_template_arg(*arg.children[1], ti)
        && fold_pending(*arg.children[1])) {
        return true;
    }
    if (arg.kind == NodeKind::TemplateId) {
        if (const Node* tdecl = class_template_decl_of(arg)) {
            std::vector<const Node*> inner;
            for (const auto& c : arg.children[1]->children) {
                inner.push_back(c.get());
            }
            if (nttp_arg_not_yet_a_value(*tdecl, inner, fold_pending, ti)) {
                return true;
            }
        }
    }
    for (const auto& c : arg.children) {
        if (c && nested_nttp_arg_not_yet_a_value(*c, fold_pending, ti,
                                                 depth + 1)) {
            return true;
        }
    }
    return false;
}

bool nttp_arg_not_yet_a_value(
        const Node& primary_tdecl,
        const std::vector<const Node*>& requested,
        const std::function<bool(const Node&)>& fold_pending, const target::TargetInfo& ti) {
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
        if (i >= params.children.size() && !(p && p->is_pack)) continue;
        if (p && p->kind == NodeKind::TemplateTypeParam
            && nested_nttp_arg_not_yet_a_value(*a, fold_pending, ti)) {
            return true;
        }
        if (!p || p->kind != NodeKind::TemplateNonTypeParam) continue;
        if (a->kind == NodeKind::PackExpansion) continue;
        if (semantics::is_template_arg_literal(*a)
            || a->kind == NodeKind::NullPtrLit) {
            continue;
        }
        if (semantics::fold_template_arg(*a, ti)) continue;
        // Only an argument a LATER fold of this pipeline will turn into
        // a value (a var-template reference, an intrinsic call) is
        // "undecided", and so is a constant of an instance, whose value
        // may be known a round later. Anything else (a local constexpr
        // name) never becomes a literal here, and declining would only
        // lose the answer the primary gave before — keep that behaviour
        // for it.
        if (!fold_pending(*a) && !instantiate_internal::names_constant_of_an_instance(*a)) continue;
        return true;
    }
    return false;
}

// A TYPE argument as a default that names its parameter must see it:
// through every pinned alias (`using L = long;`) and, given the symbol
// table, every alias-template id (`remove_cv_t<unsigned char>`) — the
// type the argument DENOTES ([dcl.typedef]/2, [temp.alias]/2). Bound as
// written, `bool = (sizeof(D) > 1)` / `bool = big<D>::value` /
// `int = kind_v<D>` read the alias spelling, which the scope-less
// constant folder cannot size or key, and the fold settled on the
// PRIMARY for `sel<L>` while the instantiator picked the partial
// specialisation (two answers to one question). Only the binding is
// reduced; the written argument stays what the pick matches.
const Node* alias_reduced_type_arg(const Node& arg,
                                   std::vector<NodePtr>& storage,
                                   SymbolTable* st) {
    const Node* t = &arg;
    for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            t = next;
            continue;
        }
        if (st && t->kind == NodeKind::TemplateId) {
            if (NodePtr reduced = try_reduce_alias_template_id(*t, *st)) {
                storage.push_back(std::move(reduced));
                t = storage.back().get();
                continue;
            }
        }
        break;
    }
    return t ? t : &arg;
}

void pad_requested_with_primary_defaults(
        std::vector<const Node*>& requested,
        const Node* primary_tdecl,
        std::vector<NodePtr>& storage, const target::TargetInfo& ti,
        SymbolTable* st) {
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
    std::size_t tpos = 0;
    for (const auto& pp : tpl.children) {
        if (!pp) continue;
        if (pp->kind != NodeKind::TemplateTypeParam
            && pp->kind != NodeKind::TemplateNonTypeParam
            && pp->kind != NodeKind::TemplateTemplateParam) {
            continue;
        }
        // [name, default] / [name] / [default] — the ONE shape rule.
        const Node* name = ast_helpers::template_param_name_node(*pp);
        const Node* def = ast_helpers::template_param_default(*pp);
        if (tpos < requested.size()) {
            if (name && requested[tpos]) {
                bound[name->text] =
                    pp->kind == NodeKind::TemplateTypeParam
                        ? alias_reduced_type_arg(*requested[tpos], storage, st)
                        : requested[tpos];
            }
        } else {
            if (!def) break;
            const Node* value = def;
            if (!bound.empty()) {
                SubstitutionResult sub =
                    substitute(*def, bound, SubstitutionPackMap{}, ti);
                if (sub.ok && sub.tree) {
                    if (NodePtr folded = semantics::fold_template_arg(*sub.tree, ti)) {
                        storage.push_back(std::move(folded));
                    } else {
                        storage.push_back(std::move(sub.tree));
                    }
                    value = storage.back().get();
                }
            } else if (NodePtr folded = semantics::fold_template_arg(*def, ti)) {
                storage.push_back(std::move(folded));
                value = storage.back().get();
            }
            requested.push_back(value);
            if (name) bound[name->text] = value;
        }
        ++tpos;
    }
}

const Declaration* alias_template_of(const Node& tid);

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
        const Node* base = value_alias_base(c->children[0].get(), &type_aliases);
        // `: flag<E>` with `template <bool B> using flag = constant<bool, B>;`.
        for (int hop = 0; base && hop < 16; ++hop) {
            const Declaration* const alias = alias_template_of(*base);
            if (!alias) break;
            base = value_alias_base(ast_helpers::alias_target_of(*alias->ast_node), &type_aliases);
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
//
// #3296 — filled by the collectors below and never written again: every
// fold reads it through a pointer to const, so folds over the same
// declarations can share one. What a fold changes is in `TargetMaps`.
struct CollectedMaps {
    // For the primary a redeclaration or a definition registered
    // (`member_definition_owner`); may be null.
    SymbolTable* st = nullptr;
    // The maps outlive the fold they were collected for: the walk marks
    // every node it visits (`NodeLiveTicket`).
    bool kept = false;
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
    // EVERY collected variable-template TemplateDecl of a bare name, in
    // walk order — class-scope members included, which share their
    // spelling with a namespace-scope template of the same name and so
    // never reach the first-wins lists above (#3024). Only the pin
    // match of `pick_var_template` reads it: a pin names one entity,
    // so no tie-break by spelling is needed.
    std::unordered_map<std::string_view, std::vector<const Node*>>
        var_templates_all;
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
    // #1673 — spellings `collect_type_aliases` saw on MORE than one
    // alias declaration: the first one in `type_aliases` is a guess
    // for those, and `alias_head_target` never answers with it.
    std::unordered_set<std::string_view> type_aliases_shared;
    // All class templates by leaf name, regardless of value-alias /
    // type-alias classification. Used by the generic-member fold
    // (`Tmpl<args>::scalar_member` where `scalar_member` is a
    // `static constexpr` field with a literal initialiser) so traits
    // like `std::ratio<3, 4>::num` can collapse to `3` at fold time.
    std::unordered_map<std::string_view, const Node*> class_templates;
    // #2058 (round 3, G1) — the maps above are FIRST-WINS by bare name,
    // so `my::is_integral` and `std::is_integral`, or `a::tr` and
    // `b::tr`, share one entry. These keep EVERY same-named primary
    // (all redeclarations, declaration order) and the classification of
    // each TemplateDecl, so `template_for_use` can answer with the
    // template a use's PIN names instead of whichever came first.
    std::unordered_map<std::string_view, std::vector<const Node*>>
        class_templates_all;
    std::unordered_map<std::string_view, std::vector<const Node*>>
        alias_templates_all;
    std::unordered_set<const Node*> value_alias_set;
    std::unordered_set<const Node*> type_alias_set;
    std::unordered_set<const Node*> class_member_alias_set;
    // #2058 — OUT-OF-LINE definitions of a class template's static data
    // members (`template<class T> const int Oo<T>::value = …;`), keyed
    // by the class template's DECLARATION (the pin on the definition's
    // own `Oo`, see `member_definition_owner`) and the member's name,
    // to the wrapping TemplateDecl — never by the bare spelling
    // `"Oo::value"`, which a same-named template in another namespace
    // shares (round 2, F4: `b::S<int>::v` read `a::S<T>::v`'s `= 1`).
    // Only the primary's own (its template-id spells exactly its
    // parameters, in order); the member fold reads one when the
    // in-class declaration has no initialiser.
    std::map<std::pair<const Declaration*, std::string>, const Node*>
        member_definitions;
    // EXPLICIT specialisations of one static data member
    // (`template <> const int C<char>::n = 4;`, [temp.expl.spec]/1),
    // keyed like `member_definitions`, to their VarDecls. The member
    // fold must read such a specialisation's value for `C<char>::n`,
    // never the template's. A qualifier with no pin is not filed (a
    // name alone cannot say WHICH template it is).
    std::map<std::pair<const Declaration*, std::string>,
             std::vector<const Node*>>
        member_specializations;
    // #3337 — the specialisations whose argument lists are spread over
    // SEVERAL template-ids: a static data member of a member class
    // template (`template <> template <> const int R<int>::In<char>::n =
    // 7;`), one of a class nested in an instance (`R<int>::P::n`), and
    // a member variable template (`R<int>::vt<long>`). Keyed by the
    // member's name alone, to their VarDecls: `pick_spread_member_
    // specialization` compares the whole qualified name.
    std::map<std::string, std::vector<const Node*>>
        spread_member_specializations;

    // False: no declaration a use could fold through.
    bool names_a_target() const {
        return !(var_templates.empty() && value_alias_classes.empty()
                 && type_alias_classes.empty() && alias_templates.empty()
                 && class_templates.empty());
    }
};

// How the place of an expression reads it (`reading_of`).
struct Reading {
    // A reference may be bound to what a name there names: `vt<int>`, `Traits<int>::k`
    // stay. Elsewhere they are read for their value.
    bool object = false;
    // It is converted to an arithmetic type: the object `C<4>()` of a class with a
    // constant `value` is that constant. Elsewhere it is an object.
    bool arithmetic = false;
};

// One fold's view of the collected maps, and the state it keeps while it
// runs.
struct TargetMaps {
    // T2 (#2300) — the target every fold this pass runs is computed on
    // (the folder's `EvalCtx`, `substitute`, the NTTP stamps): the
    // compilation's, from the SymbolTable the pass was given. Required —
    // a maps object is only built from one.
    TargetMaps(const target::TargetInfo& t,
               std::shared_ptr<const CollectedMaps> c)
        : ti(&t), collected(std::move(c)), st(collected->st) {}
    const target::TargetInfo* ti;
    // Owned together with whoever else reads the same collection: a
    // nested fold may make a cache drop it while this one still runs.
    std::shared_ptr<const CollectedMaps> collected;
    // Nodes displaced by an in-place rewrite that one of the collected
    // maps may still point at: `type_aliases` stores the target slot
    // of a `UsingAliasDecl`, and the alias fixpoint in `rewrite`
    // overwrites exactly that slot. Parking the old node here keeps
    // the map's pointer valid for the rest of the pass instead of
    // leaving it dangling (#377).
    mutable std::vector<NodePtr> retired;
    // Where the fold running now sits with respect to template
    // arguments, kept by `rewrite` for `keep_member_value_type`:
    //   - `template_arg_nesting` — the number of enclosing template
    //     argument lists (an evaluated copy of a pick's arguments and a
    //     non-type parameter's default included), reset by a nested
    //     body (a lambda's, a local class's);
    //   - `template_arg_slot` — the slot being folded IS one such
    //     argument (not an operand inside it);
    //   - `template_arg_param` — the declared type of the non-type
    //     parameter that argument binds; null when it is not known;
    //   - `template_arg_converted` — the slot is not a template argument
    //     but a value converted into part of a TYPE (see
    //     `value_slot_fixes_a_type`), which takes it the same way;
    //   - `next_arg_list` / `next_arg_params` — the argument list
    //     `rewrite` visits next and the parameter list it binds;
    //   - `alias_target_depth` — inside an alias declaration's target.
    mutable int template_arg_nesting = 0;
    mutable bool template_arg_slot = false;
    mutable const Node* template_arg_param = nullptr;
    mutable bool template_arg_converted = false;
    mutable const Node* next_arg_params = nullptr;
    mutable const Node* next_arg_list = nullptr;
    mutable bool next_arg_list_is_integer_seq = false;
    mutable int alias_target_depth = 0;
    // The ArgList `rewrite` visits next, when only the values in it are read.
    mutable const Node* read_for_value = nullptr;
    // How what `return` names in the function around it is read.
    mutable Reading returned;
    // The operator that the expression `rewrite` visits next, perhaps in parentheses,
    // is an operand of.
    mutable const Node* operator_of_slot = nullptr;
    // For each operator declared outside a class, the templates its parameters name.
    mutable std::shared_ptr<std::unordered_map<std::string_view, std::unordered_set<std::string_view>>> operators_of;
    // The names of the function templates of the program, once one is asked for.
    mutable std::shared_ptr<std::unordered_set<std::string_view>> function_templates;
    // #2058 (round 2, F2) — the `inline_depth` of the `rewrite` slot
    // whose fold is running: a pick's argument evaluation continues the
    // SAME #480 depth count (`rewrite(copy, maps, depth + 1)`) instead
    // of restarting it at 0, so nested evaluations add to one bound
    // rather than multiply theirs.
    mutable int cur_inline_depth = 0;
    // #2058 (round 2, F2) — picks whose argument evaluation already
    // answered `Undecided` or `Primary` in this pass, by
    // `pick_fingerprint` (the primary plus its requested arguments,
    // structurally, pins included). A recursive chain (`L<N>::v =
    // K<L<N-1>::v>::v`) meets every level's request once inside the
    // evaluation of the level above and again in the descent; asking
    // it afresh each time re-evaluated every level once per enclosing
    // level — exponential. A `Spec` answer is not kept: its bindings
    // live in the evaluated copies, and a decided slot is replaced, so
    // it is not met again.
    // A request still being evaluated is filed `InProgress`.
    //
    // #2058 (round 3, G2) — `Cut`: the evaluation, or one nested in it,
    // was CUT — by the #480 depth bound or by the per-slot retry cap
    // (`kMaxSlotRetries`), which a chain `L<N>::v = K<L<N-1>::v>::v`
    // reaches first (2 retries per level: an evaluation more than 512
    // levels deep stops part-way) — and its argument is still not a
    // value. Such a request gets the answer the pass gave before #2058
    // (`pre_2058_pick`), never "undecided": undecided, its slot was
    // left and the descent unrolled the arguments in place level after
    // level, a `K<K<K<…>::v>::v>::v` tower every later pick re-reduced
    // — exponential in the chain's height past the cut (44 levels:
    // 3.6 s, 48: > 150 s), where the prefix collapsed it linearly.
    //
    // #2058 (round 4, G1) — `Untrusted`: the evaluation met an unpinned
    // head it could not read (`untrusted_reads`); answered like `Cut`,
    // and met again it taints the enclosing evaluation the same way.
    enum class Settled { InProgress, Undecided, Primary, Cut, Untrusted };
    // What the values in a specialisation's own arguments are, by
    // `pick_fingerprint`; no list while being computed and where it is a guess.
    struct PatternValues {
        ArgumentValuesAnswer answer = ArgumentValuesAnswer::Guess;
        NodePtr list;
    };
    mutable std::unordered_map<std::string, PatternValues> pattern_values;
    // The type that an argument of a step of a chain names (`read_step_of_chain`), null while it names none: each step
    // asks for the same few.
    mutable std::unordered_map<std::string, NodePtr> step_arguments;
    mutable std::unordered_map<std::string, Settled> settled_picks;
    // #2058 (round 3, G2) — every CUT counted (a slot whose fold the
    // depth bound or the retry cap stopped, a pick answered past the
    // bound), so an evaluation can tell whether one happened inside it.
    mutable long bound_cuts = 0;
    // wave-d10 — the members (by their declared type, one node per
    // member of a template, shared by every specialization of it)
    // whose initializer's copy fold (`fold_member_reads_in_copy`) was
    // CUT. Such a fold is not used, and it is not tried again: a
    // recursive member (`R<N>::v = R<N-1>::v + 1`) would otherwise fold
    // its tail once in the copy and again in the descent at every
    // level, exponential in the #480 bound.
    mutable std::unordered_set<const Node*> member_copy_fold_cut;
    // How many base classes deep `try_inline_class_member` is reading
    // an inherited member (`inherited_member_read`), bounded like the
    // inline depth.
    mutable int inherited_read_depth = 0;
    // > 0 while `rewrite` is inside a template argument list (reset by
    // a nested body): the one position where an inherited member read
    // is folded, because there only its VALUE matters.
    mutable int template_arg_depth = 0;
    // Every pick answered "the primary" while an argument in a non-type
    // slot still wanted evaluation (a call the pass does not evaluate,
    // `cond<f(), …>`): a guess, counted so an evaluation that must not
    // rest on one can tell (`pick_specialization_for_fold`).
    mutable long guessed_primary_picks = 0;
    // The settled picks (`settled_picks`) whose Primary was such a guess.
    mutable std::unordered_set<std::string> guessed_primary_settled;
    // Set while a pick answers as the arguments are WRITTEN, ignoring a
    // guessed type match (`pick_specialization_for_fold`'s fallback).
    mutable bool ignore_type_guess = false;
    // #2058 (round 4, G1) — > 0 while a pick evaluates COPIES of its
    // arguments (`pick_specialization_for_fold`). Inside it an UNPINNED
    // head whose bare name names several templates is not read
    // (`unpinned_head_is_a_guess`) but counted in `untrusted_reads`:
    // every pick whose evaluation met one — directly or through a
    // nested pick (`Settled::Untrusted`) — answers as this pass did
    // before #2058 (`pre_2058_pick`), Spec match or not, so an enclosing
    // pick never decides on a value its nested pick only guessed.
    mutable int evaluating_pick_args = 0;
    mutable long untrusted_reads = 0;
    // #2171 — every pick ANSWERED on a cut (`pre_2058_pick` for a
    // `Settled::Cut` request): whatever an enclosing evaluation computed
    // after one rests on that answer, so it may not be continued.
    mutable long cut_picks = 0;
    // wave-d10 — the folds of member-read / variable-template SLOTS
    // already made in this pass (`rewrite`), by `slot_fold_key`: the
    // slot's request (structurally, pins included) plus the context its
    // fold depends on. A slot is filed only when it inlined, and either
    //   - its fold was CUT (`cut`): the #480 bound or the retry cap
    //     stopped it, or a copy fold inside it was cut. The same request
    //     met again at the same or a greater depth is left as written
    //     and counted as a cut: it would only cut again;
    //   - or it folded, with no cut, guess or untrusted read, to a
    //     constant of its own type (`slot_constant`), kept in `value`.
    // Without it a member or variable template whose value reads its
    // predecessor TWICE (`Q<N>::v = Q<N-1>::v + Q<N-1>::v + 1`) was
    // folded once per path to the base case: 2^N inlines, and with no
    // base case 2^64 — the #480 bound caps the depth, not the fan-out.
    struct SlotFold {
        bool cut = false;
        int depth = 0;
        NodePtr value;
    };
    mutable std::unordered_map<std::string, SlotFold> slot_folds;
    // The walk is in the operand of a `decltype`: a variable template's
    // specialisation there is asked for its type, which its initialiser does
    // not say (`infer_decltype_type` answers the name).
    mutable bool decltype_operand = false;
    // Optional SymbolTable handle used by the value-alias fold to
    // call `select_specialization`. Null disables the spec-picker
    // step — the fold then collapses through the primary template
    // directly, as the pre-spec-picker version of this pass did.
    SymbolTable* st = nullptr;
};

// The templates of a root in document order, each with the place it stands at.
struct TemplatesSeen {
    struct One {
        const Node* decl;
        const std::string* ns_prefix;
        bool in_class_body, in_decltype;
    };
    std::vector<One> all;
    std::deque<std::string> prefixes{std::string()};
};
struct PlaceSeen {
    const std::string* ns_prefix;
    bool in_class_body = false, in_decltype = false;
};

// First pass — type_aliases only. The class-template classifier
// needs these to peel `: true_type` / `: false_type` bases, so we
// build the alias map up-front before deciding which class
// templates are value-aliases.
//
// The one walk that visits EVERY node of the sources, so it also marks
// what the maps keep, take a key's spelling from or read to classify a
// declaration: the aliases and the templates of classes, variables and
// aliases (`kept_part`), without the functions in them. Anything else may
// change without a word to the maps: `vector<int>` in a parameter or a
// statement has its default arguments written into it at every request. So
// has the target of an alias at the first one (`using string =
// basic_string<char>`): `open_list`, its argument list, is not marked, the
// arguments in it are.
// This is the one walk over the whole tree: the templates are left in `seen`.
void collect_type_aliases(const Node& n, CollectedMaps& out, TemplatesSeen& seen, PlaceSeen place,
                          bool kept_part = false, const Node* open_list = nullptr) {
    if (n.kind == NodeKind::TemplateDecl) seen.all.push_back({&n, place.ns_prefix, place.in_class_body, place.in_decltype});
    if (n.kind == NodeKind::UsingAliasDecl
        || (n.kind == NodeKind::TemplateDecl
            && (var_decl_from_template(n) || alias_decl_from_template(n) || class_decl_from_template(n)))) kept_part = true;
    if (out.kept && kept_part && &n != open_list) n.live_ticket_.name_in_cache();
    switch (n.kind) {
        case NodeKind::FuncDecl: case NodeKind::FuncDef: case NodeKind::CtorDecl: case NodeKind::CtorDef:
        case NodeKind::LambdaExpr: case NodeKind::Block:
            kept_part = false;
            break;
        default:
            break;
    }
    if (n.kind == NodeKind::UsingAliasDecl && n.children.size() >= 2) {
        const Node& name = *n.children[0];
        const Node* target = n.children[1].get();
        // Register aliases whose target is a TemplateId (canonical
        // class-template shape) OR a QualifiedName that points to a
        // member alias (`using Sum = ratio_add<A,B>::type;`). The
        // QualifiedName form's downstream consumer (`Sum::num`)
        // re-inlines the member alias before doing its own member
        // lookup. CB-44.
        if (target && target->kind == NodeKind::TemplateId && target->children.size() >= 2)
            open_list = target->children[1].get();
        if (name.kind == NodeKind::NameRef
            && target
            && (target->kind == NodeKind::TemplateId
                || target->kind == NodeKind::QualifiedName)) {
            if (out.type_aliases.find(name.text) == out.type_aliases.end()) {
                out.type_aliases[name.text] = target;
            } else {
                out.type_aliases_shared.insert(name.text);
            }
        }
    }
    if (n.kind == NodeKind::ClassBody) place.in_class_body = true;
    // decltype observes the declared type/category, not an initializer
    // substituted for the named object (#2357).
    if (n.kind == NodeKind::DecltypeExpr) place.in_decltype = true;
    if (n.kind == NodeKind::NamespaceDecl && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !n.children[0]->text.empty()) {
        seen.prefixes.push_back(*place.ns_prefix + std::string(n.children[0]->text) + "::");
        place.ns_prefix = &seen.prefixes.back();
    }
    for (const auto& c : n.children) {
        if (c) collect_type_aliases(*c, out, seen, place, kept_part, open_list);
    }
}

// #2058 — the class template a declaration denotes, as ONE
// Declaration: a pin on a redeclaration or on the definition is mapped
// to the primary its TemplateDecl registered (`primary_for_template_
// decl`), so the definition's `Oo` and the use's `Oo` meet.
const Declaration* member_definition_owner(const Declaration* d,
                                           const SymbolTable* st) {
    if (d && d->template_decl_node && st) {
        if (const Declaration* p =
                st->primary_for_template_decl(d->template_decl_node)) {
            return p;
        }
    }
    return d;
}

// The template a template-id's head is PINNED to (a bare `S` or a
// qualified `b::S`), as the pin itself; null when the head carries no
// pin or the pin names no template.
const Declaration* pinned_template_decl(const Node& tid) {
    const Node* h = tid.children.empty() ? nullptr : tid.children[0].get();
    if (!h) return nullptr;
    const Declaration* d = h->resolved_decl;
    if (!d && h->kind == NodeKind::QualifiedName && !h->children.empty()
        && h->children.back()) {
        d = h->children.back()->resolved_decl;
    }
    return d && d->template_decl_node ? d : nullptr;
}

// #2058 (round 2, F4) — the class template a template-id's head is
// PINNED to (a bare `S` or a qualified `b::S`), as one Declaration;
// null when the head carries no pin.
const Declaration* pinned_class_template(const Node& tid,
                                         const SymbolTable* st) {
    const Declaration* d = pinned_template_decl(tid);
    return d ? member_definition_owner(d, st) : nullptr;
}

// #2058 — `template<class T> const int Oo<T>::value = INIT;`: file it
// under (the class template `Oo` its pin names, `value`) when the
// qualifier's arguments are exactly the declaration's own parameters,
// in order (the primary's member, not a partial specialisation's). An
// unpinned `Oo` is not filed: a name alone cannot say WHICH `Oo`.
void record_member_definition(const Node& tdecl, const Node& vd,
                              CollectedMaps& out) {
    if (vd.children.size() < 3 || !vd.children[1] || !vd.children[2]) return;
    const Node& qn = *vd.children[1];
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() != 2
        || !qn.children[0] || !qn.children[1]
        || qn.children[0]->kind != NodeKind::TemplateId
        || qn.children[1]->kind != NodeKind::NameRef) {
        return;
    }
    const Node& tid = *qn.children[0];
    if (tid.children.size() < 2 || !tid.children[0] || !tid.children[1]
        || tid.children[0]->kind != NodeKind::NameRef
        || tid.children[1]->kind != NodeKind::TemplateArgList
        || tdecl.children.empty() || !tdecl.children[0]
        || tdecl.children[0]->kind != NodeKind::TemplateParamList) {
        return;
    }
    const Node& params = *tdecl.children[0];
    const Node& args = *tid.children[1];
    if (params.children.size() != args.children.size()) return;
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        const Node* a = args.children[i].get();
        if (a && a->kind == NodeKind::PackExpansion && !a->children.empty()) {
            a = a->children[0].get();
        }
        const Node* pn = params.children[i]
            ? ast_helpers::template_param_name_node(*params.children[i])
            : nullptr;
        if (!a || !pn || a->kind != NodeKind::NameRef || a->text != pn->text) {
            return;
        }
    }
    const Declaration* owner =
        member_definition_owner(tid.children[0]->resolved_decl, out.st);
    if (!owner) return;
    out.member_definitions.emplace(
        std::make_pair(owner, std::string(qn.children[1]->text)), &tdecl);
}

// One component of a qualified name, whatever way the parser nests it:
// `ns::R<int>::In<char>::n` is `ns`, `R<int>`, `In<char>`, `n`.
struct PathStep {
    std::string_view name;
    const Node* node = nullptr;   // the NameRef that spells the name
    const Node* tid = nullptr;    // the TemplateId, for one with arguments
};

// False: a component that is neither a name nor a template-id.
bool path_steps(const Node& n, std::vector<PathStep>& out) {
    if (n.kind == NodeKind::NameRef) {
        out.push_back({n.text, &n, nullptr});
        return true;
    }
    if (n.kind == NodeKind::QualifiedName) {
        for (const auto& c : n.children) {
            if (!c || !path_steps(*c, out)) return false;
        }
        return !n.children.empty();
    }
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
        && n.children[0] && n.children[1]
        && n.children[1]->kind == NodeKind::TemplateArgList) {
        if (!path_steps(*n.children[0], out)) return false;
        out.back().tid = &n;
        return true;
    }
    return false;
}

// `template <> const int C<char>::n = 4;` — an explicit specialisation of
// ONE static data member of a class template: an empty template head
// over a VarDecl whose declarator is `<qualifier>::C<args>::n`. Filed
// under (the template `C`'s pin, `n`); see `member_specializations`.
void record_member_specialization(const Node& tdecl, const Node& vd,
                                  CollectedMaps& out) {
    if (tdecl.children.empty() || !tdecl.children[0]
        || tdecl.children[0]->kind != NodeKind::TemplateParamList
        || !tdecl.children[0]->children.empty()) {
        return;
    }
    if (vd.children.size() < 2 || !vd.children[1]) return;
    {
        // Whether the arguments sit in one template-id right before the
        // member's plain name, or are spread (the note at
        // `spread_member_specializations`).
        std::vector<PathStep> steps;
        if (!path_steps(*vd.children[1], steps) || steps.size() < 2) return;
        std::size_t ids = 0;
        for (const PathStep& step : steps) {
            if (step.tid) ++ids;
        }
        if (ids > 1 || (ids == 1 && !steps[steps.size() - 2].tid
                        && !steps.back().tid)) {
            out.spread_member_specializations[std::string(steps.back().name)]
                .push_back(&vd);
            return;
        }
    }
    const Node& qn = *vd.children[1];
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2
        || !qn.children.back()
        || qn.children.back()->kind != NodeKind::NameRef) {
        return;
    }
    const Node* tid = qn.children[qn.children.size() - 2].get();
    if (!tid || tid->kind != NodeKind::TemplateId || tid->children.empty()
        || !tid->children[0]) {
        return;
    }
    const Node* head = tid->children[0].get();
    const Declaration* d = head->resolved_decl;
    if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty()
        && head->children.back()) {
        d = head->children.back()->resolved_decl;
    }
    const Declaration* owner = member_definition_owner(d, out.st);
    if (!owner) return;
    out.member_specializations[std::make_pair(
        owner, std::string(qn.children.back()->text))].push_back(&vd);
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
void collect_template(const Node& n, CollectedMaps& out, bool in_class_body,
                      const std::string& ns_prefix) {
    if (const Node* vd = var_decl_from_template(n)) {
        record_member_definition(n, *vd, out);
        record_member_specialization(n, *vd, out);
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
            out.var_templates_all[nm].push_back(&n);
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
            if (!nm.empty()) {   // #2058 G1 — every one, see TargetMaps
                out.alias_templates_all[nm].push_back(&n);
                if (in_class_body) out.class_member_alias_set.insert(&n);
            }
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
        if (!class_decl_name(*cd).empty()) {   // #2058 G1
            out.class_templates_all[class_decl_name(*cd)].push_back(&n);
        }
        if (extract_value_expr(*cd, &out.type_aliases)) {
            out.value_alias_set.insert(&n);   // #2058 G1
            std::string_view nm = class_decl_name(*cd);
            if (!nm.empty()
                && out.value_alias_classes.find(nm)
                    == out.value_alias_classes.end()) {
                out.value_alias_classes[nm] = &n;
            }
        }
        if (extract_type_alias_target(*cd)) {
            out.type_alias_set.insert(&n);   // #2058 G1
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

// Of `templates`, those whose direct base is itself a registered
// value-alias class template (transitively). Runs to fixpoint so a
// chain `A : B<…>; B : C<…>; C : bool_constant<…>;` registers all
// three.
void collect_indirect_value_aliases(const std::vector<const Node*>& templates,
                                    CollectedMaps& out, bool& changed) {
    for (const Node* t : templates) {
        const Node* cd = class_decl_from_template(*t);
        std::string_view nm = class_decl_name(*cd);
        // #2058 (round 3, G1) — every same-named template is
        // classified on its own (`value_alias_set`); the bare-name
        // map stays first-wins and alone drives `changed`.
        if (nm.empty() || out.value_alias_set.count(t)) continue;
        std::string_view base_name =
            class_decl_base_template_name(*cd, out.type_aliases);
        if (base_name.empty()
            || !(out.value_alias_classes.count(base_name)
                 || base_name == "bool_constant"
                 || base_name == "integral_constant")) {
            continue;
        }
        out.value_alias_set.insert(t);
        if (out.value_alias_classes.find(nm) == out.value_alias_classes.end()) {
            out.value_alias_classes[nm] = t;
            changed = true;
        }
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

// #2058 (round 3, G1) — the ONE answer to "which class template does
// this use's head denote" for every bare-name map read of the fold
// (#1052): the value-alias fold (`::value`), the type-alias fold
// (`::type`) and the generic member fold. The maps are first-wins by
// bare name, so `my::is_integral<int>::value` read `std::is_integral`
// (declared first by `<type_traits>`) and, once the NTTP pick
// evaluates its arguments first, fed that answer into the pick
// (`K<is_integral<int>::value>` took `K<true>`). The head's PIN is the
// resolver's scope-correct answer and decides:
//   - no pin → `mapped`, the map's entry (one-sided: the bare read the
//     fold always made);
//   - pinned to `mapped`'s own template → `mapped`;
//   - pinned to ANOTHER same-named template → its redeclaration of
//     `kind` (null `kind`: any; one with a class body preferred), or
//     null when it is not of that kind — another template's body is
//     never read;
//   - pinned to a template none of the collected ones is → its own
//     TemplateDecl when `kind` is null and it has a class body (the
//     member fold, round 2's F4), else null.
bool class_template_has_body(const Node* tdecl) {
    const Node* cd = (tdecl && tdecl->kind == NodeKind::TemplateDecl)
        ? class_decl_from_template(*tdecl) : nullptr;
    if (!cd) return false;
    for (const auto& c : cd->children) {
        if (c && c->kind == NodeKind::ClassBody) return true;
    }
    return false;
}
// #2058 (round 4, G1) — does the bare name `nm` name more than one
// template a map read could reach — class templates (distinct
// primaries: redeclarations of one count once) and alias templates
// together? Then the first-wins map entry is only a guess for a use
// whose head carries no pin.
bool names_several_templates(std::string_view nm, const TargetMaps& maps) {
    const void* first = nullptr;
    auto several = [&](const void* key) {
        if (!first) { first = key; return false; }
        return key != first;
    };
    if (auto it = maps.collected->class_templates_all.find(nm);
        it != maps.collected->class_templates_all.end() && maps.st) {
        for (const Node* cand : it->second) {
            const Declaration* d = member_definition_owner(
                maps.st->primary_for_template_decl(cand), maps.st);
            if (several(d ? static_cast<const void*>(d)
                          : static_cast<const void*>(cand))) {
                return true;
            }
        }
    }
    if (auto it = maps.collected->alias_templates_all.find(nm);
        it != maps.collected->alias_templates_all.end()) {
        for (const Node* cand : it->second) {
            if (several(cand)) return true;
        }
    }
    return false;
}
// #2058 (round 4, G1) — the ONE rule for an UNPINNED head met while a
// pick evaluates its arguments: when its bare name names several
// templates, it is not read (true) and the evaluation is marked
// untrusted, so the pick answers as before #2058 (`pre_2058_pick`).
// A member template named THROUGH a class-template instance
// (`O<int>::tr<int>`, `D::tr<int>` with `D : O<int>`) is such a head:
// the resolver leaves `tr` unpinned, and the first-wins map entry is
// whichever `tr` came first (a namespace-scope `a::tr`).
bool unpinned_head_is_a_guess(std::string_view nm, const TargetMaps& maps) {
    if (maps.evaluating_pick_args <= 0 || !names_several_templates(nm, maps)) {
        return false;
    }
    ++maps.untrusted_reads;
    return true;
}
const Declaration* member_class_template_of(const Node& tid,
                                            const TargetMaps& maps);  // below
bool class_body_declares(const Node& cd, std::string_view name);  // below
bool is_primary_specialization(const Node& tdecl, const Node& args,
                               const TargetMaps& maps);           // below
// `Out<int*>::template M<…>` where a specialisation of `Out` declares an `M`
// too: `pinned`, the `M` found so far (or null), may be the primary's while
// the class is another. True unless the class is proven to be the primary's.
bool member_of_specialized_class(const Node& tid, const Declaration* pinned,
                                 const TargetMaps& maps) {
    if (!maps.st || tid.children.empty() || !tid.children[0]
        || tid.children[0]->kind != NodeKind::QualifiedName
        || tid.children[0]->children.size() < 2) {
        return false;
    }
    const auto& path = tid.children[0]->children;
    const Node* cls = path[path.size() - 2].get();
    if (!cls || cls->kind != NodeKind::TemplateId) return false;
    const Declaration* d = pinned_class_template(*cls, maps.st);
    if (!d || !d->template_decl_node
        || (pinned && (!pinned->owning_scope
                       || pinned->owning_scope->owning_decl != d))) {
        return false;
    }
    for (const Declaration* spec : maps.st->specializations_of(d)) {
        const Node* body = spec && spec->ast_node
            ? class_decl_from_spec_or_template(*spec->ast_node) : nullptr;
        if (body && class_body_declares(*body, template_id_name(tid))) {
            return !is_primary_specialization(*d->template_decl_node,
                                              *cls->children[1], maps);
        }
    }
    return false;
}
const Node* class_template_for_use(
        const Node& tid, const Node* mapped, const TargetMaps& maps,
        const std::unordered_set<const Node*>* kind) {
    const Declaration* pinned = pinned_class_template(tid, maps.st);
    if (!pinned) pinned = member_class_template_of(tid, maps);
    if ((!pinned && names_member_of_parameter(tid))
        || member_of_specialized_class(tid, pinned, maps)) {
        return nullptr;
    }
    if (!pinned && unpinned_head_is_a_guess(template_id_name(tid), maps)) {
        return nullptr;   // #2058 (round 4, G1) — a guess decides no pick
    }
    // A name the enclosing template's instances resolve: `tr<U>::value`
    // inside `O`, `tr` a member of `O` and a template of a namespace.
    if (!pinned && tid.children[0] && tid.children[0]->is_dependent
        && names_several_templates(template_id_name(tid), maps)) {
        return nullptr;
    }
    if (!pinned || !maps.st) return mapped;
    auto owner = [&](const Node* tdecl) -> const Declaration* {
        return tdecl ? member_definition_owner(
                           maps.st->primary_for_template_decl(tdecl), maps.st)
                     : nullptr;
    };
    if (mapped && owner(mapped) == pinned && class_template_has_body(mapped)) return mapped;
    const Node* pick = nullptr;
    bool found = false;
    if (auto it = maps.collected->class_templates_all.find(template_id_name(tid));
        it != maps.collected->class_templates_all.end()) {
        for (const Node* cand : it->second) {
            if (owner(cand) != pinned) continue;
            found = true;
            if (kind && !kind->count(cand)) continue;
            if (!pick || (!class_template_has_body(pick)
                          && class_template_has_body(cand))) {
                pick = cand;
            }
        }
    }
    if (found) return pick;
    if (kind) return nullptr;
    const Node* ptd = pinned->template_decl_node;
    return class_template_has_body(ptd) ? ptd : nullptr;
}
// The `::value` fold's class template (a value-alias class), through
// `class_template_for_use`; null when the use denotes none.
const Node* value_alias_template_for_use(const Node& tid,
                                         const TargetMaps& maps) {
    auto it = maps.collected->value_alias_classes.find(template_id_name(tid));
    if (it == maps.collected->value_alias_classes.end()) return nullptr;
    return class_template_for_use(tid, it->second, maps,
                                  &maps.collected->value_alias_set);
}
// The `::type` fold's class template: one carrying `using type = X;`,
// else any class template (CB-52 / CB-53: an empty primary whose
// specialisations carry the alias), through `class_template_for_use`.
const Node* type_alias_template_for_use(const Node& tid,
                                        const TargetMaps& maps) {
    std::string_view nm = template_id_name(tid);
    if (auto it = maps.collected->type_alias_classes.find(nm);
        it != maps.collected->type_alias_classes.end()) {
        if (const Node* t = class_template_for_use(tid, it->second, maps,
                                                   &maps.collected->type_alias_set)) {
            return t;
        }
    }
    auto cit = maps.collected->class_templates.find(nm);
    if (cit == maps.collected->class_templates.end()) return nullptr;
    return class_template_for_use(tid, cit->second, maps, nullptr);
}

// #2033 / #2058 — the ONE "not a value yet" answer for an argument in
// a non-type position (`nttp_arg_not_yet_a_value`): does `a` hold
// something a fold of this pipeline that runs BEFORE the instantiator
// still turns into a value?
//   (1) a variable-template reference (`is_same_v<int, double>`,
//       folded by this pass);
//   (2) an intrinsic call (`__is_same(int, double)`, folded by
//       `fold_intrinsics`);
//   (3) a static data member or an enumerator of a class-template
//       SPECIALISATION — a qualified name whose owner is a template-id
//       (`narrow<double, double>::value`, `cond<B, T, F>::type::v`) or
//       an alias of one: its value is the member's initialiser in the
//       specialisation the arguments SELECT ([temp.spec]/4), which this
//       pass's own member folds (`try_inline_value_alias` /
//       `try_inline_class_member`) or, for an enumerator, the
//       instantiator's key evaluate. As written it is not a value, so
//       matching it against the specialisations' value patterns proves
//       nothing and the primary is not the answer.
// A CALL is not looked into past its arguments: `Sf<int>::f()` and
// `is8<int>()` are constexpr calls only the backend-aware second wave
// evaluates, after this decision is long made, and declining such a
// slot leaves a name nothing before it can resolve. They keep the
// primary as before (a gap of its own, not this predicate's).
// `class_member_reads` false: (1) and (2) only, the calls walked whole —
// the pre-#2058 rule a CUT pick answers by (`pre_2058_pick`).
bool any_dependent_name_ref(const Node& n);  // defined below
using ast_helpers::holds_call;

bool names_class(const Node* type);   // below

bool arg_has_pending_fold(const Node& a, const TargetMaps& maps,
                          bool class_member_reads = true) {
    if (a.kind == NodeKind::TemplateId
        && maps.collected->var_templates.count(template_id_name(a)) != 0) {
        return true;
    }
    if (a.kind == NodeKind::CallExpr && !a.children.empty()
        && a.children[0] && a.children[0]->kind == NodeKind::NameRef
        && a.children[0]->text.size() > 2
        && a.children[0]->text[0] == '_' && a.children[0]->text[1] == '_') {
        return true;
    }
    // (4) the size or the alignment of a class, which the layout answers
    // (`K<sizeof(S) == 16>`): in the evaluated copies when `S` is complete,
    // after the instantiator when it is an instance to be made.
    if ((a.kind == NodeKind::SizeofType || a.kind == NodeKind::SizeofExpr)
        && !any_dependent_name_ref(a) && !fold_template_arg(a, *maps.ti)) {
        return true;
    }
    // (6) a constant whose initializer calls a function that has yet to be chosen: `constexpr bool n =
    // narrow('a');` of a template. The fold after the instantiator knows the value.
    if (class_member_reads && a.kind == NodeKind::NameRef && a.resolved_decl) {
        const Declaration& d = *a.resolved_decl;
        if (d.kind == DeclKind::Variable && (d.is_constexpr || const_with_initializer(d)) && d.ast_node
            && d.ast_node->kind == NodeKind::VarDecl && d.ast_node->children.size() >= 3 && d.ast_node->children[2]
            && holds_call(*d.ast_node->children[2]) && !names_class(d.ast_node->children[0].get())   // an object: its name is the value
            && !fold_template_arg(a, *maps.ti)) return true;
    }
    // (5) a member of a base class that is an instance to be made: `f` or
    // `D::f` for `struct D : B<int>`. The resolver binds the bare name then.
    if (class_member_reads && a.kind == NodeKind::NameRef && !a.resolved_decl
        && !a.is_dependent) {
        return true;
    }
    if (class_member_reads && maps.st && a.kind == NodeKind::QualifiedName
        && a.children.size() >= 2 && a.children.back()) {
        const Node* owner = a.children[a.children.size() - 2].get();
        const Declaration* cls = owner ? owner->resolved_decl : nullptr;
        bool unknown = false;
        if (cls && cls->kind == DeclKind::Type
            && (uninstantiated_base_member(*maps.st, cls, a.children.back()->text, &unknown)
                || (unknown && !a.children.back()->resolved_decl))) {
            return true;
        }
    }
    if (class_member_reads
        && a.kind == NodeKind::QualifiedName && a.children.size() >= 2) {
        // `B::value` with `std::false_type` for `B` is a qualified name in a qualified name.
        const std::function<bool(const Node&)> names_specialization = [&](const Node& owner) {
            if (owner.kind == NodeKind::QualifiedName)
                return std::any_of(owner.children.begin(), owner.children.end(),
                                   [&](const NodePtr& c) { return c && names_specialization(*c); });
            if (owner.kind != NodeKind::NameRef) return owner.kind == NodeKind::TemplateId;
            const auto it = maps.collected->type_aliases.find(owner.text);
            return it != maps.collected->type_aliases.end() && it->second
                && (it->second->kind == NodeKind::TemplateId || it->second->kind == NodeKind::QualifiedName);
        };
        for (std::size_t k = 0; k + 1 < a.children.size(); ++k)
            if (a.children[k] && names_specialization(*a.children[k])) return true;
    }
    const std::size_t first = (class_member_reads
                               && a.kind == NodeKind::CallExpr)
                                  ? 1 : 0;   // a call: its arguments only
    // A name that is part of a qualified name, the head of a template-id or a
    // member's is no read of its own.
    const bool names_only = a.kind == NodeKind::QualifiedName
        || a.kind == NodeKind::TemplateId || a.kind == NodeKind::MemberAccess;
    for (std::size_t k = first; k < a.children.size(); ++k) {
        if (names_only && a.children[k] && a.children[k]->kind == NodeKind::NameRef
            && (a.kind != NodeKind::MemberAccess || k > 0)) continue;
        if (a.children[k]
            && arg_has_pending_fold(*a.children[k], maps,
                                    class_member_reads)) {
            return true;
        }
    }
    return false;
}

// #2058 — the ONE specialisation pick of this pass, shared by the
// value-alias (`Cls<args>::value`), type-alias (`Cls<args>::type`),
// class-member (`Cls<args>::m`) and variable-template (`v<args>`)
// folds. Three answers: a specialisation matched (`Spec`, its bindings
// in `spec_match`); none matched and every argument is decided
// (`Primary`); none matched while an argument in a non-type position is
// still not a value (`Undecided` — never the primary: a value pattern
// such as `cond<false, T, F>` or `K<0>` cannot match an unevaluated
// argument, and the caller leaves the slot to the instantiator).
//
// EVALUATE FIRST. This walk is pre-order: the slot `K<narrow<double,
// double>::value>::v` is reached BEFORE its own argument, which this
// very pass folds to `false` one level down — and a defaulted
// argument the pick pads in (`bool = is_enum<S>::value`) is reached by
// no walk at all. So when the arguments as written decide nothing, a
// COPY of them (the padded defaults included) goes through the folds
// the pipeline would give them before the instantiator — intrinsics,
// this pass, intrinsics again for what the member folds exposed, the
// constant folder — and the pick is asked again on the values. The
// copies are parked in `pad_storage`: a specialisation's bindings
// borrow from them.
void rewrite(Node& n, const TargetMaps& maps, int inline_depth,
             const std::string& ns_prefix, Reading outer = {});
constexpr int kMaxInlineDepth = 1024;   // #480 — see `rewrite`; two for each
                                        // level of `L<N>::v = K<L<N-1>::v>::v`
constexpr int kMaxEvalRounds = 32;    // #2171 — see `pick_specialization_for_fold`
enum class FoldSpecPick { Primary, Spec, Undecided };

// `int(char) noexcept` and `int(char)`, `int (C::*)() volatile` and `int
// (C::*)()` are two types ([dcl.fct]/13) that differ in a flag alone.
void append_function_qualifiers(const Node& n, std::string& out) {
    if (n.is_noexcept) out += 'N';
    if (n.is_volatile_method) out += 'V';
}

// #2058 (round 2, F2) — a structural fingerprint of one pick request:
// the primary's identity and every requested argument's shape, text,
// literal value and pin. Two requests with the same fingerprint are
// answered the same way by one pass (same maps, same arguments).
void append_pick_fingerprint(const Node& n, std::string& out) {
    // In bytes, by one append: a compilation makes these keys for some million nodes.
    // Of fixed widths: with pointers of four bytes (wasm32) a pointer before the value would leave a hole.
    struct Values {
        std::uint64_t pin;
        std::int64_t value;
        std::uint64_t text_size;
        std::int32_t kind, keyword, punct, modifiers;
    } const values{reinterpret_cast<std::uintptr_t>(n.resolved_decl), n.int_value, n.text.size(), static_cast<int>(n.kind),
                   static_cast<int>(n.keyword_id), static_cast<int>(n.punct_id),
                   static_cast<int>(n.type_modifiers) | static_cast<int>(n.int_literal_form) << 8};   // (`short(5)`, `(unsigned short)5`)
    static_assert(sizeof(Values) == 40, "no padding, which would differ in equal keys");
    out.append(reinterpret_cast<const char*>(&values), sizeof values);
    out.append(n.text.data(), n.text.size());
    ast_helpers::append_function_type_flags(n, out);
    // `decltype((v))` is `const int&` in a `[=]` lambda and `int&` outside.
    if (n.kind == NodeKind::DecltypeExpr && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::ParenExpr)
        out += '@' + std::to_string(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope));
    append_function_qualifiers(n, out);
    out += n.is_dependent ? "d(" : "(";
    for (const auto& c : n.children) {
        if (c) append_pick_fingerprint(*c, out);
        else out += '-';
        out += ',';
    }
    out += ')';
}
std::string pick_fingerprint(const Node& primary_tdecl,
                             const std::vector<const Node*>& requested) {
    std::string out =
        std::to_string(reinterpret_cast<std::uintptr_t>(&primary_tdecl));
    out += '<';
    for (const Node* r : requested) {
        if (r) append_pick_fingerprint(*r, out);
        else out += '-';
        out += ';';
    }
    out += '>';
    return out;
}
enum class HeadPin {
    Done,
    Waits,   // the class is not known yet; the name has one meaning
    Guess,   // as `Waits`, and the bare name names several templates
};
bool nested_nttp_arg_wants_evaluation(const Node& arg, const target::TargetInfo& ti,
                                      int depth = 0);   // below
HeadPin pin_member_template_heads(Node& n, const TargetMaps& maps,
                                  std::vector<Node*>* pinned = nullptr,
                                  bool path_only = false);   // below
bool names_member_template_head(const Node& n, bool path_only = false);
// #2058 / #2171 — THE evaluation of a pick's argument copies (`holder`,
// a TemplateArgList owned by the caller): intrinsics, this pass,
// intrinsics again for what the member folds exposed, the constant
// folder — INSIDE the pick-argument context (`evaluating_pick_args`:
// an unpinned head naming several templates is not read but counted in
// `untrusted_reads`), at the caller's #480 depth. The caller reads the
// counters (`untrusted_reads`, `bound_cuts`, `cut_picks`) around it.
void evaluate_arg_copies(
        const TargetMaps& maps, Node& holder, const Node* params, int depth,
        const std::function<bool(const std::vector<const Node*>&)>&
            not_yet_a_value) {
    // #2171 — the OUTERMOST evaluation continues from where a cut
    // stopped it, as the pipeline's repeated passes continue a WRITTEN
    // argument's fold in the live tree (`K<L<100>::v>::t` written in
    // `main` folds over several passes; the same argument substituted
    // out of an alias template at key / lowering time has only this
    // evaluation). Only a cut that LEFT a slot unfolded is continued:
    // once a pick inside was answered on a cut (`cut_picks`) or a head
    // was not read (`untrusted_reads`), what the copy holds rests on
    // that answer and the caller's cut answer stands. Each round is
    // bounded like the first (the #480 depth, the slot retry cap), so
    // the cost stays linear in the chain; at most `kMaxEvalRounds`.
    const bool outermost = maps.evaluating_pick_args == 0;
    const long untrusted_before = maps.untrusted_reads;
    const long cut_picks_before = maps.cut_picks;
    std::string round_signature;
    // `S<int>::t` with `template<class T, int N = f(A<char>::v)> struct S`:
    // the value to compute is not written.
    for (NodePtr& c : holder.children) {
        if (!c || nested_nttp_arg_wants_evaluation(*c, *maps.ti)) continue;
        NodePtr full = complete_defaulted_template_args(*c, *maps.ti);
        if (full && nested_nttp_arg_wants_evaluation(*full, *maps.ti)) c = std::move(full);
    }
    if (maps.st) (void)pin_member_template_heads(holder, maps);
    for (int round = 0;; ++round) {
        const long round_cuts = maps.bound_cuts;
        ++maps.evaluating_pick_args;   // #2058 (round 4, G1)
        if (maps.st) fold_concept_id_args(holder, *maps.st);   // `If<Ptr<C>, int, long>::type`, behind a member alias
        fold_intrinsics(holder, *maps.st);
        maps.next_arg_list = &holder;     // the holder binds `params`
        maps.next_arg_params = params;
        rewrite(holder, maps, depth + 1, std::string());
        maps.cur_inline_depth = depth;
        fold_intrinsics(holder, *maps.st);
        if (maps.st) fold_template_arg_constants(holder, *maps.st);
        else fold_template_arg_constants(holder, *maps.ti);
        --maps.evaluating_pick_args;
        if (!outermost || round + 1 >= kMaxEvalRounds
            || maps.bound_cuts == round_cuts
            || maps.cut_picks != cut_picks_before
            || maps.untrusted_reads != untrusted_before) {
            break;
        }
        std::vector<const Node*> so_far;
        std::string sig;
        for (const auto& c : holder.children) {
            so_far.push_back(c.get());
            if (c) append_pick_fingerprint(*c, sig);
            sig += ';';
        }
        if (!not_yet_a_value(so_far) || sig == round_signature) break;
        round_signature = std::move(sig);
    }
}

// #2172 — true when an argument in a non-type slot of `primary_tdecl`
// still WANTS evaluation (`nttp_arg_wants_evaluation`, the #2171
// predicate: concrete, not a literal, not foldable) — the stricter
// question than this pass's `not_yet_a_value`, which keeps the primary
// for a call or a member it never inlines.
bool some_nttp_arg_wants_evaluation(const Node& primary_tdecl,
                                    const std::vector<const Node*>& req, const target::TargetInfo& ti) {
    if (primary_tdecl.kind != NodeKind::TemplateDecl
        || primary_tdecl.children.empty() || !primary_tdecl.children[0]
        || primary_tdecl.children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const Node& params = *primary_tdecl.children[0];
    for (std::size_t i = 0; i < req.size(); ++i) {
        // `bool(T::value)` that was parsed as the type of a function has no value, either.
        if (req[i] && (nttp_arg_wants_evaluation(*req[i], params, i, ti)
                       || (req[i]->kind == NodeKind::FunctionType && binds_non_type_parameter(&primary_tdecl, i)))) {
            return true;
        }
    }
    return false;
}

bool any_dependent_name_ref(const Node& n);  // defined below

// The alias template `tid` names, or null.
const Declaration* alias_template_of(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2 || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
        d = head.children.back()->resolved_decl;
    return d && d->template_decl_node && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl
        ? d : nullptr;
}

bool mentions_alias_template(const Node& n, const SymbolTable& st) {
    if ((alias_template_of(n) || member_alias_template_of_class_template(n, st))) return true;
    for (const auto& c : n.children)
        if (c && mentions_alias_template(*c, st)) return true;
    return false;
}

bool names_template_id(const Node& n) {
    if (n.kind == NodeKind::TemplateId) return true;
    for (const auto& c : n.children)
        if (c && names_template_id(*c)) return true;
    return false;
}

// The class a path names; an instance is made for it where one can be. The
// steps after the first may name plain classes: `O<int>::B`.
const Declaration* class_of_path(const Node& path, SymbolTable& st) {
    // Step by step through a template-id: the whole path may find the `B` of
    // the template, whose parameters have no value.
    const bool steps = path.kind == NodeKind::QualifiedName && path.children.size() >= 2
        && path.children.back() && path.children.back()->kind == NodeKind::NameRef
        && names_template_id(path);
    if (!steps) {
        if (const Declaration* d = class_instance_for_layout(path, st)) return d;
        // A declaration with no scope is the bare name `O` of some instance,
        // not of this one.
        const Declaration* d = class_decl_for_type(path, st, nullptr, st.instance_registry());
        return d && !d->is_template && d->introduced_scope ? d : nullptr;
    }
    NodePtr outer = deep_copy(path);
    outer->children.pop_back();
    if (outer->children.size() == 1) outer = std::move(outer->children[0]);
    if (!outer) return nullptr;
    const Declaration* const cls = class_of_path(*outer, st);
    const Scope* members = cls ? cls->introduced_scope : nullptr;
    if (cls && !members && cls->ast_node) members = st.scope_for(cls->ast_node);
    const auto* found = members ? members->find_direct(path.children.back()->text) : nullptr;
    if (!found) return nullptr;
    for (const Declaration* m : *found)
        if (m && m->kind == DeclKind::Type && !m->is_template && m->ast_node
            && m->ast_node->kind == NodeKind::ClassDecl) return m;
    return nullptr;
}

// The member class or alias template `name` of `cls` or of one of its bases.
const Declaration* member_type_template(const Declaration& cls, std::string_view name,
                                         SymbolTable& st, int depth = 0) {
    if (depth > 16) return nullptr;
    // An instance also has a declaration under its bare name, with no scope.
    const Scope* members = cls.introduced_scope;
    if (!members && cls.ast_node) members = st.scope_for(cls.ast_node);
    if (members) {
        if (const auto* found = members->find_direct(name)) {
            for (const Declaration* d : *found)
                if (d && d->kind == DeclKind::Type && d->template_decl_node) return d;
            return nullptr;   // hidden by another member
        }
    }
    // By the written name: `bases` holds the template itself for a base that
    // was no instance yet.
    if (cls.ast_node && cls.ast_node->kind == NodeKind::ClassDecl)
        for (const auto& c : cls.ast_node->children) {
            if (!c || c->kind != NodeKind::BaseSpec || c->children.empty() || !c->children[0]
                || any_dependent_name_ref(*c->children[0])) continue;
            const Declaration* const b = class_of_path(*c->children[0], st);
            if (!b) continue;
            if (const Declaration* d = member_type_template(*b, name, st, depth + 1)) return d;
        }
    return nullptr;
}

// Is there an id `W<1>::type::cat<L>` in `n` that waits for the class `W<1>`?
bool names_member_of_class_to_come(const Node& n, SymbolTable& st) {
    const Node* const path = n.kind == NodeKind::QualifiedName && n.children.size() == 2 && n.children[0]->kind == NodeKind::TemplateId
        ? n.children[0]->children[0].get() : nullptr;   // or for `cat<L>` in it
    if (path && path->kind == NodeKind::QualifiedName && path->children.size() > 1 && !path->resolved_decl
        && path->children[0]->kind == NodeKind::TemplateId && holds_member_type_of_class_to_be_made(n, st)) return true;
    return owner_of_member_template_not_made(n, st)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_member_of_class_to_come(*c, st); });
}

// The unpinned name `tr` of a member template named through a class, with the
// class before it in `cls`; null when `n` is no such name. The parser writes
// `O<int>::tr<int>` as a template-id whose head is the qualified name
// `O<int>::tr`, and a longer path as components of one qualified name.
Node* member_template_head(const Node& n, std::size_t k, NodePtr* cls) {
    const Node* path = nullptr;
    std::size_t before = 0;
    Node* name = nullptr;
    if (n.kind == NodeKind::TemplateId && k == 0 && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::QualifiedName
        && !n.children[0]->resolved_decl && n.children[0]->children.size() >= 2) {
        path = n.children[0].get();
        before = path->children.size() - 1;
        name = path->children.back().get();
    } else if (n.kind == NodeKind::QualifiedName && k >= 1 && k < n.children.size()
               && n.children[k] && n.children[k]->kind == NodeKind::TemplateId
               && !n.children[k]->children.empty()) {
        path = &n;
        before = k;
        name = n.children[k]->children[0].get();
    }
    if (!name || name->kind != NodeKind::NameRef || name->resolved_decl) return nullptr;
    for (std::size_t i = 0; i < before; ++i)
        if (!path->children[i]) return nullptr;
    if (!cls) return name;
    if (before == 1) {
        *cls = deep_copy(*path->children[0]);
    } else {
        *cls = std::make_unique<Node>();
        (*cls)->kind = NodeKind::QualifiedName;
        for (std::size_t i = 0; i < before; ++i)
            (*cls)->children.push_back(deep_copy(*path->children[i]));
    }
    return name;
}

// Is `child` a part of the name `n` itself, not of an argument in it?
bool is_path_part(const Node& n, const Node& child) {
    return n.kind == NodeKind::QualifiedName
        || (n.kind == NodeKind::TemplateId && n.children[0].get() == &child);
}

// `O<int>::tr<int>::value`: the resolver leaves the head `tr` of a member
// template named through a class unpinned, and its bare name may be another
// template's as well. Pins it to the member of that class; an instance is
// made for it where one can be (`class_instance_for_layout`). Not `Done`
// when a head stays unpinned because its class is not known yet.
HeadPin pin_member_template_heads(Node& n, const TargetMaps& maps,
                                  std::vector<Node*>* pinned, bool path_only) {
    SymbolTable& st = *maps.st;
    HeadPin verdict = HeadPin::Done;
    for (const auto& c : n.children)
        if (c && (!path_only || is_path_part(n, *c)))
            verdict = std::max(verdict,
                               pin_member_template_heads(*c, maps, pinned, path_only));
    const std::size_t count = n.kind == NodeKind::QualifiedName ? n.children.size() : 1;
    for (std::size_t k = 0; k < count; ++k) {
        NodePtr cls;
        Node* const name = member_template_head(n, k, &cls);
        if (!name) continue;
        const bool several = names_several_templates(name->text, maps);
        if (any_dependent_name_ref(*cls)) {   // each instance of the pattern asks
            if (several) verdict = HeadPin::Guess;
            continue;
        }
        const HeadPin unknown = several ? HeadPin::Guess
            : maps.collected->class_templates_all.count(name->text) ? HeadPin::Waits
            : HeadPin::Done;
        const auto replace_by = [&](NodePtr target) {
            if (k) {
                n.children.erase(n.children.begin(),
                                 n.children.begin() + static_cast<std::ptrdiff_t>(k));
                n.children[0] = std::move(target);
            } else {
                n = std::move(*target);
            }
            return std::max(verdict, pin_member_template_heads(n, maps, pinned, path_only));
        };
        const Declaration* const owner = class_of_path(*cls, st);
        // The alias template that the class declares, read in a copy with the arguments of the class.
        const auto expand_in_class = [&] {
            Node id;
            id.kind = NodeKind::TemplateId;
            id.start_loc = n.start_loc;
            id.end_loc = n.end_loc;
            id.children.push_back(std::make_unique<Node>());
            id.children[0]->kind = NodeKind::QualifiedName;
            if (cls->kind == NodeKind::QualifiedName)
                for (const NodePtr& c : cls->children) id.children[0]->children.push_back(deep_copy(*c));
            else id.children[0]->children.push_back(deep_copy(*cls));
            id.children[0]->children.push_back(deep_copy(*name));
            id.children.push_back(deep_copy(*(k ? *n.children[k] : n).children[1]));
            return expand_member_alias_template(id, st);
        };
        if (!owner && several && !pinned && cls->kind == NodeKind::TemplateId)   // no class yet
            if (NodePtr target = expand_in_class()) return replace_by(std::move(target));
        if (!owner) {
            // A namespace before the name is no class to wait for.
            if (names_template_id(*cls)) verdict = std::max(verdict, unknown);
            continue;
        }
        const Declaration* const member = member_type_template(*owner, name->text, st);
        if (member && class_decl_from_template(*member->template_decl_node)) {
            name->resolved_decl = const_cast<Declaration*>(member);
            if (pinned) pinned->push_back(name);
            continue;
        }
        if (!several) continue;
        // An alias template of the class: in a copy, what it stands for.
        // (`W<1>::type` with `using type = List<int>;` is the template `List` while no `List<int>` is made.)
        NodePtr target = !member || pinned ? nullptr
            : owner->is_template ? expand_in_class()
                                 : expand_alias_template_pattern(k ? *n.children[k] : n, *member);
        if (target) return replace_by(std::move(target));
        verdict = HeadPin::Guess;
    }
    return verdict;
}

// The pins of a name no fold replaced are taken back: the passes after this
// one find the member by its written name.
void unpin_heads(Node& n, const std::vector<Node*>& pinned) {
    if (std::find(pinned.begin(), pinned.end(), &n) != pinned.end()) n.resolved_decl = nullptr;
    for (const auto& c : n.children)
        if (c) unpin_heads(*c, pinned);
}

bool names_member_template_head(const Node& n, bool path_only) {
    const std::size_t count = n.kind == NodeKind::QualifiedName ? n.children.size() : 1;
    for (std::size_t k = 0; k < count; ++k)
        if (member_template_head(n, k, nullptr)) return true;
    for (const auto& c : n.children)
        if (c && (!path_only || is_path_part(n, *c)) && names_member_template_head(*c, path_only))
            return true;
    return false;
}

bool calls_function_in_argument(const Node& t, bool in_argument, const target::TargetInfo* valued = nullptr);   // below
bool hangs_on_a_call(NodePtr& type, SymbolTable& st, bool& shown, int hops = 0);   // below

// Replaces in `slot`, a copy of a type argument, each alias template-id
// that stands for a class template-id with a value still to compute
// (`kt<long, int>` with `template<class A, class B> using kt =
// K<narrow<A, B>::value>;`) by what it stands for: the alias shows no
// value, so nothing would evaluate it. True when something was replaced.
bool expose_values_behind_aliases(NodePtr& slot, SymbolTable& st, int depth = 0) {
    if (slot->kind == NodeKind::DecltypeExpr) return false;
    const bool of_class_template = member_alias_template_of_class_template(*slot, st) != nullptr;
    const Declaration* const alias = of_class_template ? nullptr : alias_template_of(*slot);
    if ((alias || of_class_template) && depth < 8 && !any_dependent_name_ref(*slot)) {
        NodePtr target = alias ? expand_alias_template_pattern(*slot, *alias)
                               : expand_member_alias_template(*slot, st);
        if (target && (expose_values_behind_aliases(target, st, depth + 1)
                       || nested_nttp_arg_wants_evaluation(*target, st.target_info())
                       || calls_function_in_argument(*target, false))) {
            slot = std::move(target);
            return true;
        }
    }
    bool changed = false;
    for (NodePtr& c : slot->children)
        if (c && expose_values_behind_aliases(c, st, depth)) changed = true;
    return changed;
}

// Is there a call of a function in a template argument in `t`, or in the bound of an array type? `S<Fixed("a")>` has the
// object itself. With `valued` an argument that has a value does not count: `S<E(f())>` keeps the cast as it is written.
bool calls_function_in_argument(const Node& t, bool in_argument, const target::TargetInfo* valued) {
    if (t.kind == NodeKind::DecltypeExpr || t.kind == NodeKind::SizeofExpr || t.kind == NodeKind::LambdaExpr) return false;
    if (in_argument && t.kind == NodeKind::CallExpr && !t.children.empty() && t.children[0]) {
        const Node* const callee = ast_helpers::peel_parens(t.children[0].get());
        const Node* const head = callee->kind == NodeKind::TemplateId && !callee->children.empty() && callee->children[0]
            ? callee->children[0].get() : callee;
        const Declaration* d = head->resolved_decl;
        if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
            d = head->children.back()->resolved_decl;
        // An intrinsic, `nth_t<__variant_fun_index(T, Types...), Types...>`, has its value from the folder.
        const bool intrinsic = !d && callee->kind == NodeKind::NameRef && rules::is_intrinsic_callee_name(callee->text);
        if (callee->kind != NodeKind::BuiltinType && !intrinsic && !(d && d->kind == DeclKind::Type)) return true;
    }
    return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) {
        const bool argument = t.kind == NodeKind::TemplateArgList
            || (t.kind == NodeKind::ArrayType && t.children.size() == 2 && &c == &t.children[1]);
        return c && !(argument && valued && nttp_value(*c, *valued))
            && calls_function_in_argument(*c, in_argument || argument, valued);
    });
}

// What the instance `S<5>` declares `type` as, for `S<5>::type`; null where there is no such instance or alias.
const Node* member_alias_of_instance(const Node& qname) {
    const Node* const id = qname.children[0].get();
    if (id->kind != NodeKind::TemplateId || id->children.size() < 2 || !id->children[0] || !qname.children[1]) return nullptr;
    const Declaration* const primary = class_template_primary(*id->children[0]);
    const Declaration* const cls = primary ? class_template_instance_decl(*id, primary) : nullptr;
    const auto* const found = cls && cls->introduced_scope ? cls->introduced_scope->find_direct(qname.children[1]->text) : nullptr;
    return found && found->size() == 1 && found->front()->ast_node ? ast_helpers::alias_target_of(*found->front()->ast_node)
                                                                   : nullptr;
}

// What the class template `cls`, or a specialization, declares the type `name` as; null for any other member.
const Node* member_alias_in_pattern(const Declaration& cls, std::string_view name) {
    const Scope* const body = class_scope_of(cls);
    const auto* const found = body ? body->find_direct(name) : nullptr;
    return found && found->size() == 1 && found->front()->ast_node ? ast_helpers::alias_target_of(*found->front()->ast_node)
                                                                   : nullptr;
}

// Is there a call in a template argument of what the class template `cls`, or a specialization, declares `name` as?
bool member_type_over_a_call(const Declaration& cls, std::string_view name, int hops = 0) {
    const Node* const target = hops > 8 ? nullptr : member_alias_in_pattern(cls, name);
    const std::function<bool(const Node&)> over_a_call = [&](const Node& n) {
        if (n.kind == NodeKind::NameRef && n.text != name && member_type_over_a_call(cls, n.text, hops + 1)) return true;
        const Declaration* const alias = alias_template_of(n);
        const Node* const behind = alias && alias->ast_node ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
        return (behind && calls_function_in_argument(*behind, false))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && over_a_call(*c); });
    };
    return target && (calls_function_in_argument(*target, false) || over_a_call(*target));
}

// Is there a name in `type` whose declaration has such a call (see `hangs_on_a_call`)?
bool names_what_hangs_on_a_call(NodePtr& type, SymbolTable& st, bool& shown, int hops) {
    if (hops > 16) return false;
    if (type->kind == NodeKind::DecltypeExpr) {
        // `decltype(x)` with an `Is<f(4)> x;`: that declaration has the call.
        NodePtr named = any_dependent_name_ref(*type) ? nullptr
                                                      : infer_decltype_type(*type, st, nullptr, st.instance_registry());
        bool in_the_copy = false;
        return named && named->kind != NodeKind::DecltypeExpr && hangs_on_a_call(named, st, in_the_copy, hops + 1);
    }
    if (type->kind == NodeKind::NameRef) {
        // `using X = conditional_t<…>;`: the declaration has the call.
        const Node* const target = value_category::alias_hop_through_pin(type.get());
        if (!target || any_dependent_name_ref(*target)) return false;
        NodePtr copy = deep_copy(*target);
        bool in_the_copy = false;
        const bool hangs = hangs_on_a_call(copy, st, in_the_copy, hops + 1);
        if (!hangs && in_the_copy) {   // the call has a value
            type = std::move(copy);
            shown = true;
        }
        return hangs;
    }
    // `S_t<5>` with `template <int N> using S_t = typename S<N>::type;`.
    if (type->kind == NodeKind::TemplateId && !any_dependent_name_ref(*type)) {
        const bool of_class_template = member_alias_template_of_class_template(*type, st) != nullptr;
        const Declaration* const alias = of_class_template ? nullptr : alias_template_of(*type);
        NodePtr copy = alias ? expand_alias_template_pattern(*type, *alias)
            : of_class_template ? expand_member_alias_template(*type, st) : nullptr;
        bool in_the_copy = false;
        if (copy && hangs_on_a_call(copy, st, in_the_copy, hops + 1)) return true;
        if (copy && in_the_copy) {   // the call has a value
            type = std::move(copy);
            shown = true;
            return false;
        }
    }
    // `S<5>::type` with a `using type = conditional_t<(g(N) > 3), int*, A>;` in `S`.
    if (type->kind == NodeKind::QualifiedName && type->children.size() == 2 && type->children[0] && type->children[1]
        && type->children[0]->kind == NodeKind::TemplateId && !type->children[0]->children.empty()
        && type->children[0]->children[0] && !any_dependent_name_ref(*type)) {
        const Declaration* const primary = class_template_primary(*type->children[0]->children[0]);
        const std::string_view member = type->children[1]->text;
        const auto& specializations = primary ? st.specializations_of(primary) : std::vector<Declaration*>();
        if (primary && (member_type_over_a_call(*primary, member)
                        || std::any_of(specializations.begin(), specializations.end(), [&](const Declaration* d) {
                               return d && member_type_over_a_call(*d, member); }))) {
            const Node* const declared = member_alias_of_instance(*type);
            NodePtr copy = declared && !any_dependent_name_ref(*declared) ? deep_copy(*declared) : nullptr;
            bool in_the_copy = false;
            if (!copy) {
                const long guesses = undecided_alias_pick_count();
                copy = member_alias_type_as_written(*type, st);
                if (!copy || undecided_alias_pick_count() != guesses) return true;
            }
            const bool hangs = hangs_on_a_call(copy, st, in_the_copy, hops + 1);
            if (hangs || in_the_copy) {   // (`in_the_copy`: the call has a value)
                type = std::move(copy);
                shown = true;
                return hangs;
            }
        }
    }
    bool hangs = false;
    for (std::size_t i = 0; i < type->children.size(); ++i) {
        if (!type->children[i]) continue;
        // `type` in `V::type` and `S` in `S<int>` are read where they stand.
        const bool stays = type->kind == NodeKind::QualifiedName ? i > 0 : type->kind == NodeKind::TemplateId && i == 0;
        NodePtr copy = stays ? deep_copy(*type->children[i]) : nullptr;
        bool in_the_copy = false;
        hangs |= stays ? names_what_hangs_on_a_call(copy, st, in_the_copy, hops + 1)
                       : names_what_hangs_on_a_call(type->children[i], st, shown, hops + 1);
    }
    if (type->kind == NodeKind::QualifiedName) ast_helpers::flatten_qualified_names(*type);
    return hangs;
}

// Does the type `type` hang on a call that only the backend has the value of: `conditional_t<(g(1) < 0), int*, A>`,
// where `g` has a local reference? The calls that the folder has a value for become their values in `type`, and an
// alias template id becomes what it stands for when there is a call in that (`shown`).
bool hangs_on_a_call(NodePtr& type, SymbolTable& st, bool& shown, int hops) {
    if (hops > 16) return false;
    if (expose_values_behind_aliases(type, st)) shown = true;
    if (calls_function_in_argument(*type, false)) {
        auto holder = std::make_unique<Node>();
        holder->kind = NodeKind::TemplateArgList;
        holder->children.push_back(deep_copy(*type));
        fold_template_arg_constants(*holder, st);
        if (calls_function_in_argument(*holder->children[0], false, &st.target_info())) return true;
        type = std::move(holder->children[0]);
        shown = true;
    }
    return names_what_hangs_on_a_call(type, st, shown, hops);
}

// The instance `head`, a template-id of `primary_tdecl`, is named through;
// asked only when there are specialisations to choose from.
EnclosingInstance enclosing_of_head(const Node& primary_tdecl,
                                    const Node& head, const TargetMaps& maps) {
    const Declaration* primary =
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr;
    return primary && !maps.st->specializations_of(primary).empty()
               ? enclosing_instance_of_head(head, *primary, *maps.st)
               : EnclosingInstance{};
}

// `Out<int*>::M<int>::v` as parsed, one path of three steps, with the member
// template named through the class in front of it: `{Out<int*>::M}<int>::v`.
// Null for any other name.
NodePtr named_through_class(const Node& qname) {
    const std::size_t n = qname.children.size();
    if (n < 3 || !qname.children[n - 2] || !qname.children[n - 1]) return nullptr;
    const Node& id = *qname.children[n - 2];
    if (id.kind != NodeKind::TemplateId || id.children.size() < 2
        || !id.children[0] || id.children[0]->kind != NodeKind::NameRef) {
        return nullptr;
    }
    bool in_template = false;
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = qname.start_loc;
    path->end_loc = id.end_loc;
    for (std::size_t i = 0; i + 2 < n; ++i) {
        if (!qname.children[i]) return nullptr;
        in_template = in_template || qname.children[i]->kind == NodeKind::TemplateId;
        path->children.push_back(deep_copy(*qname.children[i]));
    }
    if (!in_template) return nullptr;
    path->children.push_back(deep_copy(*id.children[0]));
    auto named = std::make_unique<Node>();
    named->kind = NodeKind::TemplateId;
    named->start_loc = qname.start_loc;
    named->end_loc = id.end_loc;
    named->children.push_back(std::move(path));
    named->children.push_back(deep_copy(*id.children[1]));
    auto read = std::make_unique<Node>();
    read->kind = NodeKind::QualifiedName;
    read->start_loc = qname.start_loc;
    read->end_loc = qname.end_loc;
    read->children.push_back(std::move(named));
    read->children.push_back(deep_copy(*qname.children[n - 1]));
    return read;
}

bool may_name_unplaced_specialization(const Node& head, const Node& primary_tdecl,
                                      const TargetMaps& maps);

bool only_defaults_wait(const Node& head, const Node& primary_tdecl,
                        const TargetMaps& maps);

// `head_with_class_defaults` for a use of `primary_tdecl` (#3262).
NodePtr with_class_defaults(const Node& head, const Node& primary_tdecl,
                            const TargetMaps& maps) {
    const Declaration* primary =
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr;
    return primary ? head_with_class_defaults(head, *primary, primary_tdecl,
                                              *maps.st)
                   : nullptr;
}

// `tree`, a part of `body_tdecl` (`primary_tdecl` or a specialisation of it):
// a member template reads the parameters of the class `head` names it through.
NodePtr in_class_of_head(const Node& tree, const Node& head,
                         const Node& primary_tdecl, const Node& body_tdecl,
                         const TargetMaps& maps) {
    const Declaration* primary =
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr;
    return primary ? tree_in_enclosing_class(tree, *head.children[0], *primary,
                                             body_tdecl, *maps.st)
                   : nullptr;
}

// Does a requires-expression of `tree` name a class with friends?
bool requirement_names_a_befriending_class(const Node& tree, bool inside = false) {
    inside = inside || tree.kind == NodeKind::RequiresExpr;
    const Declaration* const d = inside ? tree.resolved_decl : nullptr;
    if (d && d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
        && class_has_any_friend(*d->ast_node)) return true;
    return std::any_of(tree.children.begin(), tree.children.end(), [&](const NodePtr& c) {
        return c && requirement_names_a_befriending_class(*c, inside); });
}

// The requires-expressions of `tree`, copied from a member of a class template, may access what the instance `of`
// may: `friend struct Q<int>;`. False: this instance, `written`, is asked for and not made yet.
bool give_requirements_to_instance(Node& tree, const Declaration* of, const Node* written, SymbolTable& st) {
    const Scope* const body = of && !of->is_template ? class_scope_of(*of) : nullptr;
    if (!body) return !written || !requirement_names_a_befriending_class(tree) || !request_class_instance(*written, st);
    const auto give = [body](const auto& self, Node& n) -> void {
        if (n.kind == NodeKind::RequiresExpr)
            n.requires_definition_scope = scope_in_instance(n.requires_definition_scope, body);
        for (const auto& c : n.children)
            if (c) self(self, *c);
    };
    give(give, tree);
    return true;
}

// The same for the class `head`.
bool give_requirements_to_instance(Node& tree, const Node& head, const TargetMaps& maps) {
    return !maps.st || give_requirements_to_instance(
        tree, class_decl_for_type(head, *maps.st, nullptr, maps.st->instance_registry()), &head, *maps.st);
}

// What the injected-class-name stands for in `body_tdecl`, the template of the class `head`
// ([temp.local]/1): `U::k` in `U<int>` is `U<int>::k`.
InjectedClassNameMap injected_name_of(const Node& head, const Node& primary_tdecl,
                                      const Node& body_tdecl, const TargetMaps& maps) {
    InjectedClassNameMap out;
    const Declaration* const primary =
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr;
    if (!primary || primary->kind != DeclKind::Type) return out;
    out.synth_template_id = &head;
    out.name = primary->name;
    out.heads_by_name = true;
    out.decls[primary] = &head;
    const Node* const cd = class_decl_from_spec_or_template(body_tdecl);
    const Scope* const body = cd ? maps.st->scope_for(cd) : nullptr;
    if (body && body->owning_decl && body->owning_decl->name == primary->name)
        out.decls[body->owning_decl] = &head;
    return out;
}

// The part of a pick's memo key that names the enclosing class.
std::string enclosing_fingerprint(const EnclosingInstance& e, SymbolTable& st) {
    if (!e) return {};
    std::string out = "|";
    if (e.instance) {
        out += std::to_string(reinterpret_cast<std::uintptr_t>(e.instance));
    } else if (!canonical::spell(*e.written,
                                 canonical::registry_key(st.target_info()),
                                 out, canonical::Pos::Arg)) {
        // No spelling, no shared answer.
        static long unnamed = 0;
        out += '?' + std::to_string(++unnamed);
    }
    return out;
}

NodePtr type_naming_nttp_to_evaluate(const Node& arg, SymbolTable& st, int hops = 0);
NodePtr type_over_constants(const Node& type, SymbolTable& st);   // below

// How often a constraint of a specialization had no verdict yet.
long g_picks_without_a_verdict = 0;
// How often a `decltype` in an argument had no type yet: `W<decltype(v)>` of a
// capture `[v = f(x)]` before the call is resolved.
long g_arguments_without_a_type = 0;
thread_local bool g_closures_are_of_the_pattern = false;

// `enclosing` (optional): the class a member template is named through, in
// which its patterns are read (#3262). A pick that waits for the arguments
// of that class is undecided.
//
// `decided` (optional, #2172): set when a Primary answer is PROVEN —
// no specialisation, or every argument in a non-type slot is a value
// (as written, or after this very evaluation, with nothing cut or
// untrusted on the way) and none matched. Left false otherwise.
// What the local alias `n` stands for. `R::type` is read as a member of a class.
const Node* target_of_local_alias(const Node& n) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    return d && d->ast_node && !d->is_template && d->owning_scope
            && (d->owning_scope->kind == ScopeKind::Block || d->owning_scope->kind == ScopeKind::Function)
        ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
}
bool names_local_alias(const Node& n) {
    const bool path = n.kind == NodeKind::QualifiedName;
    return target_of_local_alias(n)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
               return c && (!path || c->kind == NodeKind::TemplateId) && names_local_alias(*c);
           });
}

// Is there a `decltype` in the type `n` that a local alias stands for?
bool holds_decltype(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_decltype(*c); });
}

// Puts the type in the place of each `decltype(f(a))` in `n`, which is written in `scope`. False when one of
// them has none yet.
bool name_types_of_decltypes(NodePtr& n, SymbolTable& st, Scope* scope) {
    if (n->kind == NodeKind::DecltypeExpr) {
        NodePtr type = infer_decltype_type(*n, st, scope, st.instance_registry());
        if (!type) return false;
        n = std::move(type);
        return true;
    }
    return std::all_of(n->children.begin(), n->children.end(),
                       [&](NodePtr& c) { return !c || name_types_of_decltypes(c, st, scope); });
}

// `same<R*, int*>` with a local `using R = decltype(f(a));` or `typename Un<decltype(f(a))>::type`: puts the
// type in the place of each such name in `n`. The scope of the alias answers for the operand.
bool name_types_of_decltype_aliases(NodePtr& n, SymbolTable& st, int hops = 0) {
    if (!n || hops > 16) return false;
    if (const Node* target = target_of_local_alias(*n)) {
        NodePtr type = deep_copy(*target);
        const bool operands = holds_decltype(*type);
        if (operands && !name_types_of_decltypes(type, st, n->resolved_decl->owning_scope)) return false;
        if (!name_types_of_decltype_aliases(type, st, hops + 1) && !operands) return false;
        if (any_dependent_name_ref(*type)) return false;
        n = std::move(type);
        return true;
    }
    bool named = false;
    // `R::type` is read as a member of a class, but `Un<R>::type` has the type `R` in its arguments.
    const bool path = n->kind == NodeKind::QualifiedName;
    for (auto& c : n->children)
        if (c && (!path || c->kind == NodeKind::TemplateId)) named |= name_types_of_decltype_aliases(c, st, hops);
    return named;
}

// `sz<Id<int>::type>()` in `n` is `sz<int>()`: a call is evaluated with the types it names.
void name_types_given_to_called_templates(Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::TemplateId && n.children[0]->children.size() == 2 && n.children[0]->children[1]) {
        const long guesses = undecided_alias_pick_count();
        for (NodePtr& a : n.children[0]->children[1]->children) {
            NodePtr type = a && a->kind == NodeKind::QualifiedName ? member_alias_type_as_written(*a, st) : nullptr;
            if (type && undecided_alias_pick_count() == guesses) a = std::move(type);
        }
    }
    for (const NodePtr& c : n.children) if (c) name_types_given_to_called_templates(*c, st);
}

// Has the template a specialization beside `picked`, a partial one?
bool specialization_beside(const SymbolTable& st, const Declaration& primary, const Declaration& picked) {
    const Node* const td = picked.template_decl_node;
    const auto& specs = st.specializations_of(&primary);
    return !(td && !td->children.empty() && td->children[0] && td->children[0]->children.empty())
        && std::any_of(specs.begin(), specs.end(), [&](const Declaration* d) { return d && d != &picked; });
}

// Is there a call in `n` of a function that no lookup has found yet in an instance:
// `U<int>::f(4)`? What it returns decides, and the instance is there later.
bool calls_member_of_template_id(const Node& n) {
    const Node* callee = n.kind == NodeKind::CallExpr && !n.resolved_decl && !n.children.empty() ? n.children[0].get()
                                                                                                 : nullptr;
    if (callee && callee->kind == NodeKind::TemplateId && !callee->children.empty()) callee = callee->children[0].get();
    if (callee && callee->kind == NodeKind::QualifiedName && !callee->resolved_decl && callee->children.size() > 1
        && callee->children.back() && !callee->children.back()->resolved_decl
        && std::any_of(callee->children.begin(), callee->children.end() - 1,
                       [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; })) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && calls_member_of_template_id(*c); });
}

// `no(1)` with `constexpr auto no = [](auto x) { … };`: the call operator of the object is chosen, and
// made for its arguments, after this pass.
bool calls_object(const Node& n) {
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]) {
        const Node* const callee = ast_helpers::peel_parens(n.children[0].get());
        const Declaration* const d = callee->resolved_decl;
        if (callee->kind == NodeKind::LambdaExpr
            || (d && (d->kind == DeclKind::Variable || d->name.substr(0, 9) == "__lambda_"))) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && calls_object(*c); });
}

// The constant `name` of `cls`, a class outside any template: its own, or one of a base.
const Declaration* static_member_of_plain_class(const Declaration* cls, std::string_view name) {
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || cls->is_dependent
        || !cls->introduced_scope || cls->introduced_scope->kind != ScopeKind::Class) return nullptr;
    const auto* const found = cls->introduced_scope->find_direct(name);
    std::vector<Declaration*> members;
    bool ambiguous = false, undecided = false;
    if (found) members.assign(found->begin(), found->end());
    else collect_class_base_members(cls, name, members, ambiguous, &undecided);
    if (members.size() != 1 || !members.front() || ambiguous || undecided) return nullptr;
    const Declaration* const member = members.front();
    return !scope_inside_template(member->owning_scope)
            && (member->kind == DeclKind::Enumerator
                || (member->kind == DeclKind::Variable && member->is_static_member))
        ? member : nullptr;
}

// What `B::value` names there.
const Declaration* static_member_of_plain_class(const Node& qname) {
    const Node* const owner = qname.children.size() == 2 ? qname.children[0].get() : nullptr;
    return owner && owner->kind == NodeKind::NameRef
        ? static_member_of_plain_class(owner->resolved_decl, qname.children[1]->text) : nullptr;
}

bool has_unbound_member(const Node& n) {
    return (n.kind == NodeKind::QualifiedName && !n.resolved_decl && !n.children.empty() && n.children.back()
            && n.children.back()->kind == NodeKind::NameRef && !n.children.back()->resolved_decl)
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && has_unbound_member(*c); });
}

// Binds `value` in `N::B::value`, which was `T::value` before the substitution. Without it such
// an argument has no value for this pass.
bool bind_members_of_plain_classes(Node& n, SymbolTable& st) {
    bool bound = false;
    if (n.kind == NodeKind::QualifiedName && !n.resolved_decl && n.children.size() >= 2 && n.children.back()
        && n.children.back()->kind == NodeKind::NameRef && !n.children.back()->resolved_decl) {
        NodePtr path = deep_copy(n);
        path->children.pop_back();
        if (path->children.size() == 1) path = std::move(path->children[0]);
        if (path && !names_template_id(*path) && !any_dependent_name_ref(*path)) {
            const Declaration* const cls = class_of_path(*path, st);
            if (const Declaration* const member = static_member_of_plain_class(cls, n.children.back()->text)) {
                n.children.back()->resolved_decl = const_cast<Declaration*>(member);
                bound = true;
            }
        }
    }
    for (const auto& c : n.children)
        if (c && bind_members_of_plain_classes(*c, st)) bound = true;
    return bound;
}

// Is one of the arguments a call that the folder has no value for, `Is<f(4)>`, or a type with such
// an argument, `same<Is<f(4)>, Is<4>>`?
bool a_call_has_no_value(const Node& primary_tdecl, const std::vector<const Node*>& req, const target::TargetInfo& ti) {
    for (std::size_t i = 0; i < req.size(); ++i)
        if (req[i] && holds_call(*req[i]) && (nttp_arg_wants_evaluation(*req[i], *primary_tdecl.children[0], i, ti)
                                              || (!any_dependent_name_ref(*req[i]) && nested_nttp_arg_wants_evaluation(*req[i], ti))))
            return true;
    return false;
}

FoldSpecPick pick_specialization_for_fold(const TargetMaps& maps,
                                          const Node& primary_tdecl,
                                          const Node& args,
                                          SpecMatch& spec_match,
                                          std::vector<NodePtr>& pad_storage,
                                          bool* decided = nullptr,
                                          EnclosingInstance enclosing = {}) {
    if (!maps.st || args.kind != NodeKind::TemplateArgList) {
        return FoldSpecPick::Primary;
    }
    Declaration* primary = maps.st->primary_for_template_decl(&primary_tdecl);
    if (!primary) return FoldSpecPick::Primary;
    std::vector<const Node*> requested;
    for (const auto& c : args.children) requested.push_back(c.get());
    pad_requested_with_primary_defaults(requested, &primary_tdecl, pad_storage, *maps.ti,
                                        maps.st);
    // A match can rest on a GUESS: `same<cond<i4<int>::value, int,
    // long>::type, int>` binds `A` twice, and whether the member alias
    // names `int` hangs on a non-type argument one level down that is
    // not a value yet. The matcher's type identity then reads the alias
    // from a primary it cannot prove (`undecided_alias_pick_count`,
    // instantiate_aliases.cpp) — and answers either way on that guess: "not
    // the same" (the primary `same<A, B>`) or "the same" (`same<A, A>`
    // for `cond<f(), int, long>::type` read as `int`). Neither is a
    // verdict. The counter is read around the match; when it rose, the
    // arguments are evaluated like an undecided non-type one and the
    // match is asked again on the values, which is a verdict only when
    // THAT match did not guess and no pick inside the evaluation took
    // a primary on a guess either. Otherwise nothing was learned, and
    // the pick answers as it does for the arguments as written
    // (`as_written`) — the slot is not declined, because the descent
    // would fold the inner `cond<f(), …>::type` on the same guess the
    // moment it reaches it.
    bool values_exposed = false;
    if (!maps.st->specializations_of(primary).empty()) {
        for (const Node*& r : requested) {
            if (!r || !has_unbound_member(*r)) continue;
            NodePtr copy = deep_copy(*r);
            if (!bind_members_of_plain_classes(*copy, *maps.st)) continue;
            r = copy.get();
            pad_storage.push_back(std::move(copy));
        }
        for (const Node*& r : requested) {
            if (!r || !names_local_alias(*r)) continue;
            NodePtr copy = deep_copy(*r);
            if (!name_types_of_decltype_aliases(copy, *maps.st)) continue;
            r = copy.get();
            pad_storage.push_back(std::move(copy));
        }
        for (const Node*& r : requested) {
            if (!r || !mentions_alias_template(*r, *maps.st)) continue;
            NodePtr copy = deep_copy(*r);
            if (!expose_values_behind_aliases(copy, *maps.st)) continue;
            r = copy.get();
            pad_storage.push_back(std::move(copy));
            values_exposed = true;
        }
        const Node& written = *primary_tdecl.children[0];
        // The same behind a member alias: `S<int>::type`, a `K<R<int>::n>`.
        for (std::size_t i = 0; i < requested.size() && i < written.children.size(); ++i) {
            const Node*& r = requested[i];
            if (!r || !written.children[i]
                || written.children[i]->kind != NodeKind::TemplateTypeParam
                || any_dependent_name_ref(*r)) continue;
            NodePtr type = type_naming_nttp_to_evaluate(*r, *maps.st);
            if (!type) continue;
            r = type.get();
            pad_storage.push_back(std::move(type));
            values_exposed = true;
        }
        for (std::size_t i = 0; i < requested.size(); ++i) {
            const Node*& r = requested[i];
            if (!r || !names_member_template_head(*r) || any_dependent_name_ref(*r)) continue;
            NodePtr copy = deep_copy(*r);
            const HeadPin pin = pin_member_template_heads(*copy, maps);
            // A type argument has no value to wait for.
            const bool is_type = i >= written.children.size() || !written.children[i]
                || written.children[i]->kind != NodeKind::TemplateNonTypeParam;
            if (is_type && !nested_nttp_arg_wants_evaluation(*r, *maps.ti, 0)
                && pin != HeadPin::Guess) continue;
            const bool waits = pin != HeadPin::Done;
            const InstanceRegistry* reg = maps.st->instance_registry();
            if (waits && reg && !reg->root_ast()) {
                // No class is instantiated yet; the fold after that decides.
                if (decided) *decided = false;
                return FoldSpecPick::Undecided;
            }
            r = copy.get();
            pad_storage.push_back(std::move(copy));
        }
        // `Kind<conditional_t<(g(1) > 0), int*, A>>`: which type that is, only the backend can tell.
        for (const Node*& r : requested) {
            if (!r || r->kind == NodeKind::CallExpr || any_dependent_name_ref(*r)) continue;
            NodePtr copy = deep_copy(*r);
            bool shown = false;
            if (hangs_on_a_call(copy, *maps.st, shown)) {
                ++g_arguments_without_a_type;   // the body of an instance is folded again
                if (decided) *decided = false;
                return FoldSpecPick::Undecided;
            }
            if (!shown) continue;
            r = copy.get();
            pad_storage.push_back(std::move(copy));
        }
        // `of<id(2)>` — a call is no fold of this pass, and overload
        // resolution may have yet to select its function: the value is
        // computed here.
        for (std::size_t i = 0; i < requested.size(); ++i) {
            const Node* r = requested[i];
            if (!r || !holds_call(*r) || any_dependent_name_ref(*r)
                || nttp_param_binds_object(*primary_tdecl.children[0], i))
                continue;
            auto holder = std::make_unique<Node>();
            holder->kind = NodeKind::TemplateArgList;
            holder->children.push_back(deep_copy(*r));
            name_types_given_to_called_templates(*holder, *maps.st);
            fold_template_arg_constants(*holder, *maps.st);
            requested[i] = holder->children[0].get();
            pad_storage.push_back(std::move(holder));
            if (calls_member_of_template_id(*requested[i]) || calls_object(*requested[i])) {
                if (decided) *decided = false;
                return FoldSpecPick::Undecided;
            }
        }
    }
    const long undecided_type_picks = undecided_alias_pick_count();
    const ArgumentValues values = [&](Node& list, const Node& params) {
        using Answer = ArgumentValuesAnswer;
        std::vector<const Node*> asked;
        for (const auto& c : list.children) asked.push_back(c.get());
        const std::string key = pick_fingerprint(primary_tdecl, asked);
        const auto known = maps.pattern_values.find(key);
        if (known != maps.pattern_values.end()) {
            if (!known->second.list) return known->second.answer;
            for (std::size_t i = 0; i < list.children.size(); ++i)
                list.children[i] = deep_copy(*known->second.list->children[i]);
            return Answer::Computed;
        }
        const int depth = maps.cur_inline_depth;
        if (depth + 1 >= kMaxInlineDepth) return Answer::Guess;
        maps.pattern_values[key].answer = Answer::InProgress;
        const long untrusted = maps.untrusted_reads, cuts = maps.cut_picks;
        const long bounds = maps.bound_cuts, guesses = maps.guessed_primary_picks;
        const std::size_t size = list.children.size();
        evaluate_arg_copies(maps, list, &params, depth,
                            [](const std::vector<const Node*>&) { return false; });
        // A guess in here is this question's, not the pick's.
        const bool guess = maps.untrusted_reads != untrusted || maps.cut_picks != cuts;
        maps.untrusted_reads = untrusted;
        maps.cut_picks = cuts;
        maps.bound_cuts = bounds;
        maps.guessed_primary_picks = guesses;
        auto& entry = maps.pattern_values[key];
        entry.answer = Answer::Guess;
        if (guess || list.children.size() != size) return Answer::Guess;
        entry.answer = Answer::Computed;
        entry.list = deep_copy(list);
        return Answer::Computed;
    };
    const ArgumentValuesScope reads_values(values);
    const long classes_waited_for = class_requests_waited_for();
    spec_match =
        select_specialization(*maps.st, *primary, requested, enclosing);
    const bool waits_for_a_class = class_requests_waited_for() != classes_waited_for;
    if (spec_match.needs_enclosing) {
        spec_match = SpecMatch{};
        if (decided) *decided = false;
        return FoldSpecPick::Undecided;
    }
    // #3002 #2918 — a pick kept on an UNDECIDED constraint is no
    // verdict either: mostly the atom is only early (a `sizeof` / trait
    // over a class the instantiator has not made yet), so the slot is
    // left for the post-instantiate fold, and a member read this pass
    // never folds reads the instance, whose pick waits for those
    // classes (instantiate_materialize.cpp `g_spec_pick_wait_out`).
    if (spec_match.constraint_undecided) {
        ++g_picks_without_a_verdict;
        spec_match = SpecMatch{};
        if (decided) *decided = false;
        return FoldSpecPick::Undecided;
    }
    const bool first_match_guessed =
        !maps.ignore_type_guess
        && undecided_alias_pick_count() != undecided_type_picks;
    if (spec_match.spec && spec_match.spec->ast_node
        && !first_match_guessed) {
        // `S<Id<int>::type>` with `U = In<sizeof(T)>`: `S<T, In<N>>` matches the arguments as
        // written, `template <> struct S<int>` and `S<T, In<4>>` only their values.
        if (values_exposed || !specialization_beside(*maps.st, *primary, *spec_match.spec)
            || std::none_of(requested.begin(), requested.end(), [&](const Node* r) {
                   return r && !any_dependent_name_ref(*r) && nested_nttp_arg_wants_evaluation(*r, *maps.ti, 0);
               }))
            return FoldSpecPick::Spec;
        values_exposed = true;
    }
    // `S<int>::v` with `class D = decltype(V<X>::m)`: no answer before there is `V<int>`.
    if (waits_for_a_class && !first_match_guessed) {
        spec_match = SpecMatch{};
        if (decided) *decided = false;
        return FoldSpecPick::Undecided;
    }
    auto as_written = [&]() -> FoldSpecPick {
        // Before the instances a guess is no type: `If<(sizeof(B<int>) > 4), T, int>::type` waits for the class
        // `B<int>`, `Same<Drop_t<L>, L>::v` for the condition in `Drop`. The fold after the instantiator knows them.
        const InstanceRegistry* reg = maps.st->instance_registry();
        if (reg && !reg->root_ast()) {
            spec_match = SpecMatch{};
            if (decided) *decided = false;
            return FoldSpecPick::Undecided;
        }
        const bool saved = maps.ignore_type_guess;
        maps.ignore_type_guess = true;
        spec_match = SpecMatch{};
        const FoldSpecPick r = pick_specialization_for_fold(
            maps, primary_tdecl, args, spec_match, pad_storage, decided,
            enclosing);
        maps.ignore_type_guess = saved;
        if (decided) *decided = false;
        return r;
    };
    if (first_match_guessed) spec_match = SpecMatch{};
    auto nttp_not_yet_a_value = [&](const std::vector<const Node*>& req) {
        return nttp_arg_not_yet_a_value(
            primary_tdecl, req,
            [&](const Node& x) { return arg_has_pending_fold(x, maps); }, *maps.ti);
    };
    // The first ask reads the guess recorded above; an evaluated
    // argument list is re-matched and re-judged in `again` below.
    bool guessed = first_match_guessed;
    auto not_yet_a_value = [&](const std::vector<const Node*>& req) {
        return guessed || values_exposed || nttp_not_yet_a_value(req);
    };
    // `S<In<1>>` with `class U = In<sz<T>()>`: which type `U` is waits for the instance of `sz`.
    auto type_wants_a_value = [&](const std::vector<const Node*>& req) {
        return std::any_of(req.begin(), req.end(), [&](const Node* r) {
            return r && !any_dependent_name_ref(*r) && nested_nttp_arg_wants_evaluation(*r, *maps.ti, 0); });
    };
    auto a_member_type_is_not_known = [&](const std::vector<const Node*>& req) {
        const Node* const params = primary_tdecl.children.empty() ? nullptr : primary_tdecl.children[0].get();
        for (std::size_t i = 0; params && !params->children.empty() && i < req.size(); ++i) {
            const Node* const param = params->children[std::min(i, params->children.size() - 1)].get();
            if (param && param->kind == NodeKind::TemplateTypeParam && req[i]
                && holds_member_type_of_class_to_be_made(*req[i], *maps.st)) return true;
        }
        return false;
    };
    auto primary_answer = [&](const std::vector<const Node*>& req) {
        if (some_nttp_arg_wants_evaluation(primary_tdecl, req, *maps.ti)) {
            ++maps.guessed_primary_picks;
        }
        return FoldSpecPick::Primary;
    };
    // #2058 (round 3, G2) — a CUT request's answer: the one this pass
    // gave before #2058 evaluated arguments — undecided only for an
    // argument still holding a variable-template or intrinsic fold
    // (#2033), the primary otherwise (a class member read was not a
    // pending fold then).
    auto pre_2058_pick = [&](const std::vector<const Node*>& req) {
        if (first_match_guessed) return as_written();
        return nttp_arg_not_yet_a_value(
                   primary_tdecl, req,
                   [&](const Node& x) {
                       return arg_has_pending_fold(
                           x, maps, /*class_member_reads=*/false);
                   }, *maps.ti)
                   ? FoldSpecPick::Undecided
                   : primary_answer(req);
    };
    if (maps.st->specializations_of(primary).empty()) {
        if (decided) *decided = true;
        return FoldSpecPick::Primary;
    }
    if (!not_yet_a_value(requested)) {
        const bool wanting = some_nttp_arg_wants_evaluation(primary_tdecl, requested, *maps.ti);
        if (decided) *decided = !wanting;
        if (a_call_has_no_value(primary_tdecl, requested, *maps.ti)) {
            if (decided) *decided = false;
            return FoldSpecPick::Undecided;
        }
        const InstanceRegistry* const reg = maps.st->instance_registry();
        const bool before_the_instances = reg && !reg->root_ast();
        if (type_wants_a_value(requested)) {
            if (decided) *decided = false;
            if (before_the_instances) return FoldSpecPick::Undecided;
        }
        // `same<F<int>::Pre<List<char>>::type, List<char>>`. Still so once there are instances: the primary is no answer.
        if (a_member_type_is_not_known(requested)) {
            if (!before_the_instances) ++g_arguments_without_a_type;
            if (decided) *decided = false;
            return FoldSpecPick::Undecided;
        }
        // `same<typename W<1>::type::template cat<L>::type, L>` in the instance that is the first to name `W<1>`.
        if (std::any_of(requested.begin(), requested.end(), [&](const Node* r) { return r && names_member_of_class_to_come(*r, *maps.st); })) {
            ++g_arguments_without_a_type;
            if (decided) *decided = false;
            return FoldSpecPick::Undecided;
        }
        return primary_answer(requested);
    }
    // The evaluation continues the caller's #480 depth (one bound for
    // every nested evaluation together, not one per level).
    const int depth = maps.cur_inline_depth;
    std::string fingerprint = pick_fingerprint(primary_tdecl, requested);
    fingerprint += enclosing_fingerprint(enclosing, *maps.st);
    if (auto sit = maps.settled_picks.find(fingerprint);
        sit != maps.settled_picks.end()) {
        // Asked before in this pass: the same answer, no re-evaluation.
        // A request met again INSIDE its own evaluation needs its own
        // value — a cycle, never a constant expression ([expr.const]):
        // it keeps the answer this pass gave before #2058, the primary,
        // instead of unrolling itself into the tree until the depth
        // bound (`A<T>::v = Bq<A<T>::v>::w == 2`).
        switch (sit->second) {
        case TargetMaps::Settled::Cut:
            ++maps.bound_cuts;
            ++maps.cut_picks;
            return pre_2058_pick(requested);
        case TargetMaps::Settled::Untrusted:   // #2058 (round 4, G1)
            ++maps.untrusted_reads;
            return pre_2058_pick(requested);
        case TargetMaps::Settled::Undecided:
            return FoldSpecPick::Undecided;
        case TargetMaps::Settled::InProgress:
        case TargetMaps::Settled::Primary:
            if (first_match_guessed) return as_written();
            if (sit->second == TargetMaps::Settled::InProgress
                || maps.guessed_primary_settled.count(fingerprint)) {
                ++maps.guessed_primary_picks;
            }
            return FoldSpecPick::Primary;
        }
    }
    // #2058 (round 3, G2) — past the #480 bound nothing is evaluated:
    // the pre-#2058 answer, FILED (unfiled, every enclosing level asked
    // it again).
    if (depth + 1 >= kMaxInlineDepth) {
        maps.settled_picks[fingerprint] = TargetMaps::Settled::Cut;
        ++maps.bound_cuts;
        ++maps.cut_picks;
        return pre_2058_pick(requested);
    }
    Node holder;
    holder.kind = NodeKind::TemplateArgList;
    holder.start_loc = args.start_loc;
    holder.end_loc = args.end_loc;
    for (const Node* r : requested) {
        if (!r) return FoldSpecPick::Undecided;
        holder.children.push_back(deep_copy(*r));
    }
    maps.settled_picks[fingerprint] = TargetMaps::Settled::InProgress;
    const long cuts_before = maps.bound_cuts;
    const long untrusted_before = maps.untrusted_reads;
    const long guessed_primaries_before = maps.guessed_primary_picks;
    evaluate_arg_copies(maps, holder,
                        primary_tdecl.children.empty()
                            ? nullptr : primary_tdecl.children[0].get(),
                        depth, not_yet_a_value);
    // A match that guessed is re-asked on the VALUES only when they are
    // values: an argument whose evaluation took a pick's primary on a
    // guess (`cond<fls(3), int, long>::type` read as `int`, the call
    // never evaluated) would only move the guess one level down. Then
    // the answer is the one the arguments as written give (a re-match
    // on them that guesses stays undecided rather than taken). (Declining
    // would not help: the pass would fold the inner `cond<…>::type`
    // on the same guess as soon as it descends.)
    if (first_match_guessed
        && maps.guessed_primary_picks != guessed_primaries_before) {
        maps.settled_picks.erase(fingerprint);
        return as_written();
    }
    // #2058 (round 4, G1) — the evaluation met a head it could not
    // read: whatever it computed rests on a guess, so the pick is the
    // pre-#2058 one (the prefix's), never a Spec or "undecided" chosen
    // from it.
    if (maps.untrusted_reads != untrusted_before) {
        maps.settled_picks[fingerprint] = TargetMaps::Settled::Untrusted;
        return pre_2058_pick(requested);
    }
    std::vector<const Node*> evaluated;
    for (auto& c : holder.children) {
        evaluated.push_back(c.get());
        pad_storage.push_back(std::move(c));
    }
    const long undecided_again = undecided_alias_pick_count();
    SpecMatch again =
        select_specialization(*maps.st, *primary, evaluated, enclosing);
    guessed = undecided_alias_pick_count() != undecided_again;
    values_exposed = false;
    // `S<T, In<N>>` matches `In<(P<W<int>> ? 3 : 4)>`, and `S<T, In<4>>` may once there is a `W<int>`.
    if (again.spec && again.spec->ast_node && !guessed && !(maps.st->instance_registry() && maps.st->instance_registry()->root_ast())
        && specialization_beside(*maps.st, *primary, *again.spec)
        && std::any_of(evaluated.begin(), evaluated.end(), [&](const Node* r) {
               return r && !any_dependent_name_ref(*r) && nested_nttp_arg_wants_evaluation(*r, *maps.ti); })) {
        maps.settled_picks[fingerprint] = TargetMaps::Settled::Undecided;
        if (decided) *decided = false;
        return FoldSpecPick::Undecided;
    }
    if (again.spec && again.spec->ast_node && !guessed) {
        maps.settled_picks.erase(fingerprint);
        spec_match = std::move(again);
        return FoldSpecPick::Spec;
    }
    if (first_match_guessed && guessed) {
        maps.settled_picks.erase(fingerprint);
        return as_written();
    }
    // `Tag<F<300>::n>`: a value that the folder did not get to is no reason for the primary.
    const bool cut_short = a_call_has_no_value(primary_tdecl, evaluated, *maps.ti);
    const bool undecided = cut_short || not_yet_a_value(evaluated);
    // Not a value with a fold below CUT (the depth bound or the slot
    // retry cap): the cut's answer (`Settled::Cut`), not "undecided".
    if (undecided && !cut_short && maps.bound_cuts != cuts_before) {
        maps.settled_picks[fingerprint] = TargetMaps::Settled::Cut;
        ++maps.bound_cuts;
        ++maps.cut_picks;
        return pre_2058_pick(requested);
    }
    maps.settled_picks[fingerprint] = undecided
                                          ? TargetMaps::Settled::Undecided
                                          : TargetMaps::Settled::Primary;
    if (decided && !undecided && maps.bound_cuts == cuts_before) {
        *decided = !some_nttp_arg_wants_evaluation(primary_tdecl, evaluated, *maps.ti);
    }
    if (undecided) return FoldSpecPick::Undecided;
    if (some_nttp_arg_wants_evaluation(primary_tdecl, evaluated, *maps.ti)) {
        maps.guessed_primary_settled.insert(fingerprint);
    }
    return primary_answer(evaluated);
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

// Is `d` a member of a class template, or of a class inside a template?
bool is_member_of_class_pattern(const Declaration& d) {
    return d.owning_scope && d.owning_scope->kind == ScopeKind::Class
        && scope_inside_template(d.owning_scope);
}

// Is `d` a member of the substituted class of an instance (rather than of
// the class template it was made from), or of a class nested in it?
bool is_member_of_instance(const Declaration& d) {
    for (const Scope* s = d.owning_scope; s && s->kind == ScopeKind::Class; s = s->parent)
        if (s->owning_decl && s->owning_decl->specialization_of) return true;
    return false;
}

}  // namespace

void append_structural_key(const Node& n, std::string& out) { append_pick_fingerprint(n, out); }

const Declaration* template_of_named_class(const Node& tid, SymbolTable& st) {
    const InstanceRegistry* registry = st.instance_registry();
    if (!registry || tid.children.empty() || !tid.children[0]) return nullptr;
    // A pin to the class template's own says nothing of the instance.
    if (const Declaration* pin = pinned_template_decl(tid);
        pin && !is_member_of_class_pattern(*pin)) return nullptr;
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) return nullptr;
    const Node* leaf = head.children.back().get();
    const Node* qualifier = head.children[head.children.size() - 2].get();
    // `Ot<int>::In::vt`, a flat path: the class is all in front of `vt`.
    NodePtr path;
    if (head.children.size() > 2) {
        path = deep_copy(head);
        path->children.pop_back();
        path->resolved_decl = path->children.back() ? path->children.back()->resolved_decl : nullptr;
        qualifier = path.get();
    }
    if (!leaf || leaf->kind != NodeKind::NameRef || !qualifier
        || any_dependent_name_ref(*qualifier)
        || !st.member_variable_template_names.count(leaf->text)) return nullptr;
    // A name nothing has bound is not looked up from here.
    const bool written = qualifier->kind == NodeKind::TemplateId
        || (qualifier->kind == NodeKind::QualifiedName
            && std::any_of(qualifier->children.begin(), qualifier->children.end(),
                           [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; }));
    if (!written && !qualifier->resolved_decl
        && (qualifier->children.empty() || !qualifier->children.back()
            || !qualifier->children.back()->resolved_decl)) return nullptr;
    const Declaration* cls =
        class_decl_for_type(*qualifier, st, &st.root(), registry);
    if (!cls || !cls->introduced_scope || scope_inside_template(cls->introduced_scope))
        return nullptr;
    // Its own, or the one a base has.
    LookupRequest req;
    req.path = {leaf->text};
    req.from_scope = cls->introduced_scope;
    req.kind = LookupKind::Ordinary;
    req.tu = tid.tu_index;
    const LookupResult found = lookup(st, req);
    if (found.candidates.size() != 1 || found.is_ambiguous) return nullptr;
    const Declaration* d = found.candidates[0];
    return d && d->kind == DeclKind::Variable && d->is_template && d->template_decl_node
            && d->owning_scope && d->owning_scope->kind == ScopeKind::Class
        ? d : nullptr;
}

namespace {

// The class around the class `s` is of.
const Scope* class_scope_outside(const Scope* s) {
    s = s->parent;
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s && s->kind == ScopeKind::Class ? s : nullptr;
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
    auto it = maps.collected->var_templates.find(nm);
    const Node* fallback = it == maps.collected->var_templates.end() ? nullptr
                                                          : it->second;
    // The template the head is PINNED to (a bare `vt`, a qualified
    // `b::vt`, or a name a using-declaration brought in) answers first:
    // the bare-name map is first-wins, so `vt<3>` inside `namespace b`
    // read `a::vt`'s initialiser whenever `a` came first, and the
    // spelling ladder below cannot see a using-declaration at all.
    // Matched as one entity (`primary_for_template_decl`), so a pin on
    // a redeclaration meets its primary. Searched over EVERY collected
    // declaration of the name (#3024): a class's static member template
    // `S::vt` shares the spelling `vt` with a namespace-scope `vt` and
    // with another class's member, so the first-wins spelling list held
    // only the first of them and `vt<2>` in `S::m()` (or `S::vt<3>`)
    // folded the namespace-scope initialiser.
    if (const Declaration* named = (maps.st ? template_of_named_class(tid, *maps.st) : nullptr))
        return named->template_decl_node;
    if (const Declaration* pinned = pinned_template_decl(tid);
        pinned && maps.st) {
        // `n<int>()` calls the function template, whatever some class has.
        if (pinned->kind != DeclKind::Variable) return nullptr;
        const Declaration* want =
            maps.st->primary_for_template_decl(pinned->template_decl_node);
        if (!want) want = pinned;
        // #3337 — the instance's own copy of a member variable template,
        // with the specialisations placed beside it.
        if (is_member_of_instance(*want)) return want->template_decl_node;
        if (auto ait = maps.collected->var_templates_all.find(nm);
            ait != maps.collected->var_templates_all.end()) {
            for (const Node* td : ait->second) {
                if (td == pinned->template_decl_node) return td;
            }
            for (const Node* td : ait->second) {
                if (maps.st->primary_for_template_decl(td) == want) return td;
            }
        }
    }
    // `C<int>::vt<2>`: the `vt` that the class template `C` declares, before
    // there is an instance to ask.
    const Node* head = tid.children.empty() ? nullptr : tid.children[0].get();
    const Node* qualifier = head && head->kind == NodeKind::QualifiedName
            && head->children.size() >= 2
        ? head->children[head->children.size() - 2].get() : nullptr;
    // `C<int>::In::vt<2>` has classes in between.
    std::size_t at = head && head->kind == NodeKind::QualifiedName && maps.st ? head->children.size() : 0;
    const Declaration* cls = nullptr;
    while (at > 1 && !cls) {
        const Node* c = head->children[--at - 1].get();
        cls = c && c->kind == NodeKind::TemplateId ? pinned_template_decl(*c) : nullptr;
        if (!cls && (!c || c->kind != NodeKind::NameRef)) break;
    }
    // `In<char>::c<char>()`: the `c` of `In` is a function, whatever another class calls so.
    if (cls && at + 1 == head->children.size()) {
        const Scope* const members = class_scope_of(*cls);
        const auto* const named = members ? members->find_direct(nm) : nullptr;
        if (named && !named->empty() && named->front()->kind != DeclKind::Variable) return nullptr;
    }
    if (auto ait = maps.collected->var_templates_all.find(nm);
        cls && ait != maps.collected->var_templates_all.end() && ait->second.size() > 1) {
        for (const Node* td : ait->second) {
            const Declaration* d = maps.st->primary_for_template_decl(td);
            const Scope* home = d ? d->owning_scope : nullptr;
            for (std::size_t k = head->children.size() - 2; k >= at && home; --k) {
                home = home->owning_decl && home->owning_decl->name == head->children[k]->text
                    ? class_scope_outside(home) : nullptr;
            }
            if (home && home->kind == ScopeKind::Class && home->owning_decl
                && home->owning_decl->template_decl_node == cls->template_decl_node) return td;
        }
        return nullptr;
    }
    const std::string spelled = qualified_head_spelling(tid);
    // `W<A>::type::vt<2>`, a class that is not known yet, several of them with
    // a `vt`: none is a guess.
    const auto unless_guess = [&]() -> const Node* {
        auto all = maps.collected->var_templates_all.find(nm);
        const bool guess = qualifier && maps.st
            && maps.st->member_variable_template_names.count(nm)
            && all != maps.collected->var_templates_all.end() && all->second.size() > 1;
        return guess ? nullptr : fallback;
    };
    if (spelled.empty() || !fallback) return unless_guess();
    auto qit = maps.collected->var_template_quals.find(nm);
    if (qit == maps.collected->var_template_quals.end()) return unless_guess();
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
    return unless_guess();
}

bool any_dependent_name_ref(const Node& n);  // defined below
bool has_unresolved_decltype_argument(const Node& n, SymbolTable* st,
                                      bool nested = false, const Scope* scope = nullptr);  // defined below

// Build a `name -> arg-node` mapping by zipping the TemplateDecl's
// TemplateParamList with the TemplateId's TemplateArgList. Mirrors
// `build_mapping` in instantiate_keys.cpp but specialised for the inline-
// substitution case: no pack support, type-params only.
//
// #1341 — a DEPENDENT default (`template<class T, class U = T>`) must be
// substituted with the bindings built for the EARLIER parameters before it
// is bound ([temp.param]/15), exactly as instantiate_keys.cpp's `build_mapping`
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
bool build_mapping(const Node& tdecl, const Node& tid, SubstitutionMap& out, const target::TargetInfo& ti,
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
            || p.kind == NodeKind::TemplateNonTypeParam
            || p.kind == NodeKind::TemplateTemplateParam) {
            name_node = ast_helpers::template_param_name_node(p);
            default_node = ast_helpers::template_param_default(p);
        }
        // Unnamed template parameter (`template<class>`) — nothing in
        // the body can reference it, so just skip without aborting.
        // build_mapping is for fold-time inlining; an unbound name
        // entry would be ignored by substitute either way.
        if (!name_node || name_node->kind != NodeKind::NameRef) continue;
        if (i < args.children.size()) {
            if (is_dependent_injected_class_name_arg(p, args.children[i].get()))
                return false;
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
            // one instantiate_keys.cpp's request-time `build_mapping` runs.
            // What stays here is this path's OWN policy: only a
            // dependent default is filled (a non-dependent one is its
            // own substitution), the home is the caller's
            // `owned_defaults`, and a substitution that fails leaves
            // the as-written node.
            const Node* bound = default_node;
            if (out_owned && any_dependent_name_ref(*default_node)) {
                if (NodePtr filled = fill_default_arg(*default_node, out,
                                                      nullptr,
                                                      *default_node, ti)) {
                    out_owned->push_back(std::move(filled));
                    bound = out_owned->back().get();
                }
            }
            if (is_dependent_injected_class_name_arg(p, bound)) return false;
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
        const Node* pack_name_node = ast_helpers::template_param_name_node(*pack_param);
        if (pack_name_node && pack_name_node->kind == NodeKind::NameRef) {
            std::vector<const Node*>& pack_slot =
                (*out_packs)[pack_name_node->text];
            for (std::size_t k = fixed_params; k < args.children.size(); ++k) {
                if (is_dependent_injected_class_name_arg(*pack_param, args.children[k].get()))
                    return false;
                if (args.children[k]) pack_slot.push_back(args.children[k].get());
            }
        }
    }
    // w11-r2 — the inlined body sees each non-type parameter typed as
    // declared ([temp.arg.nontype]/2); only a caller that owns storage.
    if (out_owned) stamp_nttp_arguments({&params}, out, *out_owned, ti, out_packs);
    return true;
}

// Is `tdecl<args>` proven to be a specialisation of the primary template?
bool is_primary_specialization(const Node& tdecl, const Node& args,
                               const TargetMaps& maps) {
    if (any_dependent_name_ref(args)
        || has_unresolved_decltype_argument(args, maps.st)) {
        return false;
    }
    SpecMatch match;
    std::vector<NodePtr> storage;
    bool decided = false;
    return pick_specialization_for_fold(maps, tdecl, args, match, storage,
                                        &decided) == FoldSpecPick::Primary
           && decided;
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
    // #1673 — a qualifier naming an ALIAS of a class (`W::t::b` over
    // `using W = V2;`) qualifies by that class ([dcl.typedef]/2): read
    // through the alias chain to the class name it ends on.
    const Declaration* qdecl =
        qualifier && qualifier->kind == NodeKind::NameRef
            ? qualifier->resolved_decl : nullptr;
    if (qdecl && !qdecl->introduced_scope && qdecl->ast_node
        && (qdecl->ast_node->kind == NodeKind::UsingAliasDecl
            || qdecl->ast_node->kind == NodeKind::TypedefDecl)) {
        const Node* t = canonical::peel_alias_target(*qualifier);
        const Declaration* td =
            t && t->kind == NodeKind::NameRef ? t->resolved_decl : nullptr;
        if (td && td->ast_node && td->ast_node->kind == NodeKind::ClassDecl
            && td->introduced_scope) {
            qdecl = td;
        }
    }
    if (qdecl && qdecl->introduced_scope) {
        const Scope* sc = qdecl->introduced_scope;
        if (qdecl->kind == DeclKind::Type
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
        // Not declared in the class itself: an inherited member
        // ([class.member.lookup]) — `D::t::b` with `struct D : B {}` —
        // is B's `t`, not the first same-named alias of the TU (`E::t`
        // declared before `B`). A base that cannot be read leaves the
        // by-name map below as it was.
        if (qdecl->kind != DeclKind::Namespace) {
            std::vector<Declaration*> inherited;
            bool ambiguous = false, undecided = false;
            collect_class_base_members(qdecl, head->text,
                                       inherited, ambiguous, &undecided);
            if (!inherited.empty()) {
                if (!ambiguous) {
                    for (const Declaration* d : inherited) {
                        if (const Node* t = target_of(d)) return t;
                    }
                }
                return head;
            }
        }
    }
    // A head qualified by a template-id is a member of that class
    // template's specialisation ([class.qual]/1): the instance's own
    // alias after substitution, which the general path (instantiation,
    // then the lowerer's qualified walk) reads. A same-named alias of
    // ANOTHER class elsewhere in the TU is a different entity, so the
    // by-name map must not answer: with `struct C { using V = Val<3>;
    // }` beside `template<int N> struct TN { using V = Val<N>; }`,
    // `TN<9>::V::v` folded to C's 3 instead of 9.
    if (qualifier && qualifier->kind == NodeKind::TemplateId) return head;
    // Nor for `V::t` with `V` a template parameter, or a class without a `t`.
    if (qualifier && (qualifier->is_dependent
                      || (qdecl && qdecl->kind != DeclKind::Namespace))) return head;
    // A dependent local alias has no use-site binding yet. A same-
    // named alias elsewhere in the TU cannot supply that identity.
    if (head->is_dependent) return head;
    // #1673 — the by-name map is keyed by SPELLING and keeps the FIRST
    // alias of a name: with two classes each declaring a member `t`,
    // a head no pin or qualifier scope decided (`V::t::b` with `V` a
    // substituted template parameter, `W::t::b` over `using W = V2;`,
    // an inherited `D::V::v`) read whichever `t` came first in the TU.
    // A spelling shared by several aliases is no answer: leave the head
    // to the general path (instantiation, then the lowerer's qualified
    // walk), as for a head qualified by a template-id above.
    if (maps.collected->type_aliases_shared.count(head->text)) return head;
    auto it = maps.collected->type_aliases.find(head->text);
    return it != maps.collected->type_aliases.end() ? it->second : head;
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
    // `bool_constant<EXPR>` / `integral_constant<…, V>` short-
    // circuit — `inline_value_alias_expr` will treat the last arg
    // as the value directly without needing a class-decl lookup.
    if (head->children[0] && standard_constant_template(*head->children[0])) {
        return head;
    }
    if (!value_alias_template_for_use(*head, maps)
        && !maps.collected->alias_templates.count(template_id_name(*head))) return nullptr;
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
    std::unordered_map<std::string_view, Member> member_templates;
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
                // H11 r9 — not for an OUT-OF-LINE definition the merge
                // pass spliced into the class: it is written after the
                // class is complete, and its initialiser sees every
                // member ([class.static.data]/2: looked up as in a
                // member of the class) — `template<class T> const int
                // R<T>::value = a + sizeof(U);` with `a` / `U` declared
                // after `value`.
                if (sd->children.size() >= 3
                    && sd->children[2].get() == stop_init
                    && !sd->is_out_of_line_static_def) {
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
            case NodeKind::TemplateDecl: {
                const Node* const cls = class_decl_from_template(*m);
                if (cls && !cls->children.empty() && cls->children[0]
                    && cls->children[0]->kind == NodeKind::NameRef)
                    out.member_templates.emplace(cls->children[0]->text,
                                                 ClassScopeNames::Member{ordinal});
                const Node* const inner = template_wrapped_decl(*m);
                const std::size_t at = inner && inner->kind == NodeKind::UsingAliasDecl ? 0 : 1;
                if (inner && (inner->kind == NodeKind::UsingAliasDecl
                              || inner->kind == NodeKind::VarDecl
                              || inner->kind == NodeKind::FuncDef
                              || inner->kind == NodeKind::FuncDecl)
                    && inner->children.size() > at && inner->children[at]
                    && inner->children[at]->kind == NodeKind::NameRef) {
                    const std::string_view name = inner->children[at]->text;
                    out.member_templates.emplace(name, ClassScopeNames::Member{ordinal});
                    // `t(0)` deduces the arguments.
                    if (inner->kind == NodeKind::FuncDef || inner->kind == NodeKind::FuncDecl)
                        add_member(name);
                }
                break;
            }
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

bool declares_own_value(const Node& cd) {
    const ClassScopeNames names = class_scope_names(cd, nullptr);
    return names.members.count("value") || names.aliases.count("value");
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
enum class LiftedNameRole { Ordinary, OffsetofArguments, MemberDesignator };

// The injected-class-name in the class that `head` names, `U<int>` or `U<int>::I`.
InjectedClassNameMap injected_name_in(const Node& head) {
    InjectedClassNameMap out;
    const Node* name = head.kind == NodeKind::TemplateId && !head.children.empty() ? head.children[0].get() : &head;
    if (name && name->kind == NodeKind::QualifiedName && !name->children.empty()) name = name->children.back().get();
    if (!name || name->kind != NodeKind::NameRef) return out;
    out.name = name->text;
    out.synth_template_id = &head;
    out.heads_by_name = true;
    return out;
}

void requalify_class_scope_names(Node& n, const ClassScopeNames& names,
                                 const Node& head,
                                 const SubstitutionMap& mapping,
                                 const SubstitutionPackMap& pack_map,
                                 int limit, ShadowSet& shadow, const target::TargetInfo& ti,
                                 LiftedNameRole role = LiftedNameRole::Ordinary) {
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
        // member, a template-id's head (below).
        LiftedNameRole child_role = LiftedNameRole::Ordinary;
        if ((role == LiftedNameRole::OffsetofArguments && i == 1)
            || (role == LiftedNameRole::MemberDesignator && i == 0
                && (n.kind == NodeKind::MemberAccess
                    || n.kind == NodeKind::SubscriptExpr
                    || n.kind == NodeKind::ParenExpr))) {
            child_role = LiftedNameRole::MemberDesignator;
        } else if (n.kind == NodeKind::CallExpr && i == 1
                   && n.children[0] && n.children[0]->kind == NodeKind::NameRef
                   && n.children[0]->text == "__builtin_offsetof") {
            child_role = LiftedNameRole::OffsetofArguments;
        }
        // offsetof's member designator is looked up in its first type
        // operand. Subscript indices inside it remain ordinary expressions.
        const bool not_a_lookup =
            child_role == LiftedNameRole::MemberDesignator
            || (n.kind == NodeKind::QualifiedName && i > 0)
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
                    const InjectedClassNameMap injected = injected_name_in(head);
                    SubstitutionResult sa;
                    if (ait->second.target->kind == NodeKind::NameRef && ait->second.target->text == injected.name)
                        sa.tree = deep_copy(head), sa.ok = true;   // `using A = U;` within `U`
                    else
                        sa = substitute(*ait->second.target, mapping, pack_map, injected, ti);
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
                            ait->second.ordinal, none, ti);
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
                    // `N::s` is the path `Al<int>::N::s`.
                    if (n.kind == NodeKind::QualifiedName) ast_helpers::flatten_qualified_names(n);
                    continue;
                }
            }
        }
        // `tr<int>::value`, `t<int>(0)`, `tr` and `t` member templates:
        // `O<int>::tr<int>`, `O<int>::t<int>`.
        // Not for a later component of a qualified name (`X::tr<int>`).
        if (slot->kind == NodeKind::TemplateId && !slot->children.empty()
            && slot->children[0] && slot->children[0]->kind == NodeKind::NameRef
            && !(n.kind == NodeKind::QualifiedName && i > 0)
            && !(n.kind == NodeKind::MemberAccess && i == 1)
            && !shadowed(shadow, slot->children[0]->text)) {
            NodePtr& name = slot->children[0];
            const auto it = names.member_templates.find(name->text);
            const Declaration* const rd = name->resolved_decl;
            if (it != names.member_templates.end() && it->second.ordinal < limit
                && (!rd || !rd->owning_scope || rd->owning_scope->kind == ScopeKind::Class)) {
                auto qn = std::make_unique<Node>();
                qn->kind = NodeKind::QualifiedName;
                qn->start_loc = name->start_loc;
                qn->end_loc = name->end_loc;
                qn->children.push_back(deep_copy(head));
                name->resolved_decl = nullptr;
                name->is_dependent = false;
                qn->children.push_back(std::move(name));
                name = std::move(qn);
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
                                        limit, inner, ti, child_role);
        } else {
            requalify_class_scope_names(*slot, names, head, mapping, pack_map,
                                        limit, shadow, ti, child_role);
        }
    }
    shadow.insert(shadow.end(), deferred.begin(), deferred.end());
}

// The copy of `n::g(N)` has lost its pin, and nothing resolves it again before the
// arguments are folded.
void pin_qualified_constant_calls(Node& n, SymbolTable& st, const Scope* from) {
    for (auto& c : n.children)
        if (c) pin_qualified_constant_calls(*c, st, from);
    if (n.kind != NodeKind::CallExpr || n.resolved_decl || n.children.size() != 2 || !n.children[0]
        || n.children[0]->kind != NodeKind::QualifiedName || n.children[0]->resolved_decl
        || n.children[0]->children.empty() || !n.children[0]->children.back()
        || n.children[0]->children.back()->kind != NodeKind::NameRef
        || n.children[0]->children.back()->resolved_decl || any_dependent_name_ref(n)) return;
    const SelectedDefinition def = constexpr_definition_of_call(st, n, const_cast<Scope*>(from));
    if (def.function) n.children[0]->resolved_decl = const_cast<Declaration*>(def.function);
}

// Applies the rewrite to a lifted initializer `tree` of class `cd`.
NodePtr requalify_lifted_initializer(NodePtr tree, const Node& cd,
                                     const Node* init, const Node& head,
                                     const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_map, const target::TargetInfo& ti,
                                     SymbolTable* st = nullptr) {
    const Node* name = head.children.empty() ? nullptr : head.children[0].get();
    if (name && !name->resolved_decl && name->kind == NodeKind::QualifiedName
        && !name->children.empty()) name = name->children.back().get();
    if (st && name && name->resolved_decl && name->resolved_decl->owning_scope)
        pin_qualified_constant_calls(*tree, *st, name->resolved_decl->owning_scope);
    const ClassScopeNames names = class_scope_names(cd, init);
    if (names.aliases.empty() && names.members.empty() && names.member_templates.empty())
        return tree;
    auto holder = std::make_unique<Node>();
    holder->children.push_back(std::move(tree));
    ShadowSet shadow;
    requalify_class_scope_names(*holder, names, head, mapping, pack_map,
                                std::numeric_limits<int>::max(), shadow, ti);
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

// The parameter list of the template a TemplateId's head is pinned to
// (the primary's for a specialisation); null when the head has no pin.
const Node* template_param_list_of(const Node& tid) {
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node* h = tid.children[0].get();
    const Declaration* d = h->resolved_decl;
    if (!d && h->kind == NodeKind::QualifiedName && !h->children.empty()
        && h->children.back()) {
        d = h->children.back()->resolved_decl;
    }
    if (d && !d->template_decl_node && d->specialization_of) {
        d = d->specialization_of;
    }
    if (!d) return nullptr;
    const Node* td = d->template_decl_node;
    if (!td && d->ast_node && d->ast_node->kind == NodeKind::TemplateDecl) {
        td = d->ast_node;
    }
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
        || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    return td->children[0].get();
}

// What the `index`-th argument of a list bound against `params` binds:
// a non-type parameter's declared type in `*type`. False when it is
// not known (no list, an argument past a list without a pack); true
// with `*type` null for a type or template parameter.
bool template_arg_binds(const Node* params, std::size_t index,
                        const Node** type) {
    *type = nullptr;
    if (!params || params->kind != NodeKind::TemplateParamList
        || params->children.empty()) {
        return false;
    }
    const std::size_t pi = std::min(index, params->children.size() - 1);
    const Node* p = params->children[pi].get();
    if (!p) return false;
    if (index >= params->children.size() && !p->is_pack) return false;
    if (p->kind != NodeKind::TemplateNonTypeParam) return true;
    if (p->children.empty() || !p->children[0]) return false;
    *type = p->children[0].get();
    return true;
}

// `auto`, `C auto` or `decltype(auto)`: a parameter whose type is
// deduced from its argument ([temp.arg.nontype]/1).
bool nttp_type_is_deduced(const Node& type) {
    const Node* t = ast_helpers::peel_cv(&type);
    if (!t) return false;
    if (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Auto)
        return true;
    if (t->kind == NodeKind::ConstrainedAutoType) return true;
    return t->kind == NodeKind::DecltypeExpr && !t->children.empty()
        && t->children[0] && t->children[0]->kind == NodeKind::BuiltinType
        && t->children[0]->keyword_id == KeywordId::Auto;
}

// The declared type of the static data member of `cd` whose
// initializer is `expr`; null when `expr` is not one (a base's
// `bool_constant<EXPR>` argument, a synthesized `<base>::value`).
const Node* member_type_of_initializer(const Node& cd, const Node* expr) {
    for (const auto& c : cd.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            const Node* probe = static_data_member_decl(*member);
            if (probe && probe->children.size() >= 3
                && probe->children[2].get() == expr && probe->children[0]) {
                return probe->children[0].get();
            }
        }
    }
    return nullptr;
}

// #2862 — `v` as the literal a source would write for it: `44`, or
// `-3` (a minus applied to `3`). Null outside the `int` range, where a
// plain decimal literal would not have type `int`.
NodePtr plain_int_literal(std::int64_t v, const Node& loc) {
    if (v <= std::numeric_limits<std::int32_t>::min()
        || v > std::numeric_limits<std::int32_t>::max()) {
        return nullptr;
    }
    auto lit = std::make_unique<Node>();
    lit->kind = NodeKind::IntegerLit;
    lit->int_value = v < 0 ? -v : v;
    lit->start_loc = loc.start_loc;
    lit->end_loc = loc.end_loc;
    if (v >= 0) return lit;
    auto neg = std::make_unique<Node>();
    neg->kind = NodeKind::UnaryOp;
    neg->punct_id = PunctuatorId::Minus;
    neg->start_loc = loc.start_loc;
    neg->end_loc = loc.end_loc;
    neg->children.push_back(std::move(lit));
    return neg;
}

// #2862 — the value of `cast` (`(T)init`) as a plain literal, when the
// conversion to `T` changes the initializer's value (`(unsigned
// char)300` is 44, `(bool)2` and `(bool)0.5` are 1); null when it keeps
// it, or when the cast does not fold. A value beyond `int` is a literal of
// type `T` (`(unsigned)-1` is 4294967295u).
NodePtr converted_value_literal(const Node& cast,
                                const target::TargetInfo& ti) {
    if (cast.children.size() < 2 || !cast.children[1]) return nullptr;
    const auto from = nttp_value(*cast.children[1], ti);
    const auto to = nttp_value(cast, ti);
    if (!to || (from && *from == *to)) return nullptr;
    if (NodePtr plain = plain_int_literal(*to, cast)) return plain;
    NodePtr lit = try_fold_constant(cast, ti);
    if (lit) {
        lit->start_loc = cast.start_loc;
        lit->end_loc = cast.end_loc;
    }
    return lit;
}

// An integer type whose integral promotion is `int` ([conv.prom]/1):
// `bool`, `char`, `short` and the like.
bool promotes_to_int(const Node& type, const target::TargetInfo& ti) {
    const std::optional<target::IntKind> k = int_kind_of(type);
    return k && *k != target::IntKind::Int
        && promoted_int_kind(*k, ti) == target::IntKind::Int;
}

// [expr.prim.id.qual]/[class.static.data] — a read of `Cls<A>::member`
// has the MEMBER's declared type, not its initializer's. Both folds
// below replace the read with the substituted initializer, so
// `static constexpr long long value = c ? 5 : 1;` came out as an `int`
// expression (`auto x = Bl<int, int>::value` deduced `int`). When both
// types are arithmetic builtins and provably differ, an expression
// keeps the member's type by wrapping the value in a cast to it. A
// type this cannot prove (a class type, a placeholder, an initializer
// `infer_type` cannot type) leaves the value as it was, but for a value
// that is read from another member (`takes_a_member_value`): the cast
// waits with it for the instance.
//
// A template argument never receives that cast: the specialisation
// matcher, the key speller and the instance key compare arguments by
// shape, and `box<(long)3>` must stay the `box<3>` it names. Neither
// does a value that becomes part of a type (`int a[L<int>::n]` is an
// `int[3]`, never an `int[(long)3]`), which is converted exactly like
// the argument of a typed parameter. There
// (`maps.template_arg_nesting > 0`):
//   - an argument of a TYPED non-type parameter is converted to the
//     parameter's type ([temp.arg.nontype]/2), so the member's value
//     is the argument: the plain initializer when converting it to the
//     member's type keeps its value, else the converted value as a
//     plain literal (#2862: `box<L<int>::uc>` with `unsigned char uc =
//     300` is `box<44>`);
//   - an argument of a DEDUCED parameter (`template<auto V>`) takes
//     the member's type as its identity: `AV<Bl<int, int>::value>`
//     with a `long long` member IS `AV<5LL>`. The value becomes a
//     literal of that type when the folder can write one; otherwise
//     (a `short` member: no literal suffix) the converted value cast
//     to that type, `AV<(short)3>` (#2862);
//   - an operand inside an argument is a value of the member's type:
//     a literal of that type (`S<double>::m > 0` for `double m = 1u - 2`,
//     `S<int>::m + 0` for `int m = 3000000000`), or the cast when no
//     literal can be written. A member whose type promotes to `int`
//     reads as its converted value when the conversion changes it
//     (#2862). Inside an alias declaration's target, which this pass
//     did not fold before at all, a read whose value cannot be proven
//     is left unfolded;
//   - an argument whose parameter is not known is the plain value, or the
//     converted one when the conversion changes it.
// wave-d10 — a copy of `value` with the member reads INSIDE it folded
// as an expression's are (the caller's tree is untouched): `L<int>::a *
// 7` for `static constexpr unsigned char e = a * 7;` is `(unsigned
// char)300 * 7`. Null when the fold is CUT — by the #480 depth bound,
// inside it (`bound_cuts`) or by a nested copy fold's cut — and then
// for that member from there on (`member_copy_fold_cut`, keyed by
// `member`).
// `of_bases`: the members that a class inherits as well.
NodePtr fold_member_reads_in_copy(const Node& value, const Node* member,
                                  const TargetMaps& maps, bool of_bases = false) {
    if (maps.member_copy_fold_cut.count(member)) return nullptr;
    const int depth = maps.cur_inline_depth;
    if (depth + 1 >= kMaxInlineDepth) {
        maps.member_copy_fold_cut.insert(member);
        return nullptr;
    }
    const long cuts_before = maps.bound_cuts;
    const std::size_t memo_before = maps.member_copy_fold_cut.size();
    // An expression, not a template argument: the context `rewrite`
    // keeps for `keep_member_value_type`, restored on return.
    struct Saved {
        const TargetMaps& m;
        int nesting;
        bool slot;
        const Node* param;
        bool converted;
        const Node* params;
        const Node* list;
        int arg_depth;
        int depth;
        ~Saved() {
            m.template_arg_nesting = nesting;
            m.template_arg_slot = slot;
            m.template_arg_param = param;
            m.template_arg_converted = converted;
            m.next_arg_params = params;
            m.next_arg_list = list;
            m.template_arg_depth = arg_depth;
            m.cur_inline_depth = depth;
        }
    } saved{maps, maps.template_arg_nesting, maps.template_arg_slot,
            maps.template_arg_param, maps.template_arg_converted,
            maps.next_arg_params, maps.next_arg_list,
            maps.template_arg_depth, depth};
    maps.template_arg_nesting = 0;
    maps.template_arg_slot = false;
    maps.template_arg_param = nullptr;
    maps.template_arg_converted = false;
    maps.next_arg_params = nullptr;
    maps.next_arg_list = nullptr;
    maps.template_arg_depth = of_bases ? 1 : 0;
    Node holder;
    holder.kind = NodeKind::ParenExpr;
    holder.start_loc = value.start_loc;
    holder.end_loc = value.end_loc;
    holder.children.push_back(deep_copy(value));
    rewrite(holder, maps, depth + 1, std::string());
    if (maps.bound_cuts != cuts_before
        || maps.member_copy_fold_cut.size() != memo_before) {
        maps.member_copy_fold_cut.insert(member);
        return nullptr;
    }
    return std::move(holder.children[0]);
}

// The calls of a constant's initializer `value`, which is about to take the
// place of the constant (`NodePayload::constant_evaluated`).
void mark_constant_evaluated(Node& value) {
    if (value.kind == NodeKind::LambdaExpr) return;
    if (value.kind == NodeKind::CallExpr) value.constant_evaluated = true;
    for (auto& c : value.children)
        if (c) mark_constant_evaluated(*c);
}

// Does the value of `e` come from a member that `e` names, of a type that
// this pass may not know (`One<B>::value + 1`, `B::f()`)?
bool takes_a_member_value(const Node& e) {
    switch (e.kind) {
    case NodeKind::QualifiedName:
        return true;
    case NodeKind::CallExpr:
        return !e.children.empty() && e.children[0]
            && e.children[0]->kind == NodeKind::QualifiedName;
    case NodeKind::ParenExpr:
    case NodeKind::UnaryOp:
    case NodeKind::BinaryOp:
    case NodeKind::TernaryExpr:
        return std::any_of(e.children.begin(), e.children.end(), [](const NodePtr& c) {
            return c && takes_a_member_value(*c); });
    default:
        return false;
    }
}

// Has the type `to` each value of the type `from`?
bool has_each_value_of(const Node& to, const Node& from, const target::TargetInfo& ti) {
    const std::optional<target::IntKind> t = semantics::int_kind_of(to), f = semantics::int_kind_of(from);
    if (!t || !f) return false;
    if (*t == *f || *f == target::IntKind::Bool) return true;
    if (*t == target::IntKind::Bool || (ti.is_signed(*f) && !ti.is_signed(*t))) return false;
    const int more = ti.is_signed(*t) && !ti.is_signed(*f) ? 1 : 0;
    return ti.int_rep(*t).width_bits >= ti.int_rep(*f).width_bits + more;
}

NodePtr keep_member_value_type(NodePtr value,
                               const Node* member_type,
                               const SubstitutionMap& mapping,
                               const SubstitutionPackMap& pack_map,
                               const TargetMaps& maps) {
    if (!value || !maps.st || !maps.ti) return value;
    mark_constant_evaluated(*value);
    const bool in_arg = maps.template_arg_nesting > 0;
    const bool deduced_arg = in_arg && maps.template_arg_slot
        && maps.template_arg_param
        && nttp_type_is_deduced(*maps.template_arg_param);
    const bool typed_arg = in_arg && maps.template_arg_slot
        && !deduced_arg
        && (maps.template_arg_param || maps.template_arg_converted);
    // The member's type could not be compared with the value's.
    // wave-d10 — `value` with its own member reads folded (see below).
    // In an expression it IS what the later visit of the inlined slot
    // folds `value` into, so it is handed on in its place: folding both
    // would double the work at every link of a chain of member reads.
    NodePtr folded;
    auto settled = [&]() -> NodePtr {
        return folded && !in_arg ? std::move(folded) : std::move(value);
    };
    auto unproven = [&]() -> NodePtr {
        if (in_arg && !typed_arg && maps.alias_target_depth > 0)
            return nullptr;
        return settled();
    };
    if (!member_type) return unproven();
    SubstitutionResult mt =
        substitute(*member_type, mapping, pack_map, *maps.ti);
    if (!mt.ok || !mt.tree) return unproven();
    const Node* target = peel_type_alias_chain(
        mt.tree.get(), *maps.st, nullptr, maps.st->instance_registry());
    target = ast_helpers::peel_cv(target);
    if (target && target->kind == NodeKind::BuiltinType
        && target->keyword_id == KeywordId::Auto) {
        // A placeholder member has its initializer's type.
        return value;
    }
    if (!target || target->kind != NodeKind::BuiltinType
        || target->keyword_id == KeywordId::Void) {
        return unproven();
    }
    NodePtr source = infer_type(*value, *maps.st, nullptr,
                                maps.st->instance_registry());
    const Node* bare = ast_helpers::peel_cv(source.get());
    // wave-d10 — an initializer that reads ANOTHER member (`static
    // constexpr unsigned char e = a * 7;`) is typed only once that read
    // is folded, which happens after this one: `L<int>::a * 7` typed as
    // nothing, the read of `e` kept the `int` 308 instead of the
    // `unsigned char` 52, in an expression and in a template argument
    // alike. Typed (and, in an argument, valued) through a copy with its
    // reads folded as an expression's are; in a template argument the
    // returned tree keeps the original value, which the later visit
    // folds in the argument's own context.
    if (!bare || bare->kind != NodeKind::BuiltinType) {
        folded = fold_member_reads_in_copy(*value, member_type, maps);
        if (folded) {
            source = infer_type(*folded, *maps.st, nullptr,
                                maps.st->instance_registry());
            bare = ast_helpers::peel_cv(source.get());
        }
    }
    // `template <class B> constexpr bool v = One<B>::value;` with the `int`
    // that `One<B>` inherits: the read is left to the instance, its type and
    // its value are those of a copy that reads the base.
    NodePtr of_bases;
    if ((!bare || bare->kind != NodeKind::BuiltinType) && takes_a_member_value(*value)) {
        of_bases = fold_member_reads_in_copy(*value, member_type, maps, /*of_bases=*/true);
        if (!of_bases) of_bases = deep_copy(*value);
        if (!any_dependent_name_ref(*of_bases)) {
            bind_members_of_plain_classes(*of_bases, *maps.st);
            source = infer_type(*of_bases, *maps.st, nullptr, maps.st->instance_registry());
            bare = ast_helpers::peel_cv(source.get());
        }
    }
    const bool typed = bare && bare->kind == NodeKind::BuiltinType;
    if (!typed && (!takes_a_member_value(*value) || (in_arg && maps.alias_target_depth > 0))) return unproven();
    std::string want, have;
    if (!canonical::spell(*target, want, *maps.ti)
        || (typed && !canonical::spell(*bare, have, *maps.ti))) {
        return unproven();
    }
    if (want == have) return settled();
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::CastExpr;
    cast->start_loc = value->start_loc;
    cast->end_loc = value->end_loc;
    NodePtr ty = deep_copy(*target);
    ty->start_loc = value->start_loc;
    ty->end_loc = value->end_loc;
    cast->children.push_back(std::move(ty));
    cast->children.push_back(settled());
    if (!in_arg) return cast;
    // The cast the VALUE is read from: over the folded copy when the
    // original's reads are not folded yet.
    NodePtr folded_cast;
    if (of_bases) folded = std::move(of_bases);
    if (folded) {
        folded_cast = std::make_unique<Node>();
        folded_cast->kind = NodeKind::CastExpr;
        folded_cast->start_loc = cast->start_loc;
        folded_cast->end_loc = cast->end_loc;
        folded_cast->children.push_back(deep_copy(*cast->children[0]));
        folded_cast->children.push_back(std::move(folded));
    }
    const Node& valued = folded_cast ? *folded_cast : *cast;
    // The value after the conversion if that changes it. `unknown`: it may change it, and
    // the value is not known before the instance is there (`Num<sizeof(T)>::value`, `B::f()`).
    bool unknown = false;
    const auto changed_value = [&]() -> NodePtr {
        if (NodePtr lit = converted_value_literal(valued, *maps.ti)) return lit;
        if (nttp_value(valued, *maps.ti) || !semantics::int_kind_of(*target)
            || (typed && has_each_value_of(*target, *bare, *maps.ti))) return nullptr;
        const NodePtr lit = fold_template_arg(valued, *maps.st);
        const auto number = lit ? nttp_value(*lit, *maps.ti) : std::nullopt;
        NodePtr plain = number ? plain_int_literal(*number, *cast) : nullptr;
        unknown = !plain && maps.alias_target_depth == 0;
        return plain;
    };
    if (typed_arg) {
        // #2862 — the slot converts the member's VALUE, which is the
        // initializer already converted to the member's type
        // ([dcl.init.general]/16.9, [conv.integral]/3): `box<L<int>::uc>`
        // with `unsigned char uc = 300` is `box<44>`, `int a[L<int>::uc]`
        // an `int[44]`. Only a conversion that changes the value is
        // written out, as the plain literal a source `44` would be, so an
        // argument the conversion keeps stays spelled as before.
        if (NodePtr lit = changed_value()) return lit;
        return unknown ? std::move(cast) : std::move(cast->children[1]);
    }
    // The value as a literal of the member's type.
    const auto literal_of_member_type = [&]() -> NodePtr {
        NodePtr lit = is_floating_nttp_type(*target, *maps.ti)
            ? fold_floating_constant(valued, *maps.ti) : try_fold_constant(valued, *maps.ti);
        // `static constexpr int v = sizeof(T)` read as `A<C>::v` needs the layout.
        if (!lit) lit = fold_template_arg(valued, *maps.st);
        return lit;
    };
    const auto has_member_type = [&](const NodePtr& lit) {
        const NodePtr type = lit ? infer_type(*lit, *maps.st, nullptr, maps.st->instance_registry()) : nullptr;
        const Node* const bare_type = ast_helpers::peel_cv(type.get());
        std::string got;
        return bare_type && canonical::spell(*bare_type, got, *maps.ti) && got == want;
    };
    if (!deduced_arg) {
        // #2862 — `box<L<int>::uc + 1>`, a bit-field width
        // `L<int>::uc - 41`: a type that promotes to `int`
        // ([conv.prom]/1) is read as the `int` of the converted value,
        // written out when the conversion changes it.
        if (maps.template_arg_slot || promotes_to_int(*target, *maps.ti)) {
            if (NodePtr lit = changed_value()) return lit;
            if (unknown) return cast;
        } else if (NodePtr lit = literal_of_member_type(); has_member_type(lit)) {
            lit->start_loc = cast->start_loc;
            lit->end_loc = cast->end_loc;
            return lit;
        } else if (maps.alias_target_depth == 0) {
            return cast;
        }
        value = std::move(cast->children[1]);
        return unproven();
    }
    NodePtr lit = literal_of_member_type();
    if (!has_member_type(lit)) {
        // #2862 — no literal of the member's type (`short` has no
        // suffix): the argument is the converted value cast to that
        // type, `AV<(short)3>` as a source would write it, so a
        // `template<auto V>` deduces `short` ([temp.arg.nontype]/1).
        const auto to = nttp_value(lit ? *lit : valued, *maps.ti);
        NodePtr conv = to ? plain_int_literal(*to, *cast) : nullptr;
        if (!conv) {
            // The later fold types its literal by the cast.
            if (target->keyword_id == KeywordId::Int && semantics::int_kind_of(*target) == target::IntKind::Int)
                return cast;
            if (NodePtr number = changed_value()) {
                cast->children[1] = std::move(number);
                return cast;
            }
            if (unknown) return cast;
            value = std::move(cast->children[1]);
            return unproven();
        }
        cast->children[1] = std::move(conv);
        return cast;
    }
    lit->start_loc = cast->start_loc;
    lit->end_loc = cast->end_loc;
    return lit;
}

// Is `name`, in the class template `class_tdecl`, a function that has several
// declarations, so that no single one is pinned to it?
bool means_function(const Node& name, const SymbolTable* st, const Node* class_tdecl) {
    const Declaration* const cls = st ? st->primary_for_template_decl(class_tdecl) : nullptr;
    if (!cls || name.kind != NodeKind::NameRef) return false;
    const Scope* const members = class_scope_of(*cls);
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = members ? const_cast<Scope*>(members) : cls->owning_scope;
    const LookupResult found = lookup(*st, req);
    return std::any_of(found.candidates.begin(), found.candidates.end(),
                       [](const Declaration* d) { return d && d->kind == DeclKind::Function; });
}

// `make()(41)`, `R<int>::f(41)` for a closure `f`: the callee is no name of a type, so
// the call is no cast. (`std::size_t(-1)`, `A<int>::type(4)` are.)
bool calls_an_object(const Node& callee) {
    switch (callee.kind) {
    case NodeKind::CallExpr: case NodeKind::ParenExpr: case NodeKind::LambdaExpr:
    case NodeKind::MemberAccess: case NodeKind::SubscriptExpr: case NodeKind::TernaryExpr:
        return true;
    case NodeKind::QualifiedName: break;
    default: return false;
    }
    if (callee.children.size() < 2 || !callee.children.back()) return false;
    const auto no_type = [](const Declaration* d) {
        return d && (d->kind == DeclKind::Function || d->kind == DeclKind::Variable); };
    if (no_type(callee.resolved_decl) || no_type(callee.children.back()->resolved_decl)) return true;
    const Node* cls = callee.children[callee.children.size() - 2].get();
    if (cls && cls->kind == NodeKind::TemplateId && !cls->children.empty()) cls = cls->children[0].get();
    if (cls && cls->kind == NodeKind::QualifiedName && !cls->resolved_decl && !cls->children.empty()) cls = cls->children.back().get();
    const Declaration* const of = cls ? cls->resolved_decl : nullptr;
    const Scope* const members = of ? class_scope_of(*of) : nullptr;
    const auto* const named = members ? members->find_direct(callee.children.back()->text) : nullptr;
    return named && !named->empty() && std::all_of(named->begin(), named->end(), no_type);
}

NodePtr try_inline_alias_template(const Node& tid, const TargetMaps& maps);

// The answer to "is this static data member explicitly specialised for the
// arguments of the class it is read in?". `Spec` hands back that
// specialisation's VarDecl (it has an initialiser); `Undecided` — an
// unspellable argument or a specialisation without an initialiser (its
// definition is elsewhere) — means the member read must not be folded
// at all: the primary's value would be a guess.
enum class MemberSpecPick { None, Spec, Undecided };
NodePtr try_inline_class_member(const Node& qname, const TargetMaps& maps,
                                const Node** member_type_out = nullptr);
MemberSpecPick pick_static_member_specialization(const Node& primary_tdecl,
                                                 const Node& head,
                                                 std::string_view leaf,
                                                 const TargetMaps& maps,
                                                 const Node*& out_vd);

bool names_scalar(const Node* type);  // defined below

// Puts the initializer of `value`, converted to `type`, in for its name in `e`. False where
// `e` or `init` is not made of literals, built-in operators and template parameters.
bool with_value_for_name(NodePtr& e, const Node& type, const Node& init, bool in_value = false) {
    switch (e->kind) {
    case NodeKind::IntegerLit: case NodeKind::BoolLit: case NodeKind::CharLit:
        return true;
    case NodeKind::NameRef: {
        if (in_value || e->text != "value") return e->is_dependent;
        auto cast = std::make_unique<Node>();
        cast->kind = NodeKind::CastExpr;
        cast->start_loc = e->start_loc;
        cast->end_loc = e->end_loc;
        cast->children.push_back(deep_copy(type));
        cast->children.push_back(deep_copy(init));
        e = std::move(cast);
        return with_value_for_name(e->children[1], type, init, true);
    }
    case NodeKind::ParenExpr: case NodeKind::BinaryOp: case NodeKind::UnaryOp: case NodeKind::TernaryExpr:
        return std::all_of(e->children.begin(), e->children.end(),
                           [&](NodePtr& c) { return c && with_value_for_name(c, type, init, in_value); });
    default:
        return false;
    }
}

// The object `C()` converted to an arithmetic type is the constant `value` of its class `cd`
// when the class says nothing else: its conversion function, or that of its base, returns
// `value`, and it declares no constructor or destructor that does something and not the
// operator `operation`. `converts_to`: the type of the conversion function where `value` has
// another; `returned`: what it returns, computed from `value`.
bool converts_to_its_value(const Node& cd, const Node* operation, const Node*& converts_to, NodePtr& returned) {
    const Node* body = nullptr;
    bool based = false, conversion = false;
    for (const auto& c : cd.children) {
        if (c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList)) based = true;
        if (c && c->kind == NodeKind::ClassBody) body = c.get();
    }
    const Node* value = nullptr;
    const auto declared = [](const Node* m) {
        while (m && (m->kind == NodeKind::DeclModifierList || m->kind == NodeKind::TemplateDecl) && !m->children.empty())
            m = m->children.back().get();
        return m;
    };
    for (const auto& c : body ? body->children : cd.children) {
        const Node* const m = declared(c.get());
        if (body && m && m->kind == NodeKind::VarDecl && var_decl_name(*m) == "value") value = m;
    }
    const auto same_type = [&](const Node& a, const Node& b) {
        if (types_equal(a, b)) return true;
        for (const auto& c : body->children)   // `value_type`
            if (c && c->kind == NodeKind::UsingAliasDecl && c->children.size() >= 2 && c->children[0] && c->children[1]
                && a.kind == NodeKind::NameRef && a.text == c->children[0]->text) return types_equal(*c->children[1], b);
        return false;
    };
    const auto does_nothing = [](const Node& m) {   // `C() {}`
        return std::all_of(m.children.begin(), m.children.end(), [](const NodePtr& c) {
            return !c || (c->kind == NodeKind::ParamList || c->kind == NodeKind::Block
                              ? c->children.empty() : c->kind != NodeKind::MemInitList); });
    };
    for (const auto& c : body ? body->children : cd.children) {
        const Node* const m = body ? declared(c.get()) : nullptr;
        if (!m) continue;
        if ((m->kind == NodeKind::CtorDef || m->kind == NodeKind::CtorDecl || m->kind == NodeKind::DtorDef
             || m->kind == NodeKind::DtorDecl) && !m->is_defaulted && !does_nothing(*m)) return false;
        if ((m->kind != NodeKind::FuncDef && m->kind != NodeKind::FuncDecl) || m->children.size() < 2 || !m->children[1]
            || m->children[1]->kind != NodeKind::OperatorName) continue;
        const Node& name = *m->children[1];
        if (name.children.empty()) {
            if (operation && name.punct_id == operation->punct_id) return false;
            continue;
        }
        const Node* const block = m->kind == NodeKind::FuncDef ? m->children.back().get() : nullptr;
        const Node* const ret = block && block->kind == NodeKind::Block && block->children.size() == 1
            ? block->children[0].get() : nullptr;
        const Node* const e = ret && ret->kind == NodeKind::ReturnStmt && ret->children.size() == 1
            ? ast_helpers::peel_parens(ret->children[0].get()) : nullptr;
        if (conversion || c->kind == NodeKind::TemplateDecl || !e || !value || !value->children[0] || !name.children[0])
            return false;
        if (!same_type(*name.children[0], *value->children[0])) {
            if (name.children[0]->kind != NodeKind::BuiltinType) return false;
            converts_to = name.children[0].get();
        }
        const Node* const init = var_decl_init(*value);
        if (!(e->kind == NodeKind::NameRef && e->text == "value") && !(init && types_equal(*e, *init))) {
            // `return value + 1;`
            if (!init || !names_scalar(value->children[0].get())) return false;
            returned = deep_copy(*e);
            if (!with_value_for_name(returned, *value->children[0], *init)) return false;
            converts_to = name.children[0].get();
        }
        conversion = true;
    }
    return conversion || based;
}

// What the constant is read for: `C<…>::value`, or the object `C<…>()` that is converted to an
// arithmetic type, perhaps as an operand of `operation`.
struct ReadFor {
    bool object = false;
    const Node* operation = nullptr;
};
NodePtr inline_value_alias_expr(const Node& head, const Node& loc_from,
                                const TargetMaps& maps, ReadFor read = {}) {
    const bool for_object = read.object;
    std::string_view nm = template_id_name(head);
    // Direct short-circuit — when the head IS `integral_constant<…,V>`
    // or `bool_constant<EXPR>`, the underlying class would just
    // re-extract the last arg. Skip the class-template lookup so the
    // fold succeeds without value_alias_classes carrying an entry for
    // the template alias itself.
    if (head.children.size() >= 2 && head.children[0]
        && standard_constant_template(*head.children[0])) {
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
                stamp_literal_as_type(*copy, *args.children[0], *maps.ti);
            }
            copy->start_loc = loc_from.start_loc;
            copy->end_loc = loc_from.end_loc;
            return copy;
        }
    }
    // #2058 (round 3, G1) — the template the head's pin names, not the
    // first same-named one (`value_alias_template_for_use`).
    const Node* primary_tdecl = value_alias_template_for_use(head, maps);
    if (!primary_tdecl) {
        // A user alias template has its own definition. Expand it by
        // the same pin-checked alias engine as ordinary type uses,
        // then let the value fold read the resulting class.
        NodePtr target = try_inline_alias_template(head, maps);
        if (!target) return nullptr;
        auto qualified = std::make_unique<Node>();
        qualified->kind = NodeKind::QualifiedName;
        qualified->start_loc = loc_from.start_loc;
        qualified->end_loc = loc_from.end_loc;
        qualified->children.push_back(std::move(target));
        if (for_object) {
            qualified->kind = NodeKind::CallExpr;
            qualified->children.push_back(std::make_unique<Node>());
            qualified->children.back()->kind = NodeKind::ArgList;
            return qualified;
        }
        auto value = std::make_unique<Node>();
        value->kind = NodeKind::NameRef;
        value->text = "value";
        qualified->children.push_back(std::move(value));
        return qualified;
    }
    if (may_name_unplaced_specialization(head, *primary_tdecl, maps)) return nullptr;
    if (NodePtr full = with_class_defaults(head, *primary_tdecl, maps)) {
        return inline_value_alias_expr(*full, loc_from, maps, read);
    }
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
            || has_unresolved_decltype_argument(*head.children[1], maps.st))) {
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
    if (head.children.size() >= 2 && head.children[1]) {
        switch (pick_specialization_for_fold(maps, *primary_tdecl,
                                             *head.children[1],
                                             spec_match, pad_storage,
                                             nullptr,
                                             enclosing_of_head(
                                                 *primary_tdecl, head, maps))) {
        case FoldSpecPick::Spec:
            body_tdecl = spec_match.spec->ast_node;
            used_spec = true;
            break;
        case FoldSpecPick::Undecided:
            return nullptr;   // #2033 / #2058 — undecided, not the primary
        case FoldSpecPick::Primary:
            break;
        }
    }
    const Node* cd = class_decl_from_spec_or_template(*body_tdecl);
    const Node* converts_to = nullptr;
    NodePtr returned;
    if (!cd || (for_object && !converts_to_its_value(*cd, read.operation, converts_to, returned))) return nullptr;
    // A `value` explicitly specialised for these arguments (`template <>
    // const int C<int>::value = 7;`) is read by the member fold, which
    // knows such definitions; the class's own initialiser is not it.
    if (const Node* spec_vd = nullptr;
        declares_own_value(*cd)
        && pick_static_member_specialization(*primary_tdecl, head, "value",
                                             maps, spec_vd)
               != MemberSpecPick::None) {
        if (for_object) return nullptr;
        Node qualified;
        qualified.kind = NodeKind::QualifiedName;
        qualified.start_loc = loc_from.start_loc;
        qualified.end_loc = loc_from.end_loc;
        qualified.children.push_back(deep_copy(head));
        auto leaf = std::make_unique<Node>();
        leaf->kind = NodeKind::NameRef;
        leaf->text = "value";
        leaf->start_loc = loc_from.start_loc;
        leaf->end_loc = loc_from.end_loc;
        qualified.children.push_back(std::move(leaf));
        return try_inline_class_member(qualified, maps, nullptr);
    }
    const Node* expr = returned ? returned.get() : extract_value_expr(*cd, &maps.collected->type_aliases);
    // Fallback for the indirection chain `: AnotherValueAliasClass<...>`
    // — used by traits like `uses_allocator<T, A>` whose body is
    // `: __impl<T, A>` where `__impl` is itself a value-alias class
    // template. Synthesize `<base>::value` as the value expression so
    // the trait-fold's `rewrite` loop can re-fold one more hop.
    NodePtr synth_expr;
    if (!expr && !declares_own_value(*cd)) {
        for (const auto& c : cd->children) {
            if (!c || c->kind != NodeKind::BaseSpec) continue;
            if (c->children.empty()) break;
            const Node* base = value_alias_base(c->children[0].get(), &maps.collected->type_aliases);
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
            if (!maps.collected->value_alias_classes.count(base_name)
                && !maps.collected->alias_templates.count(base_name)) break;
            auto qn = std::make_unique<Node>();
            qn->kind = NodeKind::QualifiedName;
            qn->start_loc = base->start_loc;
            qn->end_loc = base->end_loc;
            qn->children.push_back(deep_copy(*base));
            auto vleaf = std::make_unique<Node>();
            qn->kind = for_object ? NodeKind::CallExpr : NodeKind::QualifiedName;
            vleaf->kind = for_object ? NodeKind::ArgList : NodeKind::NameRef;
            if (!for_object) vleaf->text = "value";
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
        if (!spec_match.spec_pack_mapping.empty()) {
            // #2137 — the spec's OWN pack binding (CB-218's rule in
            // `try_inline_class_member`, which this arm had missed):
            // the primary's trailing pack absorbs ALL tail arguments,
            // so for `is_alt<T, U, Ts...>` matched by `is_alt<short,
            // int, long>` a primary rebuild bound `Ts = {int, long}`
            // instead of `{long}` and the recursive `is_alt<T,
            // Ts...>::value` substituted back to the request itself —
            // the fold never made progress.
            pack_map = std::move(spec_match.spec_pack_mapping);
        } else {
            // The spec-deduce path surfaced no pack_map; rebuild
            // from the primary template using the request head to
            // pick up tail-arg → pack bindings.
            SubstitutionMap throwaway;
            build_mapping(*primary_tdecl, head, throwaway, *maps.ti, &pack_map,
                          &owned_defaults);
        }
    } else {
        if (!build_mapping(*primary_tdecl, head, mapping, *maps.ti, &pack_map,
                           &owned_defaults)) {
            return nullptr;
        }
    }
    const NodePtr in_class = in_class_of_head(*expr, head, *primary_tdecl,
                                              *body_tdecl, maps);
    SubstitutionResult sub =
        substitute(in_class ? *in_class : *expr, mapping, pack_map,
                   injected_name_of(head, *primary_tdecl, *body_tdecl, maps), *maps.ti);
    if (!sub.ok || !sub.tree) return nullptr;
    if (!give_requirements_to_instance(*sub.tree, head, maps)) return nullptr;
    if (is_member_initializer_of(*cd, expr)) {
        sub.tree = requalify_lifted_initializer(std::move(sub.tree), *cd,
                                                expr, head, mapping,
                                                pack_map, *maps.ti, maps.st);
    }
    sub.tree->start_loc = loc_from.start_loc;
    sub.tree->end_loc = loc_from.end_loc;
    NodePtr value = keep_member_value_type(std::move(sub.tree),
                                           member_type_of_initializer(*cd, expr),
                                           mapping, pack_map, maps);
    if (!value || !converts_to) return value;
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::CastExpr;
    cast->start_loc = loc_from.start_loc;
    cast->end_loc = loc_from.end_loc;
    cast->children.push_back(deep_copy(*converts_to));
    cast->children.push_back(std::move(value));
    return cast;
}

// Try to recognise `<head>::value` where head ends up being a
// TemplateId for a value-alias class. The head may itself be a
// TemplateId directly, or a NameRef that re-targets onto one via a
// `using` alias (e.g. `using two_t = integral_constant<int, 2>`).
// On match, returns the EXPR with template parameters substituted
// by the call args.
NodePtr try_inline_type_alias(const Node& qname, const TargetMaps& maps,
                              bool any_member = false);

NodePtr try_inline_value_alias(
    const Node& qname,
    const TargetMaps& maps) {
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    const Node& leaf = *qname.children.back();
    if (leaf.kind != NodeKind::NameRef || leaf.text != "value") {
        return nullptr;
    }
    if (const NodePtr read = named_through_class(qname)) {
        return try_inline_value_alias(*read, maps);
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
// Does the class body of `cd` declare `name` in any form a member
// lookup stops at ([class.member.lookup]/4: the declaration set of the
// class itself, before any base is looked at)? A data member, a member
// function (template), a nested class or enumeration, an enumerator of
// an unscoped member enumeration, a member alias, a using-declaration
// naming it, or a member of an anonymous union.
//
// Plain recursive functions, not a recursive generic lambda: a lambda
// written inside a generic lambda lives in a function-template instance
// (`operator()<…>`), whose per-instance closure class the lowerer
// collects again on every later late member-template instantiation —
// each one then re-ran the whole-module class passes, and lowering the
// self-interpretation rungs went quadratic (scopes: 5 min -> > 45 min).
bool child_named(const Node& m, std::size_t i, std::string_view name) {
    return m.children.size() > i && m.children[i]
           && m.children[i]->kind == NodeKind::NameRef
           && m.children[i]->text == name;
}
bool class_body_members_declare(const Node& body, std::string_view name) {
    for (const auto& member : body.children) {
        const Node* m = member.get();
        while (m && (m->kind == NodeKind::DeclModifierList
                     || m->kind == NodeKind::TemplateDecl)
               && !m->children.empty()) {
            m = m->children.back().get();
        }
        if (!m) continue;
        switch (m->kind) {
        case NodeKind::VarDecl:
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
        case NodeKind::TypedefDecl:
            if (child_named(*m, 1, name)) return true;
            break;
        case NodeKind::UsingAliasDecl:
            if (child_named(*m, 0, name)) return true;
            break;
        case NodeKind::ClassDecl:
            if (child_named(*m, 0, name)) return true;
            if (m->children.empty() || !m->children[0]
                || m->children[0]->kind == NodeKind::ClassBody) {
                for (const auto& c : m->children) {
                    if (c && c->kind == NodeKind::ClassBody
                        && class_body_members_declare(*c, name)) {
                        return true;
                    }
                }
            }
            break;
        case NodeKind::EnumDecl:
            for (const auto& e : m->children) {
                if (!e) continue;
                if (e->kind == NodeKind::NameRef && e->text == name) {
                    return true;
                }
                if (m->keyword_id != KeywordId::Class
                    && e->kind == NodeKind::Enumerator
                    && !e->children.empty() && e->children[0]
                    && e->children[0]->kind == NodeKind::NameRef
                    && e->children[0]->text == name) {
                    return true;
                }
            }
            break;
        case NodeKind::UsingDecl:
            for (const auto& c : m->children) {
                const Node* nm = c.get();
                if (nm && nm->kind == NodeKind::QualifiedName
                    && !nm->children.empty()) {
                    nm = nm->children.back().get();
                }
                if (nm && nm->kind == NodeKind::NameRef
                    && nm->text == name) {
                    return true;
                }
            }
            break;
        default:
            break;
        }
    }
    return false;
}
bool class_body_declares(const Node& cd, std::string_view name) {
    // The injected-class-name ([class.pre]/2) is a member too: `Arith<
    // float>::Arith` names the class (its constructors), not a member
    // of `Base<float>`.
    if (!cd.children.empty() && cd.children[0]) {
        const Node& head = *cd.children[0];
        std::string_view own = head.kind == NodeKind::NameRef
                                   ? head.text
                                   : template_id_name(head);
        if (!own.empty() && own == name) return true;
    }
    for (const auto& c : cd.children) {
        if (c && c->kind == NodeKind::ClassBody
            && class_body_members_declare(*c, name)) {
            return true;
        }
    }
    return false;
}

// The value of an inherited member read, kept only when its TYPE is
// certain without the member's declaration: the member is declared
// `bool` (cv allowed) and the folded initialiser is bool-valued as
// written — a `true`/`false`, a comparison, `!`, `&&` / `||`, or a
// type-trait intrinsic — or an integer literal, which is converted
// ([conv.bool]). Anything else (an `int` / `long` / class member, `T(7)`,
// a call) would lose the member's type in the fold (the member fold
// returns the initialiser, not a value of the member's type), so the
// read is left to the instantiator, which types it from the
// declaration.
bool bool_valued_shape(const Node& e) {
    switch (e.kind) {
    case NodeKind::BoolLit:
        return true;
    case NodeKind::ParenExpr:
        return e.children.size() == 1 && e.children[0]
               && bool_valued_shape(*e.children[0]);
    case NodeKind::UnaryOp:
        return e.punct_id == PunctuatorId::LogicalNot;
    case NodeKind::BinaryOp:
        switch (e.punct_id) {
        case PunctuatorId::Equal: case PunctuatorId::NotEqual:
        case PunctuatorId::Less: case PunctuatorId::Greater:
        case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
        case PunctuatorId::LogicalAnd: case PunctuatorId::LogicalOr:
            return true;
        default:
            return false;
        }
    case NodeKind::CallExpr: {
        if (e.children.empty() || !e.children[0]
            || e.children[0]->kind != NodeKind::NameRef) {
            return false;
        }
        std::string_view nm = e.children[0]->text;
        return nm.rfind("__is_", 0) == 0 || nm.rfind("__has_", 0) == 0;
    }
    default:
        return false;
    }
}
NodePtr bool_member_value(const Node* declared, NodePtr value) {
    if (!declared || !value) return nullptr;
    const Node* t = declared;
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->kind != NodeKind::BuiltinType
        || t->keyword_id != KeywordId::Bool) {
        return nullptr;
    }
    if (value->kind == NodeKind::IntegerLit) {
        auto b = std::make_unique<Node>();
        b->kind = NodeKind::BoolLit;
        b->keyword_id = value->int_value != 0 ? KeywordId::True
                                              : KeywordId::False;
        b->int_value = value->int_value != 0 ? 1 : 0;
        b->start_loc = value->start_loc;
        b->end_loc = value->end_loc;
        return b;
    }
    return bool_valued_shape(*value) ? std::move(value) : nullptr;
}

// `member_type_out` (optional): the member's DECLARED type node as
// written in its class, set when the read folds.

// A name nothing bound: neither pinned to a declaration nor a template
// parameter (`const __underlying_type(S)` parses today as a function
// type whose return type is the bare NAME `__underlying_type`).
bool has_unbound_name(const Node& n) {
    // `std::integral_constant`: the name found is what is bound.
    if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children.back()
        && (n.resolved_decl || n.children.back()->resolved_decl)) {
        for (const auto& c : n.children)
            if (c && c->kind != NodeKind::NameRef && has_unbound_name(*c)) return true;
        return false;
    }
    // The member of a specialization, `If<V, A, B>::type`, is looked up when it is read.
    if (n.kind == NodeKind::QualifiedName && n.children.size() == 2 && n.children[0]
        && n.children[0]->kind == NodeKind::TemplateId) return has_unbound_name(*n.children[0]);
    if (n.kind == NodeKind::NameRef && !n.resolved_decl && !n.is_dependent) {
        return true;
    }
    for (const auto& c : n.children) {
        if (c && has_unbound_name(*c)) return true;
    }
    return false;
}

// `Tmpl<args>::name` where the class `Tmpl<args>` selects declares no
// `name` of its own: member lookup continues in its base
// ([class.member.lookup]/5), so the read IS `Base::name` with the
// base-specifier substituted under the same mapping —
// `template<class S> struct info<S, true> : info<__underlying_type(S)>
// {};` makes `info<E>::sgn` the base's `sgn`. This returns that
// `Base<…>::name` spelling; the caller folds it through the same
// member fold and keeps only a folded VALUE (a chain of single bases
// is several such steps), so a name the base declares as anything
// else — a function, a type, a constructor — is never respelled. Only
// for a SINGLE non-pack base: with several bases the name may be found
// in more than one subobject (ambiguous) or in one this fold cannot
// tell apart without the bases' own lookups, and the read is left
// unfolded, as before. Null when the base still names a template
// parameter.
NodePtr inherited_member_read(const Node& cd, const Node& qname,
                              std::string_view name,
                              const SubstitutionMap& mapping,
                              const SubstitutionPackMap& pack_map,
                              SymbolTable& st,
                              const target::TargetInfo& ti) {
    const Node* base_spec = nullptr;
    for (const auto& c : cd.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) return nullptr;
        if (c->kind != NodeKind::BaseSpec) continue;
        if (base_spec) return nullptr;
        base_spec = c.get();
    }
    if (!base_spec) return nullptr;
    const Node* base_type = nullptr;
    for (const auto& c : base_spec->children) {
        if (!c) continue;
        if (c->kind == NodeKind::TemplateId || c->kind == NodeKind::NameRef
            || c->kind == NodeKind::QualifiedName) {
            base_type = c.get();
        }
        break;
    }
    if (!base_type) return nullptr;
    SubstitutionResult sub = substitute(*base_type, mapping, pack_map, ti);
    if (!sub.ok || !sub.tree || any_dependent_name_ref(*sub.tree)) {
        return nullptr;
    }
    // `F<N> : k<N * F<N - 1>::value>` with `template <int N> using k = ic<int, N>;`.
    for (int hop = 0; hop < 16; ++hop) {
        const Declaration* const alias = alias_template_of(*sub.tree);
        NodePtr target = alias ? expand_alias_template_pattern(*sub.tree, *alias) : nullptr;
        if (!target) break;
        sub.tree = std::move(target);
    }
    // The base is named as the pipeline would have it: its type
    // intrinsics reduced (`info<__underlying_type(E)>` is `info<int>`).
    // A base still holding a name nothing bound has no identity yet,
    // and a member read through it would pick its specialisation on a
    // guess (the primary): left unfolded, as before.
    Node holder;
    holder.kind = NodeKind::TemplateArgList;
    holder.children.push_back(std::move(sub.tree));
    fold_intrinsics(holder, st);
    bind_members_of_plain_classes(holder, st);   // `If<Z::value, A, B>::type`
    if (holder.children.size() != 1 || !holder.children[0]
        || has_unbound_name(*holder.children[0])) {
        return nullptr;
    }
    sub.tree = std::move(holder.children[0]);
    auto qn = std::make_unique<Node>();
    qn->kind = NodeKind::QualifiedName;
    qn->start_loc = qname.start_loc;
    qn->end_loc = qname.end_loc;
    qn->is_global_qualified = false;
    qn->children.push_back(std::move(sub.tree));
    auto leaf = std::make_unique<Node>();
    leaf->kind = NodeKind::NameRef;
    leaf->text = name;
    leaf->start_loc = qname.end_loc;
    leaf->end_loc = qname.end_loc;
    qn->children.push_back(std::move(leaf));
    return qn;
}

// Do the template-ids `head` and `tid` of the template `primary_tdecl`
// give it the same arguments? Both lists are bound against its
// parameters, defaults filled, and compared as an instance key spells
// them.
enum class SameArguments { No, Yes, Undecided };
SameArguments compare_template_arguments(const Node& primary_tdecl,
                                         const Node& head, const Node& tid,
                                         const target::TargetInfo& ti) {
    if (primary_tdecl.children.empty() || !primary_tdecl.children[0]
        || primary_tdecl.children[0]->kind != NodeKind::TemplateParamList) {
        return SameArguments::Undecided;
    }
    const Node& params = *primary_tdecl.children[0];
    SubstitutionMap use_map;
    SubstitutionPackMap use_packs;
    std::vector<NodePtr> use_owned;
    SubstitutionMap spec_map;
    SubstitutionPackMap spec_packs;
    std::vector<NodePtr> spec_owned;
    if (!build_mapping(primary_tdecl, head, use_map, ti, &use_packs,
                       &use_owned)
        || !build_mapping(primary_tdecl, tid, spec_map, ti,
                          &spec_packs, &spec_owned)) {
        return SameArguments::Undecided;
    }
    for (const auto& p : params.children) {
        const Node* pn = p ? ast_helpers::template_param_name_node(*p)
                           : nullptr;
        if (!pn) return SameArguments::Undecided;
        std::vector<const Node*> a;
        std::vector<const Node*> b;
        if (p->is_pack) {
            auto ua = use_packs.find(pn->text);
            auto sb = spec_packs.find(pn->text);
            if (ua != use_packs.end()) a = ua->second;
            if (sb != spec_packs.end()) b = sb->second;
        } else {
            auto ua = use_map.find(pn->text);
            auto sb = spec_map.find(pn->text);
            if (ua == use_map.end() || sb == spec_map.end()) {
                return SameArguments::Undecided;
            }
            a.push_back(ua->second);
            b.push_back(sb->second);
        }
        if (a.size() != b.size()) return SameArguments::No;
        for (std::size_t k = 0; k < a.size(); ++k) {
            std::string sa;
            std::string sb;
            if (!a[k] || !b[k] || !canonical::spell(*a[k], sa, ti)
                || !canonical::spell(*b[k], sb, ti)) {
                return SameArguments::Undecided;
            }
            if (sa != sb) {
                // A default that still names a parameter of the class around.
                return any_dependent_name_ref(*a[k]) || any_dependent_name_ref(*b[k])
                    ? SameArguments::Undecided : SameArguments::No;
            }
        }
    }
    return SameArguments::Yes;
}

// The template-id of step `k` of `path`, a member of the class the steps before
// it name: with the arguments it leaves to defaults written out as that class
// has them, `O<int>::M<char>` as `O<int>::M<char, int>` for
// `template <class U, class W = T> struct M;`. As written when no default names
// that class, or the class is not known.
NodePtr step_with_class_defaults(const std::vector<PathStep>& path, std::size_t k,
                                 const Node& tdecl, const TargetMaps& maps) {
    NodePtr named = deep_copy(*path[k].tid);
    if (named->children[0]->kind == NodeKind::NameRef && k > 0) {
        auto through = std::make_unique<Node>();
        through->kind = NodeKind::QualifiedName;
        through->start_loc = named->start_loc;
        through->end_loc = named->end_loc;
        for (std::size_t i = 0; i < k; ++i) {
            const Node* step = path[i].tid ? path[i].tid : path[i].node;
            if (!step) return named;
            if (path[i].tid && step->children[0]->kind == NodeKind::QualifiedName)
                through->children.clear();              // it spells the steps before
            through->children.push_back(deep_copy(*step));
        }
        through->children.push_back(std::move(named->children[0]));
        named->children[0] = std::move(through);
    }
    NodePtr full = with_class_defaults(*named, tdecl, maps);
    return full ? std::move(full) : std::move(named);
}

// `compare_template_arguments` for `use` and `spec` as written and with the
// defaults of the class around written out. That needs both: `M<char>` with a
// default that is left on both sides has the same arguments in one class.
SameArguments compare_completed_arguments(const Node& tdecl, const Node& use, const Node& spec,
                                          const Node& full_use, const Node& full_spec,
                                          const target::TargetInfo& ti) {
    const std::size_t all = tdecl.children[0]->children.size();
    const bool known = full_use.children[1]->children.size() >= all
        && full_spec.children[1]->children.size() >= all;
    return compare_template_arguments(tdecl, known ? full_use : use, known ? full_spec : spec, ti);
}

// The same for a step of each of two paths.
SameArguments compare_step_arguments(const Node& tdecl, const std::vector<PathStep>& use,
                                     std::size_t u, const std::vector<PathStep>& spec,
                                     std::size_t s, const TargetMaps& maps) {
    if (tdecl.children.empty() || !tdecl.children[0]) return SameArguments::Undecided;
    const NodePtr full_use = step_with_class_defaults(use, u, tdecl, maps);
    NodePtr full_spec = step_with_class_defaults(spec, s, tdecl, maps);
    const SameArguments written = compare_completed_arguments(tdecl, *use[u].tid, *spec[s].tid, *full_use,
                                                              *full_spec, *maps.ti);
    if (written == SameArguments::Yes || maps.cur_inline_depth + 1 >= kMaxInlineDepth) return written;
    // `template <> template <> int Y<int>::w<In<In<3>::v>>` is the one of `w<In<3>>`.
    const NodePtr values = deep_copy(*spec[s].tid);
    bool wants = false;
    for (Node* const tid : {values.get(), full_spec.get()}) {
        Node& list = *tid->children[1];
        if (std::none_of(list.children.begin(), list.children.end(), [&](const NodePtr& a) {
                return a && nested_nttp_arg_wants_evaluation(*a, *maps.ti); })) continue;
        wants = true;
        const std::size_t size = list.children.size();
        evaluate_arg_copies(maps, list, tdecl.children[0].get(), maps.cur_inline_depth,
                            [](const std::vector<const Node*>&) { return false; });
        if (list.children.size() != size) return SameArguments::Undecided;
    }
    return wants ? compare_completed_arguments(tdecl, *use[u].tid, *values, *full_use, *full_spec, *maps.ti) : written;
}

bool name_class_of_step(std::vector<PathStep>& path, const TargetMaps& maps,
                        std::vector<NodePtr>& owned);

// May `head`, a template-id of the class template `primary_tdecl`, name a
// specialisation that is in no list of it, `template <> template <> struct
// O<int>::M<char> { … };`? The instance is made from that one, so a fold must
// leave the member to be read there.
bool may_name_unplaced_specialization(const Node& head, const Node& primary_tdecl,
                                      const TargetMaps& maps) {
    const Declaration* primary =
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr;
    if (!primary || !primary->owning_scope || primary->owning_scope->kind != ScopeKind::Class)
        return false;
    if (maps.st->qualified_specializations_named(primary->name).empty()) return false;
    std::vector<PathStep> use;
    std::vector<NodePtr> owned;
    if (!path_steps(head, use)) return true;
    name_class_of_step(use, maps, owned);
    for (const Node* args : maps.st->qualified_specializations_named(primary->name)) {
        const Node* written = maps.st->qualified_specialization_head(args);
        std::vector<PathStep> spec;
        if (!written || !path_steps(*written, spec)) return true;
        // From the template outwards: one step with other arguments is enough.
        bool other = false;
        const Declaration* cls = primary;
        for (std::size_t k = 1; !other && cls && k <= use.size() && k <= spec.size(); ++k) {
            const std::size_t u = use.size() - k;
            const std::size_t s = spec.size() - k;
            if (use[u].name != spec[s].name) break;       // an alias, a base
            if (use[u].tid && spec[s].tid && cls->template_decl_node
                && !any_dependent_name_ref(*use[u].tid->children[1])
                && !any_dependent_name_ref(*spec[s].tid->children[1])) {
                other = compare_step_arguments(*cls->template_decl_node, use, u, spec, s, maps)
                    == SameArguments::No;
            }
            const Scope* around = cls->owning_scope;
            while (around && around->kind == ScopeKind::TemplateParams) around = around->parent;
            cls = around && around->kind == ScopeKind::Class ? around->owning_decl : nullptr;
        }
        if (!other) return true;
    }
    return false;
}

// Do only the arguments filled from defaults keep `head` waiting for an instance,
// `O<T>::M<char, T>` in a template with a parameter `T`, and has the template no
// specialisation they could choose? Its member is read from the template then,
// for that `T`.
bool only_defaults_wait(const Node& head, const Node& primary_tdecl,
                        const TargetMaps& maps) {
    for (const auto& a : head.children[1]->children) {
        if (a && !a->is_default_filled_arg
            && (any_dependent_name_ref(*a)
                || has_unresolved_decltype_argument(*a, maps.st))) return false;
    }
    const Declaration* primary =
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr;
    return primary && maps.st->specializations_of(primary).empty()
        && maps.st->qualified_specializations_named(primary->name).empty();
}

// Does an explicit specialisation of the static data member `leaf`
// (`member_specializations`) name the class `head` denotes?
MemberSpecPick pick_member_specialization(const Node& primary_tdecl,
                                          const Node& head,
                                          std::string_view leaf,
                                          const TargetMaps& maps,
                                          const Node*& out_vd) {
    if (maps.collected->member_specializations.empty()) return MemberSpecPick::None;
    const std::string leaf_s(leaf);
    const Declaration* owner = member_definition_owner(
        maps.st ? maps.st->primary_for_template_decl(&primary_tdecl) : nullptr,
        maps.st);
    if (!owner) return MemberSpecPick::None;
    auto it = maps.collected->member_specializations.find(std::make_pair(owner, leaf_s));
    if (it == maps.collected->member_specializations.end()) return MemberSpecPick::None;
    std::vector<PathStep> use;
    if (!path_steps(head, use) || !use.back().tid) return MemberSpecPick::Undecided;
    for (const Node* vd : it->second) {
        std::vector<PathStep> spec;
        if (!path_steps(*vd->children[1], spec) || spec.size() < 2
            || !spec[spec.size() - 2].tid) return MemberSpecPick::Undecided;
        switch (compare_step_arguments(primary_tdecl, use, use.size() - 1, spec,
                                       spec.size() - 2, maps)) {
        case SameArguments::Undecided: return MemberSpecPick::Undecided;
        case SameArguments::No: continue;
        case SameArguments::Yes: break;
        }
        if (vd->children.size() < 3 || !vd->children[2]) {
            return MemberSpecPick::Undecided;
        }
        out_vd = vd;
        return MemberSpecPick::Spec;
    }
    return MemberSpecPick::None;
}

// Rewrite the class that starts `path` into the one whose member the next
// step names: an alias by its target, a class that does not declare that
// name by its one base (`D::vt<long>`, `DT<int>::vt<long>`). Any other name
// is left as written. True when the class then in front declares the name.
// `owned` keeps a base read with the arguments of a class template.
bool name_class_of_step(std::vector<PathStep>& path, const TargetMaps& maps,
                        std::vector<NodePtr>& owned) {
    for (int hop = 0; hop < 16; ++hop) {
        std::size_t k = 0;
        while (k + 1 < path.size() && !path[k].tid && path[k].node
               && path[k].node->resolved_decl
               && path[k].node->resolved_decl->kind == DeclKind::Namespace) {
            ++k;
        }
        if (k + 1 >= path.size() || !path[k].node) return false;
        const Node* tid = path[k].tid;
        const Node* target = tid ? path[k].node
            : alias_head_target(path[k].node, k ? path[k - 1].node : nullptr,
                                maps);
        if (target == path[k].node) {
            const Declaration* d = tid ? pinned_class_template(*tid, maps.st)
                                       : path[k].node->resolved_decl;
            // Which specialisation the arguments choose is not asked here.
            if (!d || d->kind != DeclKind::Type
                || (tid && !maps.st->specializations_of(d).empty())) {
                return false;
            }
            const Node* tdecl = tid ? d->template_decl_node.get() : nullptr;
            const Node* cd = tid
                ? (tdecl ? class_decl_from_spec_or_template(*tdecl) : nullptr)
                : d->ast_node;
            if (!cd || cd->kind != NodeKind::ClassDecl) return false;
            if (class_body_declares(*cd, path[k + 1].name)) return true;
            target = nullptr;
            for (const auto& c : cd->children) {
                if (!c || c->kind != NodeKind::BaseSpec) continue;
                if (target || c->children.empty()) return false;
                target = c->children[0].get();
            }
            if (tid && target) {
                SubstitutionMap mapping;
                SubstitutionPackMap packs;
                std::vector<NodePtr> defaults;
                if (any_dependent_name_ref(*tid->children[1])
                    || !build_mapping(*tdecl, *tid, mapping, *maps.ti, &packs,
                                      &defaults)) {
                    return false;
                }
                SubstitutionResult base =
                    substitute(*target, mapping, packs, *maps.ti);
                if (!base.ok || !base.tree) return false;
                owned.push_back(std::move(base.tree));
                target = owned.back().get();
            }
        }
        std::vector<PathStep> steps;
        if (!target || !path_steps(*target, steps)) return false;
        path.erase(path.begin(),
                   path.begin() + static_cast<std::ptrdiff_t>(k + 1));
        path.insert(path.begin(), steps.begin(), steps.end());
    }
    return false;
}

// The classes the steps of `path` name, each a member of the one before it;
// null for a namespace, for the last step's data member and for a step not
// known. The class in front is `named` to declare the step after it.
std::vector<const Declaration*> classes_of_path(
        const std::vector<PathStep>& path, bool named, const TargetMaps& maps) {
    std::vector<const Declaration*> out(path.size(), nullptr);
    std::size_t k = 0;
    while (k < path.size() && !path[k].tid && path[k].node
           && path[k].node->resolved_decl
           && path[k].node->resolved_decl->kind == DeclKind::Namespace) {
        ++k;
    }
    if (!named || k >= path.size()) return out;
    const Declaration* cls = path[k].tid
        ? pinned_class_template(*path[k].tid, maps.st)
        : path[k].node ? path[k].node->resolved_decl : nullptr;
    while (cls && cls->kind == DeclKind::Type) {
        out[k] = cls;
        if (++k >= path.size()) break;
        const Scope* body = class_scope_of(*cls);
        const auto* found = body ? body->find_direct(path[k].name) : nullptr;
        cls = found && !found->empty() ? found->front() : nullptr;
        if (cls && cls->template_decl_node) {
            cls = member_definition_owner(cls, maps.st);
        }
        if (cls && (path[k].tid != nullptr)
                       != (cls->template_decl_node != nullptr)) {
            break;
        }
    }
    return out;
}

// The member template a template-id with no pin names through its class,
// `DT<int>::In<char>`: the bare name `In` may be any class's.
const Declaration* member_class_template_of(const Node& tid,
                                            const TargetMaps& maps) {
    if (!maps.st || tid.children.empty() || !tid.children[0]
        || tid.children[0]->kind != NodeKind::QualifiedName
        || !names_several_templates(template_id_name(tid), maps)) {
        return nullptr;
    }
    std::vector<PathStep> path;
    std::vector<NodePtr> bases;
    if (!path_steps(tid, path) || !name_class_of_step(path, maps, bases)) {
        return nullptr;
    }
    return classes_of_path(path, true, maps).back();
}

// Is the class template before the last step of `Un<int>::M<char>::v` found
// by that path alone?
bool path_tells_member_template(const Node& qname, const TargetMaps& maps) {
    if (qname.kind != NodeKind::QualifiedName || qname.children.size() < 2) {
        return false;
    }
    const NodePtr nested = named_through_class(qname);
    const Node& read = nested ? *nested : qname;
    const Node* head = read.children[read.children.size() - 2].get();
    const Declaration* member = head && head->kind == NodeKind::TemplateId
        ? member_class_template_of(*head, maps) : nullptr;
    return member && member->template_decl_node
        && class_decl_from_template(*member->template_decl_node);
}

// Is the entity a compared step names no member of a class `owner`? Its
// pin decides: it is declared at namespace scope, or by a class of
// another name.
bool step_is_no_member_of(const PathStep& step, std::string_view owner) {
    const Declaration* d = step.tid ? pinned_template_decl(*step.tid)
                         : step.node ? step.node->resolved_decl : nullptr;
    const Scope* s = d ? d->owning_scope : nullptr;
    if (!s) return false;
    if (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) {
        return true;
    }
    if (s->kind != ScopeKind::Class || !s->owning_decl) return false;
    const Node* cd = s->owning_decl->ast_node;
    if (!cd || cd->kind != NodeKind::ClassDecl || cd->children.empty()
        || !cd->children[0]) {
        return false;
    }
    std::vector<PathStep> name;
    if (!path_steps(*cd->children[0], name)) return false;
    // An instance's own name is its key, `R<int>`.
    const std::string_view cls = name.back().name;
    return cls.substr(0, cls.find('<')) != owner;
}

// Is one of the two class templates the copy of the other that an instance
// of the enclosing class holds? The class itself is compared by the caller.
bool copies_of_one_template(const Declaration& a, const Declaration& b) {
    return a.name == b.name && a.ast_node && b.ast_node && is_one_declaration(*a.ast_node, *b.ast_node);
}

// #3337 — does an explicit specialisation filed in
// `spread_member_specializations` declare the member `use` names
// (`R<int>::In<char>::n`, `R<int>::vt<long>`)? The two qualified names are
// compared component by component from the member outwards, up to the
// outermost template-id of the specialisation: the same class template
// at each step, with the same arguments. `Spec` needs every step proven
// equal, `None` one step proven different for every specialisation of the
// member; whatever else — a step spelled through an alias or an
// injected-class-name, a dependent argument, a use that names fewer
// classes (inside the instance) — is Undecided, and the caller does not
// fold.
MemberSpecPick pick_spread_member_specialization(
        std::vector<PathStep> want, const TargetMaps& maps,
        const Node*& out_vd) {
    const auto& all = maps.collected->spread_member_specializations;
    if (all.empty() || want.empty()) return MemberSpecPick::None;
    auto it = all.find(std::string(want.back().name));
    if (it == all.end()) return MemberSpecPick::None;
    std::vector<NodePtr> bases;
    const bool class_known = name_class_of_step(want, maps, bases);
    // The TemplateDecl whose parameters a step's arguments are bound to.
    auto template_of = [&](const PathStep& step, bool member) -> const Node* {
        const auto& by_name = member ? maps.collected->var_templates
                                     : maps.collected->class_templates;
        auto t = by_name.find(step.name);
        if (t == by_name.end()) return nullptr;
        return member ? pick_var_template(*step.tid, step.name, maps,
                                          std::string())
                      : class_template_for_use(*step.tid, t->second, maps,
                                               nullptr);
    };
    auto only_a_class_template = [&](std::string_view name) {
        return maps.collected->class_templates_all.count(name) != 0
               && maps.collected->alias_templates_all.count(name) == 0;
    };
    const std::vector<const Declaration*> want_classes =
        classes_of_path(want, class_known, maps);
    // `ucls`, `scls`: the class each names, where the path tells.
    auto same_step = [&](std::size_t ui, const std::vector<PathStep>& have, std::size_t si,
                         const Declaration* scls, bool member) -> SameArguments {
        const PathStep& u = want[ui];
        const PathStep& s = have[si];
        const Declaration* const ucls = want_classes[ui];
        if (u.name != s.name) {
            // Another class, unless the member may come from a base of it.
            return class_known && u.tid && s.tid && only_a_class_template(u.name)
                       && only_a_class_template(s.name)
                ? SameArguments::No : SameArguments::Undecided;
        }
        if (!u.tid && !s.tid) return SameArguments::Yes;
        if (!u.tid || !s.tid) return SameArguments::Undecided;
        if (!member) {
            const Declaration* a = pinned_class_template(*u.tid, maps.st);
            const Declaration* b = pinned_class_template(*s.tid, maps.st);
            if (!a) a = ucls;
            if (!b) b = scls;
            if (a && b && a != b && !copies_of_one_template(*a, *b)) return SameArguments::No;
            if ((!a || !b) && names_several_templates(u.name, maps)) {
                return SameArguments::Undecided;
            }
        }
        const Node* tdecl = template_of(u, member);
        if (!tdecl || any_dependent_name_ref(*u.tid->children[1])
            || has_unresolved_decltype_argument(*u.tid->children[1], maps.st)) {
            return SameArguments::Undecided;
        }
        return compare_step_arguments(*tdecl, want, ui, have, si, maps);
    };
    bool undecided = false;
    for (const Node* vd : it->second) {
        std::vector<PathStep> have;
        if (!path_steps(*vd->children[1], have)) {
            undecided = true;
            continue;
        }
        std::size_t outermost = 0;
        while (!have[outermost].tid) ++outermost;
        const std::vector<const Declaration*> have_classes =
            classes_of_path(have, true, maps);
        SameArguments verdict = SameArguments::Yes;
        for (std::size_t k = 1; have.size() - k + 1 > outermost; ++k) {
            const SameArguments step = k > want.size()
                ? SameArguments::Undecided
                : same_step(want.size() - k, have, have.size() - k,
                            have_classes[have.size() - k], k == 1);
            if (step == SameArguments::No) {
                verdict = SameArguments::No;
                break;
            }
            if (step == SameArguments::Undecided) verdict = step;
            if (have.size() - k == outermost) break;
            if (k <= want.size()
                && step_is_no_member_of(want[want.size() - k],
                                        have[have.size() - k - 1].name)) {
                verdict = SameArguments::No;   // another entity's name
                break;
            }
        }
        if (verdict == SameArguments::No) continue;
        if (verdict == SameArguments::Undecided || vd->children.size() < 3
            || !vd->children[2]) {
            undecided = true;
            continue;
        }
        out_vd = vd;
        return MemberSpecPick::Spec;
    }
    return undecided ? MemberSpecPick::Undecided : MemberSpecPick::None;
}

// The explicit specialisation that declares the static data member `leaf`
// of the class `head` names, a specialisation of `primary_tdecl`.
MemberSpecPick pick_static_member_specialization(const Node& primary_tdecl,
                                                 const Node& head,
                                                 std::string_view leaf,
                                                 const TargetMaps& maps,
                                                 const Node*& out_vd) {
    const MemberSpecPick picked =
        pick_member_specialization(primary_tdecl, head, leaf, maps, out_vd);
    if (picked != MemberSpecPick::None) return picked;
    std::vector<PathStep> path;
    if (!path_steps(head, path)) return MemberSpecPick::None;
    path.push_back({leaf, nullptr, nullptr});
    return pick_spread_member_specialization(path, maps, out_vd);
}

// The member class `name` that the body of `cd` defines, no template.
const Node* member_class_defined_in(const Node& cd, std::string_view name) {
    for (const auto& body : cd.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children) {
            if (!m || m->kind != NodeKind::ClassDecl || m->children.empty()
                || !m->children[0] || m->children[0]->text != name) continue;
            for (const auto& c : m->children)
                if (c && c->kind == NodeKind::ClassBody) return m.get();
        }
    }
    return nullptr;
}

// The value of the enumerator `name` of an unscoped enumeration in the body of `cd`, as an
// expression over the names of the class: its initializer, or `init + k` for the k-th
// enumerator after the last one with an initializer ([dcl.enum]/2). `fixed` tells whether
// the enumeration declares its underlying type.
NodePtr enumerator_value(const Node& cd, std::string_view name, bool& fixed) {
    for (const auto& body : cd.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children) {
            if (!m || m->kind != NodeKind::EnumDecl || m->keyword_id == KeywordId::Class) continue;
            const Node* last = nullptr;
            std::int64_t offset = 0;
            fixed = false;
            for (const auto& e : m->children) {
                if (!e || e->kind == NodeKind::NameRef) continue;
                if (e->kind != NodeKind::Enumerator || e->children.empty() || !e->children[0]) {
                    fixed = true;
                    continue;
                }
                if (e->children.size() >= 2 && e->children[1]) {
                    last = e->children[1].get();
                    offset = 0;
                }
                if (e->children[0]->text == name) {
                    if (last && offset == 0) return deep_copy(*last);
                    auto count = std::make_unique<Node>();
                    count->kind = NodeKind::IntegerLit;
                    count->int_value = offset;
                    if (!last) return count;
                    auto paren = std::make_unique<Node>();
                    paren->kind = NodeKind::ParenExpr;
                    paren->children.push_back(deep_copy(*last));
                    auto sum = std::make_unique<Node>();
                    sum->kind = NodeKind::BinaryOp;
                    sum->punct_id = PunctuatorId::Plus;
                    sum->children.push_back(std::move(paren));
                    sum->children.push_back(std::move(count));
                    return sum;
                }
                ++offset;
            }
        }
    }
    return nullptr;
}

// Does `n` name something that neither a literal nor a qualified name is?
bool any_unbound_name_ref(const Node& n) {
    if (n.kind == NodeKind::QualifiedName) return false;
    if (n.kind == NodeKind::NameRef) return !n.resolved_decl;
    for (const auto& c : n.children)
        if (c && any_unbound_name_ref(*c)) return true;
    return false;
}

NodePtr try_inline_class_member(
    const Node& qname,
    const TargetMaps& maps,
    const Node** member_type_out) {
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
    // `R::l` with `using R = Mul<D<1>, D<1>>;`, in an instance too.
    for (int hop = 0; head_raw && alias_template_of(*head_raw) && hop < 16; ++hop) {
        NodePtr named = try_inline_alias_template(*head_raw, maps);
        if (!named) return nullptr;
        inlined_owner = std::move(named);
        head_raw = alias_head_target(inlined_owner.get(), nullptr, maps);
    }
    if (head_raw && head_raw->kind == NodeKind::QualifiedName) {
        if (NodePtr inlined = try_inline_type_alias(*head_raw, maps)) {
            inlined_owner = std::move(inlined);
            head_raw = inlined_owner.get();
        } else {
            // `R::num` in an instance over `std::kilo`.
            const Node* target = head_raw;
            const long guesses = undecided_alias_pick_count();
            for (int hops = 0; target && target->kind != NodeKind::TemplateId && hops < 32; ++hops)
                target = canonical::peel_alias_target(*target);
            // `U::size`, `U` the type that `If_t<rest::no(), A, B>` chooses: an instance answers it.
            if (undecided_alias_pick_count() != guesses) return nullptr;
            if (target) head_raw = target;
        }
    }
    // `D<long>::period::den` or `ms::period::den`, `period` an alias of
    // another class.
    if (const Node* const step = qname.children.size() >= 3
            ? qname.children[qname.children.size() - 2].get() : nullptr;
        step && step->kind == NodeKind::NameRef && !step->resolved_decl) {
        const std::size_t n = qname.children.size();
        const Node* owner = alias_head_target(
            qname.children[n - 3].get(), n >= 4 ? qname.children[n - 4].get() : nullptr, maps);
        if (owner && owner->kind != NodeKind::TemplateId)
            owner = canonical::peel_alias_target(*owner);   // `using ms = std::chrono::…;`
        if (owner && owner->kind == NodeKind::TemplateId) {
            NodePtr named = std::make_unique<Node>();
            named->kind = NodeKind::QualifiedName;
            named->start_loc = qname.start_loc;
            named->end_loc = qname.end_loc;
            named->children.push_back(deep_copy(*owner));
            named->children.push_back(deep_copy(*qname.children[n - 2]));
            bool found = false;
            for (int hops = 0; hops < 32 && named->kind == NodeKind::QualifiedName; ++hops) {
                NodePtr next = try_inline_type_alias(*named, maps, /*any_member=*/true);
                if (!next) break;
                named = std::move(next);
                found = true;
                // `std::milli`. What `If<bool(T::value), A, B>::type` names is asked for in the
                // next step, with the value.
                if (named->kind != NodeKind::TemplateId && !names_template_id(*named)) {
                    const long guesses = undecided_alias_pick_count();
                    if (const Node* const target = canonical::peel_alias_target(*named))
                        named = deep_copy(*target);
                    if (undecided_alias_pick_count() != guesses) return nullptr;
                }
            }
            if (found && named->kind == NodeKind::NameRef) {
                auto member = std::make_unique<Node>();
                member->kind = NodeKind::QualifiedName;
                member->start_loc = qname.start_loc;
                member->end_loc = qname.end_loc;
                member->children.push_back(std::move(named));
                member->children.push_back(deep_copy(leaf));
                const Declaration* const d = static_member_of_plain_class(*member);
                if (!d) return nullptr;
                member->children.back()->resolved_decl = const_cast<Declaration*>(d);
                return member;
            }
            if (found) {
                inlined_owner = std::move(named);
                head_raw = inlined_owner.get();
            }
        }
    }
    // `O<long>::In::value`: the member classes between the specialisation and
    // the member, outermost first.
    std::vector<const Node*> member_classes;
    if (head_raw && head_raw->kind == NodeKind::NameRef && !inlined_owner) {
        std::size_t k = qname.children.size() - 1;
        while (k > 0 && qname.children[k - 1]
               && qname.children[k - 1]->kind == NodeKind::NameRef) {
            member_classes.insert(member_classes.begin(), qname.children[--k].get());
        }
        head_raw = k > 0 ? qname.children[k - 1].get() : nullptr;
    }
    if (!head_raw || head_raw->kind != NodeKind::TemplateId) return nullptr;
    if (head_raw->children.size() < 2) return nullptr;
    if (head_raw == qname.children[qname.children.size() - 2].get()) {
        if (const NodePtr read = named_through_class(qname)) {
            return try_inline_class_member(*read, maps, member_type_out);
        }
    }
    const Node& head = *head_raw;
    // Bail when the head's args still reference a dependent template
    // parameter (a NameRef with `is_dependent` set). Otherwise
    // `select_specialization` can't pick the matching explicit /
    // partial spec and we'd silently fold to the primary template's
    // member value — `numeric_limits<T>::digits` inside `width<T>()`
    // would collapse to the primary's `0` instead of the spec's
    // bit-width. Defer the fold: it re-fires after instantiation
    // substitutes the dependent NameRef with the concrete type.
    const bool waits = any_dependent_name_ref(*head.children[1])
        || has_unresolved_decltype_argument(*head.children[1], maps.st);
    std::string_view tmpl_nm = template_id_name(head);
    if (tmpl_nm.empty()) return nullptr;
    auto it = maps.collected->class_templates.find(tmpl_nm);
    if (it == maps.collected->class_templates.end()) return nullptr;
    // #2058 (round 2, F4; round 3, G1) — `class_templates` is keyed by
    // the BARE name (first wins), so `b::S<int>::v` found `a::S` when
    // both exist. The head's PIN is the resolver's namespace-correct
    // answer: `class_template_for_use` reads the template it names — or,
    // when that has no class body to read, nothing is folded here
    // (never the other namespace's member).
    const Node* primary_tdecl =
        class_template_for_use(head, it->second, maps, nullptr);
    if (!primary_tdecl) return nullptr;
    if (waits && !only_defaults_wait(head, *primary_tdecl, maps)) return nullptr;
    // `W<f()>` with a function that is not constexpr names no class: refused where
    // the argument is evaluated, also when the member does not ask for its value.
    if (head.children.size() > 1 && head.children[1] && never_constant_in(*head.children[1])) return nullptr;
    if (may_name_unplaced_specialization(head, *primary_tdecl, maps)) return nullptr;
    if (NodePtr full = with_class_defaults(head, *primary_tdecl, maps)) {
        Node read;
        read.kind = NodeKind::QualifiedName;
        read.start_loc = qname.start_loc;
        read.end_loc = qname.end_loc;
        read.children.push_back(std::move(full));
        for (const Node* name : member_classes) read.children.push_back(deep_copy(*name));
        read.children.push_back(deep_copy(leaf));
        return try_inline_class_member(read, maps, member_type_out);
    }
    const Node* body_tdecl = primary_tdecl;
    SpecMatch spec_match;
    std::vector<NodePtr> pad_storage;   // #735: owns substituted defaults
    if (head.children.size() >= 2 && head.children[1]) {
        switch (pick_specialization_for_fold(maps, *primary_tdecl,
                                             *head.children[1],
                                             spec_match, pad_storage,
                                             nullptr,
                                             enclosing_of_head(
                                                 *primary_tdecl, head, maps))) {
        case FoldSpecPick::Spec:
            body_tdecl = spec_match.spec->ast_node;
            break;
        case FoldSpecPick::Undecided:
            return nullptr;   // #2033 / #2058 — undecided, not the primary
        case FoldSpecPick::Primary:
            break;
        }
    }
    const Node* cd = class_decl_from_spec_or_template(*body_tdecl);
    if (!cd) return nullptr;
    const Node* const outer_cd = cd;
    bool member_class_replaced = false;   // `template<> struct O<char>::In {…}`
    for (const Node* name : member_classes) {
        const bool outermost = name == member_classes.front();
        const Node* spec = nullptr;
        if (!maps.st
            || !explicit_member_class_of(
                   *maps.st, outermost ? maps.st->primary_for_template_decl(primary_tdecl) : nullptr,
                   head, name->text, spec)
            || (spec && body_tdecl != primary_tdecl)) return nullptr;
        if (spec) member_class_replaced = true;
        cd = spec ? spec : member_class_defined_in(*cd, name->text);
        if (!cd) return nullptr;
    }
    // Walk the class body for a matching `static constexpr T <leaf> = …`
    // member. The DeclModifierList wraps `static` / `constexpr`; the
    // wrapped VarDecl owns the init.
    const Node* init = nullptr;
    const Node* member_type = nullptr;
    bool declared_without_init = false;
    for (const auto& c : cd->children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        for (std::size_t mi = 0; mi < c->children.size(); ++mi) {
            if (!c->children[mi]) continue;
            // CONSTANT static data members only (#581, #2058) — see
            // `constant_static_data_member_decl`.
            const Node* probe = constant_static_data_member_decl(*c, mi);
            if (!probe) continue;

            if (probe->children.size() < 2 || !probe->children[1]) continue;
            const Node& name = *probe->children[1];
            if (name.kind != NodeKind::NameRef
                || name.text != leaf.text) continue;
            if (probe->children.size() < 3 || !probe->children[2]) {
                declared_without_init = true;
                continue;
            }
            init = probe->children[2].get();
            member_type = probe->children[0].get();
            break;
        }
        if (init) break;
    }
    // An enumerator, in a template argument: its type is not kept.
    NodePtr enumerator;
    if (!init && !declared_without_init && maps.template_arg_nesting > 0
        && !(maps.template_arg_slot && maps.template_arg_param
             && nttp_type_is_deduced(*maps.template_arg_param))) {
        bool fixed = false;
        enumerator = enumerator_value(*cd, leaf.text, fixed);
        if (fixed && !(maps.template_arg_slot && maps.template_arg_param)) return nullptr;
        init = enumerator.get();
    }
    // An explicit specialisation of this member for these arguments
    // (`template <> const int C<char>::n = 4;`) IS the member of
    // `C<char>` ([temp.expl.spec]/1): its initialiser is the value, and,
    // naming no template parameter, it is read under no mapping. Before,
    // the fold read the template's initialiser (or the merged
    // out-of-line definition's) for every argument list.
    bool from_member_spec = false;
    if (init || declared_without_init) {
        const Node* msvd = nullptr;
        std::vector<PathStep> path;
        const MemberSpecPick picked = member_classes.empty()
            ? pick_static_member_specialization(*primary_tdecl, head, leaf.text, maps, msvd)
            : path_steps(qname, path) ? pick_spread_member_specialization(path, maps, msvd)
                                      : MemberSpecPick::Undecided;
        switch (picked) {
        case MemberSpecPick::Undecided:
            return nullptr;
        case MemberSpecPick::Spec:
            if (!msvd->children[0]) return nullptr;
            init = msvd->children[2].get();
            member_type = msvd->children[0].get();
            from_member_spec = true;
            break;
        case MemberSpecPick::None:
            break;
        }
    }
    // #2058 — `static const int value;` defined OUT of line
    // (`template<class T> const int Oo<T>::value = INIT;`): the value is
    // that definition's initialiser, its parameters bound by the
    // definition's OWN parameter list.
    const Node* mapping_tdecl = primary_tdecl;
    if (!init && declared_without_init && body_tdecl == primary_tdecl) {
        const Declaration* owner = member_definition_owner(
            maps.st ? maps.st->primary_for_template_decl(primary_tdecl)
                    : nullptr,
            maps.st);
        auto dit = owner ? maps.collected->member_definitions.find(
                               std::make_pair(owner,
                                              std::string(leaf.text)))
                         : maps.collected->member_definitions.end();
        if (dit != maps.collected->member_definitions.end()) {
            if (const Node* dvd = var_decl_from_template(*dit->second)) {
                if (dvd->children.size() >= 3 && dvd->children[2]) {
                    init = dvd->children[2].get();
                    mapping_tdecl = dit->second;
                }
            }
        }
    }
    // A class that declares no member of that name at all reads it
    // from its base (`inherited_member_read`, below the mapping).
    const bool read_from_base =
        !init && !declared_without_init
        && !class_body_declares(*cd, leaf.text);
    if (!init && !read_from_base) return nullptr;
    const auto runs = [&](const Node* e) {
        const Declaration* const cls = maps.st ? maps.st->primary_for_template_decl(primary_tdecl)
                                               : nullptr;
        return cls && RunTimeInitializer(maps.st, cls->owning_scope).runs(e);
    };
    if (init && runs(init)) return nullptr;
    // Substitute the template params with the request's args. Reuse
    // build_mapping which already fills defaults and supports the
    // partial-spec mapping when one was chosen.
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    // #1341 — home for a substituted DEPENDENT default arg; the
    // mapping below borrows from it, so it must outlive `substitute`.
    std::vector<NodePtr> owned_defaults;
    if (from_member_spec || member_class_replaced) {
        // An explicit specialisation's initialiser names no template
        // parameter: the empty mapping.
    } else if (body_tdecl != primary_tdecl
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
    } else if (!build_mapping(*mapping_tdecl, head, mapping, *maps.ti, &pack_map,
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
    const Node* enclosing_cd = nullptr;   // of `Outer`, and its arguments
    const Node* enclosing_head = nullptr;
    if (head.children[0] && head.children[0]->kind == NodeKind::QualifiedName
        && !head.children[0]->children.empty()
        && head.children[0]->children[0]
        && head.children[0]->children[0]->kind == NodeKind::TemplateId) {
        const Node& outer_tid = *head.children[0]->children[0];
        std::string_view outer_nm = template_id_name(outer_tid);
        auto oit = outer_nm.empty() ? maps.collected->class_templates.end()
                                    : maps.collected->class_templates.find(outer_nm);
        if (oit != maps.collected->class_templates.end()
            && !(outer_tid.children.size() >= 2 && outer_tid.children[1]
                 && any_dependent_name_ref(*outer_tid.children[1]))) {
            SubstitutionMap outer_map;
            SubstitutionPackMap outer_pack;
            if (build_mapping(*oit->second, outer_tid, outer_map, *maps.ti,
                              &outer_pack, &owned_defaults)) {
                for (const auto& kv : outer_map) mapping.insert(kv);
                for (const auto& kv : outer_pack) pack_map.insert(kv);
                SpecMatch outer_match;
                if (head.children[0]->children.size() == 2
                    && pick_specialization_for_fold(maps, *oit->second, *outer_tid.children[1],
                                                    outer_match, pad_storage)
                        == FoldSpecPick::Primary) {
                    enclosing_cd = class_decl_from_spec_or_template(*oit->second);
                    enclosing_head = &outer_tid;
                }
            }
        }
    }
    if (read_from_base) {
        // Bounded: a base chain that never ends (`X<T> : X<T*>`) is cut
        // like any other runaway inline (#480's bound).
        if (!maps.st || maps.inherited_read_depth >= kMaxInlineDepth
            || maps.template_arg_depth == 0) {
            return nullptr;
        }
        NodePtr via_base = inherited_member_read(*cd, qname, leaf.text,
                                                 mapping, pack_map,
                                                 *maps.st, *maps.ti);
        if (!via_base) return nullptr;
        // `struct A : If<V, B, C>::type`: a member of the class that is chosen, never of a guess.
        const long guesses = maps.guessed_primary_picks;
        for (int hop = 0; via_base->children[0]->kind == NodeKind::QualifiedName && names_template_id(*via_base->children[0]); ++hop) {
            NodePtr named = hop < kMaxInlineDepth ? try_inline_type_alias(*via_base->children[0], maps, /*any_member=*/true) : nullptr;
            if (!named || maps.guessed_primary_picks != guesses) return nullptr;
            via_base->children[0] = std::move(named);
        }
        // The parameter's type is the one the value takes.
        const bool typed_by_parameter = maps.template_arg_slot && maps.template_arg_param
            && !nttp_type_is_deduced(*maps.template_arg_param);
        if (const Declaration* const member = static_member_of_plain_class(*via_base)) {
            via_base->children.back()->resolved_decl = const_cast<Declaration*>(member);
            if (typed_by_parameter && maps.template_arg_param->kind != NodeKind::ReferenceType)
                if (NodePtr value = fold_template_arg(*via_base, *maps.st)) return value;
            return via_base;
        }
        ++maps.inherited_read_depth;
        const Node* base_member_type = nullptr;
        NodePtr value = try_inline_class_member(*via_base, maps,
                                                &base_member_type);
        --maps.inherited_read_depth;
        if (!value) return nullptr;
        if (typed_by_parameter) {
            if (member_type_out) *member_type_out = base_member_type;
            return value;
        }
        const Node* base_type = ast_helpers::peel_cv(base_member_type);
        for (const Node* seen = nullptr; base_type && base_type != seen; ) {   // `size_t`
            seen = base_type;
            base_type = ast_helpers::peel_cv(peel_type_alias_chain(base_type, *maps.st, nullptr, maps.st->instance_registry()));
        }
        NodePtr kept;
        const std::optional<target::IntKind> kind = base_type && base_type->kind == NodeKind::BuiltinType
            ? semantics::int_kind_of(*base_type) : std::nullopt;
        if (kind && *kind != target::IntKind::Bool) {
            // An `int`, whatever its initializer is: `(int)sizeof(T)`.
            kept = std::make_unique<Node>();
            kept->kind = NodeKind::CastExpr;
            kept->start_loc = value->start_loc;
            kept->end_loc = value->end_loc;
            kept->children.push_back(deep_copy(*base_type));
            kept->children.push_back(std::move(value));
        } else if (!base_type) {
            kept = std::move(value);   // an enumerator, as in the class itself
        } else {
            kept = bool_member_value(base_member_type, std::move(value));
        }
        if (kept && member_type_out) *member_type_out = base_member_type;
        return kept;
    }
    if (member_type_out) {
        *member_type_out = member_type;
        // `static constexpr T value = v;` of `integral_constant<int, 2>` is an `int`.
        const Node* const spelled = member_type ? ast_helpers::peel_cv(member_type) : nullptr;
        const auto bound = spelled && spelled->kind == NodeKind::NameRef ? mapping.find(spelled->text) : mapping.end();
        if (bound != mapping.end() && bound->second && maps.st)
            *member_type_out = maps.st->adopt_synth_node(deep_copy(*bound->second));
    }
    const NodePtr in_class = in_class_of_head(*init, head, *primary_tdecl, *body_tdecl, maps);
    SubstitutionResult sub = substitute(in_class ? *in_class : *init, mapping, pack_map,
                                        injected_name_of(head, *primary_tdecl, *body_tdecl, maps), *maps.ti);
    if (!sub.ok || !sub.tree || runs(sub.tree.get())) return nullptr;
    if (!give_requirements_to_instance(*sub.tree, head, maps)) return nullptr;
    // #2359: nullptr_t -> member pointer needs contextual initialization.
    // A lifted call would instead expose nullptr_t to its consumers. Prove
    // the source type through the shared ordinary+ADL picker and inference;
    // retain other initializers' existing fold behavior.
    if (maps.st && member_type) {
        SubstitutionResult mt = substitute(*member_type, mapping, pack_map, *maps.ti);
        const Node* target = mt.tree.get();
        for (const Node* seen = nullptr; target && target != seen; ) {      // `const str`, an alias in cv
            seen = target;
            target = ast_helpers::peel_cv(peel_type_alias_chain(target, *maps.st, nullptr,
                                                                maps.st->instance_registry()));
        }
        // A member of class or array type is an object that its initializer constructs: `static
        // const std::string s = "x";` has a size, the literal has none ([dcl.init.general]/16).
        if (maps.template_arg_nesting == 0 && target
            && (target->kind == NodeKind::ArrayType
                || (target->kind == NodeKind::TemplateId
                    && maps.collected->class_templates_all.count(template_id_name(*target)))
                || class_decl_for_type(*target, *maps.st, nullptr, maps.st->instance_registry())))
            return nullptr;
        if (target && target->kind == NodeKind::MemberPointerType) {
            NodePtr expression = deep_copy(*sub.tree);
            if (expression->kind == NodeKind::CallExpr
                && expression->children.size() == 2 && expression->children[0]
                && expression->children[1]) {
                const Node& callee = *expression->children[0];
                Scope* from = callee.ordinary_lookup_scope
                    ? const_cast<Scope*>(callee.ordinary_lookup_scope)
                    : callee.resolved_decl ? callee.resolved_decl->owning_scope
                                           : &maps.st->root();
                UnevaluatedPick pick = pick_unevaluated_call(*maps.st, callee,
                    from, *expression->children[1]);
                if (pick.decl && !pick.is_template) expression->resolved_decl = pick.decl;
            }
            NodePtr source = infer_type(*expression, *maps.st, nullptr,
                                        maps.st->instance_registry());
            const Node* bare = ast_helpers::peel_cv(source.get());
            if (bare && bare->kind == NodeKind::BuiltinType
                && bare->keyword_id == KeywordId::Nullptr) return nullptr;
        }
    }
    // In-class names — CB-43's `struct radd { using type = rat<…>;
    // static constexpr int num = type::num; };` and #2028–#2030's
    // sibling statics / member aliases: the ONE rewrite shared with
    // `inline_value_alias_expr`.
    if (member_classes.empty() || from_member_spec) {
        sub.tree = requalify_lifted_initializer(std::move(sub.tree), *cd, init,
                                                head, mapping, pack_map, *maps.ti, maps.st);
        // `Outer<int>::In<1>::v` with `v = k + 1`: the `k` of `Outer<int>`, if no
        // base of `In` can have one.
        const bool has_base = std::any_of(cd->children.begin(), cd->children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::BaseSpec; });
        if (enclosing_cd && !from_member_spec && !has_base)
            sub.tree = requalify_lifted_initializer(std::move(sub.tree), *enclosing_cd, nullptr,
                                                    *enclosing_head, mapping, pack_map, *maps.ti,
                                                    maps.st);
    } else {
        // The names of the member class hide those of the class around it.
        // Those in between are not looked for.
        if (member_classes.size() > 1 && any_unbound_name_ref(*sub.tree)) return nullptr;
        Node inner;
        inner.kind = NodeKind::QualifiedName;
        inner.children.push_back(deep_copy(head));
        for (const Node* name : member_classes) inner.children.push_back(deep_copy(*name));
        sub.tree = requalify_lifted_initializer(std::move(sub.tree), *cd, init,
                                                inner, mapping, pack_map, *maps.ti, maps.st);
        sub.tree = requalify_lifted_initializer(std::move(sub.tree), *outer_cd, nullptr,
                                                head, mapping, pack_map, *maps.ti, maps.st);
        ast_helpers::flatten_qualified_names(*sub.tree);
    }
    // The name of a class around it that this pass cannot tell, or an operator that may be one of
    // the program's functions: the instance has the value.
    if (holds_class_pattern(*sub.tree) || holds_unproven_operator(*sub.tree, *init, *maps.ti, maps.st)) return nullptr;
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
        // ::v` == 5). A callee pinned to a function keeps its call, and
        // so does an object (`Box<l(5)>::v`, `constexpr auto l = [](int x) …`).
        // And `m.f(5)`, `S{}(5)`, `[](int n) { … }(5)` name no type at all.
        const Node& callee = *sub.tree->children[0];
        const bool callee_is_function = callee.kind == NodeKind::MemberAccess || callee.kind == NodeKind::CallExpr
                || callee.kind == NodeKind::LambdaExpr || callee.kind == NodeKind::UnaryOp ? true
            : callee.kind == NodeKind::TemplateId
            // `f<int>(0)`: a cast only where a class or alias has the name.
            ? !maps.collected->class_templates_all.count(template_id_name(callee))
                  && !maps.collected->alias_templates_all.count(
                      template_id_name(callee))
            : callee.resolved_decl ? callee.resolved_decl->kind == DeclKind::Function
                                         || callee.resolved_decl->kind == DeclKind::Variable
            : means_function(callee, maps.st, primary_tdecl);
        if (is_lit && !callee_is_function && !calls_an_object(callee)) {
            // `Id<char>::type(300)` is 44, which the class `Id<char>` tells.
            const NodePtr cast = deep_copy(*sub.tree);
            const NodePtr of = maps.st && callee.kind == NodeKind::DecltypeExpr
                ? infer_decltype_type(callee, *maps.st, nullptr) : nullptr;
            const Node* const type = of ? of.get() : maps.st
                ? peel_type_alias_chain(&callee, *maps.st, nullptr, maps.st->instance_registry()) : &callee;
            if (type && type != &callee) cast->children[0] = deep_copy(*type);
            else if (callee.kind == NodeKind::QualifiedName && callee.children.size() >= 2
                     && callee.children[callee.children.size() - 2]->kind == NodeKind::TemplateId) return nullptr;
            const auto converted = semantics::nttp_value(*cast, *maps.ti);
            if (converted && converted != semantics::nttp_value(*arg, *maps.ti))
                if (NodePtr value = semantics::fold_template_arg(*cast, *maps.ti))
                    return keep_member_value_type(std::move(value), member_type, mapping, pack_map, maps);
            NodePtr lit_owned =
                std::move(sub.tree->children[1]->children[0]);
            lit_owned->start_loc = qname.start_loc;
            lit_owned->end_loc = qname.end_loc;
            return keep_member_value_type(std::move(lit_owned),
                                          member_type,
                                          mapping, pack_map, maps);
        }
    }
    return keep_member_value_type(std::move(sub.tree), member_type,
                                  mapping, pack_map, maps);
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
    // Primary check: class templates whose own ClassDecl body carries
    // `using type = X;` directly (e.g. `add_lvalue_reference` partial
    // specs, `add_const`, etc.).
    // Fallback: traits whose PRIMARY is an empty forward declaration
    // (`template<class T> struct make_signed;`) but whose explicit
    // specs carry the `using type = X;` member
    // (`template<> struct make_signed<unsigned int> { using type =
    // int; };`). The primary lives in `class_templates`; the
    // downstream `inline_type_alias_target` calls
    // `select_specialization` to pick the matching spec and reads the
    // spec's `using type`. CB-52 (make_signed/make_unsigned), CB-53
    // (enable_if).
    // #2058 (round 3, G1): both reads go through
    // `type_alias_template_for_use` — the template the head's pin names.
    return type_alias_template_for_use(*head, maps) ? head : nullptr;
}

// The variable that `n` names, as declared; null for anything else.
const Node* declared_variable(const Node& n) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    const Node* const v = d && d->kind == DeclKind::Variable && !d->is_template ? d->ast_node.get() : nullptr;
    return v && (v->kind == NodeKind::VarDecl || v->kind == NodeKind::ParamDecl) && !v->children.empty()
        && v->children[0] ? v : nullptr;
}

// Does the type of `e`, the operand of a `sizeof`, depend on that of a variable: `sizeof(t)`
// with `T t` or `auto t`?
bool names_variable_of_dependent_type(const Node& e, int hops = 0) {
    if (const Node* v = declared_variable(e)) {
        if (any_dependent_name_ref(*v->children[0])) return true;
        if (!ast_helpers::is_auto_builtin(*v->children[0]) || hops > 16) return false;
        return v->kind == NodeKind::ParamDecl || v->children.size() < 3 || !v->children[2]
            || any_dependent_name_ref(*v->children[2]) || names_variable_of_dependent_type(*v->children[2], hops + 1);
    }
    return std::any_of(e.children.begin(), e.children.end(),
                       [&](const NodePtr& c) { return c && names_variable_of_dependent_type(*c, hops); });
}

}  // namespace

NodePtr with_own_members_named(NodePtr tree, const Node& cd, const Node* init, const Node& head,
                               const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                               const target::TargetInfo& ti) {
    return requalify_lifted_initializer(std::move(tree), cd, init, head, mapping, packs, ti);
}

bool constant_of_dependent_value(const Node& n) {
    static thread_local int depth = 0;
    const Node* const v = declared_variable(n);
    if (!v || v->kind != NodeKind::VarDecl || v->children.size() < 3 || !v->children[2] || depth > 16
        || !declared_in_template(*n.resolved_decl)) return false;
    const std::function<bool(const Node&)> depends = [&](const Node& e) {
        // A lambda in a template has another type in each instance ([expr.prim.lambda.closure]/1).
        if (e.kind == NodeKind::LambdaExpr || (e.kind == NodeKind::SizeofExpr && names_variable_of_dependent_type(e))) return true;
        return std::any_of(e.children.begin(), e.children.end(),
                           [&](const NodePtr& c) { return c && depends(*c); });
    };
    ++depth;
    const bool answer = any_dependent_name_ref(*v->children[0]) || any_dependent_name_ref(*v->children[2])
        || depends(*v->children[2]);
    --depth;
    return answer;
}

namespace {

// Is `n` the name of a class template, or of a partial specialization, that stands for a class?
bool is_class_pattern(const Node* n) {
    const Declaration* const d = n && n->kind == NodeKind::NameRef ? n->resolved_decl : nullptr;
    if (!d || d->kind != DeclKind::Type) return false;
    if (d->is_template) return !d->ast_node || !ast_helpers::alias_target_of(*d->ast_node);
    // A partial specialization has parameters, an explicit one has none.
    const Node* const td = d->specialization_args ? d->template_decl_node.get() : nullptr;
    return td && !td->children.empty() && td->children[0] && !td->children[0]->children.empty();
}

}  // namespace

bool names_class_pattern(const Node& n) {
    switch (n.kind) {
        case NodeKind::QualifiedName:
            return n.children.size() > 1 && is_class_pattern(n.children[0].get());
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        case NodeKind::FunctionType:
        case NodeKind::ParamDecl:
            return !n.children.empty() && (is_class_pattern(n.children[0].get())
                || (n.kind == NodeKind::MemberPointerType && n.children.size() > 1 && is_class_pattern(n.children[1].get())));
        case NodeKind::TemplateId: {
            // `R<U>` with `template <template <class> class> struct R` has the template.
            const Node* const params = n.children.size() > 1 && n.children[1] ? template_param_list_of(n) : nullptr;
            if (!params || params->children.empty()) return false;
            for (std::size_t i = 0; i < n.children[1]->children.size(); ++i) {
                const Node* const p = params->children[std::min(i, params->children.size() - 1)].get();
                if (p && p->kind == NodeKind::TemplateTypeParam && is_class_pattern(n.children[1]->children[i].get()))
                    return true;
            }
            return false;
        }
        default:
            return false;
    }
}

namespace {

// `index` in a class template with `using index = T;`, or `typename Of<T>::type`: a type in an instance only.
bool holds_alias_of_class_pattern(const Node& n, int depth = 0) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    if (const Node* const target = d && d->kind == DeclKind::Type && !d->is_template && d->ast_node && depth < 32
                                       && is_member_of_class_pattern(*d) ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        target && (tree_has_dependent_name_ref(*target) || holds_alias_of_class_pattern(*target, depth + 1))) return true;
    return n.kind != NodeKind::DecltypeExpr && n.kind != NodeKind::QualifiedName
        && std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && holds_alias_of_class_pattern(*c, depth); });
}

}  // namespace

bool type_argument_is_class_pattern(const Node& template_decl,
                                    const std::unordered_map<std::string_view, const Node*>& arguments, const Scope* scope) {
    if (template_decl.children.empty() || !template_decl.children[0]) return false;
    const auto stands_in = [&](const Declaration& cls) {
        for (const Scope* s = scope; s; s = s->parent) {
            const Declaration* const own = s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
            if (own && (own == &cls || own->specialization_of == &cls || cls.specialization_of == own)) return true;
        }
        return false;
    };
    return std::any_of(template_decl.children[0]->children.begin(), template_decl.children[0]->children.end(),
                       [&](const NodePtr& p) {
        const Node* const name = p && p->kind == NodeKind::TemplateTypeParam ? ast_helpers::template_param_name_node(*p) : nullptr;
        const auto bound = name ? arguments.find(name->text) : arguments.end();
        return bound != arguments.end() && bound->second
            && ((is_class_pattern(bound->second) && stands_in(*bound->second->resolved_decl))
                || holds_alias_of_class_pattern(*bound->second));
    });
}

bool holds_class_pattern(const Node& n) {
    const Node* const head = n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children[0].get() : nullptr;
    return names_class_pattern(n) || (head && head->kind == NodeKind::NameRef && head->is_dependent)
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && holds_class_pattern(*c); });
}

namespace {

// `f()` in the class template that has the member `f`: what it returns is known in an instance.
bool function_of_class_pattern(const Node& n) {
    const Declaration* const d = n.resolved_decl;
    return d && d->kind == DeclKind::Function
        && is_member_of_class_pattern(d->specialization_of ? *d->specialization_of : *d);
}

// Does `n`, a part of a class template, name a constant or a function of it: `value` in
// `bool_constant<value>`, `test` in `decltype(test<T>(0))`?
bool names_constant_of_class_pattern(const Node& n, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                     bool called = false) {
    if (n.kind == NodeKind::NameRef && !mapping.count(n.text) && !packs.count(n.text)
        && (n.resolved_decl ? (n.resolved_decl->kind == DeclKind::Variable || n.resolved_decl->kind == DeclKind::Function)
                                  && is_member_of_class_pattern(*n.resolved_decl)
                            : n.is_dependent || called)) return true;   // (overloaded functions have no pin)
    // `rest::no()`, `rest` a type alias of the class: outside of it nobody knows the name.
    if (const Node* const first = called && n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children[0].get() : nullptr;
        first && first->kind == NodeKind::NameRef && first->resolved_decl && !mapping.count(first->text)
        && first->resolved_decl->kind == DeclKind::Type && !first->resolved_decl->is_template
        && is_member_of_class_pattern(*first->resolved_decl)) return true;
    for (std::size_t i = 0; i < n.children.size(); ++i)
        if (n.children[i] && names_constant_of_class_pattern(*n.children[i], mapping, packs, i == 0
                && (n.kind == NodeKind::CallExpr || (called && n.kind == NodeKind::TemplateId)))) return true;
    return false;
}

// Is there a `C<args>::m` in `n`, for the class template named `cls`?
bool names_member_of(const Node& n, std::string_view cls) {
    return (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::TemplateId && template_id_name(*n.children[0]) == cls)
        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_member_of(*c, cls); });
}

// `using A = U;` in the class template `U`: a type of an instance.
bool alias_of_class_pattern(const Node& n) {
    static thread_local int depth = 0;
    const Declaration* const d = n.resolved_decl;
    if (!d || d->kind != DeclKind::Type || d->is_template || !d->ast_node || depth > 16
        || !is_member_of_class_pattern(*d)) return false;
    const Node* const target = ast_helpers::alias_target_of(*d->ast_node);
    ++depth;
    const bool answer = target && (is_class_pattern(target) || any_dependent_name_ref(*target));
    --depth;
    return answer;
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
    if (n.kind == NodeKind::NameRef && (n.is_dependent || constant_of_dependent_value(n) || function_of_class_pattern(n)
                                         || alias_of_class_pattern(n))) return true;
    if (names_class_pattern(n)) return true;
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

// #2678 r5 — `decltype(v)` for a variable whose declared type still
// spells the `auto` placeholder (`const auto p = std::pair{40, 2.0};`
// before `resolve_auto_types` rewrites the slot). The type authority
// answers it early (deduce_names.cpp `infer_through_auto_init`), but a
// specialisation pick cannot use that answer when the `decltype` sits
// INSIDE another template-id's argument list (`remove_const<decltype(
// p)>::type`, the expansion of `remove_const_t<decltype(p)>`): there
// the argument is read through that template-id's instance, which is
// not filed yet, so the pick fell to the primary and committed it
// (`Tag<...>::v` folded to the primary's 0, prefix 42). Undecided
// until the slot is typed; the retained expression is retried later.
bool decltype_names_placeholder_variable(const Node& n) {
    if (n.children.size() != 1 || !n.children[0]) return false;
    const Node& inner = *n.children[0];
    if (inner.kind != NodeKind::NameRef) return false;
    const Declaration* d = inner.resolved_decl;
    if (!d || d->kind != DeclKind::Variable || !d->ast_node) return false;
    const Node& dn = *d->ast_node;
    if (dn.kind != NodeKind::VarDecl || dn.children.empty() || !dn.children[0])
        return false;
    std::function<bool(const Node&)> spells_auto = [&](const Node& t) {
        if (ast_helpers::is_auto_builtin(t)) return true;
        for (const auto& c : t.children)
            if (c && spells_auto(*c)) return true;
        return false;
    };
    return spells_auto(*dn.children[0]);
}

// A trait with specializations cannot commit the primary's value while
// an argument's decltype has no concrete answer. Ask the shared type
// authority for member calls, deduced returns and aliases alike; the
// later resolver/instantiation rounds retry the retained expression.
//
// `nested` (#2678 r5): `n` lies inside the argument list of a
// template-id below the one being folded — see
// `decltype_names_placeholder_variable`.
//
// `scope`: where `n` is written, when an alias led to it; an operator in a
// `decltype` needs it for the unqualified half of its candidates.
bool has_unresolved_decltype_argument(const Node& n, SymbolTable* st,
                                      bool nested, const Scope* scope) {
    if (n.kind == NodeKind::DecltypeExpr) {
        if (!st) return true;
        if (nested && decltype_names_placeholder_variable(n)) return true;
        // An operand with a type-dependent part has a type where the part does not
        // decide it (`decltype((k ? a : b))`), yet no category before the instance:
        // [temp.dep.type]/10 makes the whole `decltype` dependent.
        // In an instance it still has the stamp of the pattern until its names are bound anew.
        if (n.is_dependent || decltype_is_type_dependent(n, st)) return true;
        NodePtr answer = infer_decltype_type(n, *st, scope, st->instance_registry());
        if (!answer) ++g_arguments_without_a_type;
        else reduce_inferred_alias_ids(answer, *st);   // `Rev<iter<V>>`, as the function writes it
        if (!answer || decltype_answer_not_yet_a_value(n, answer.get())
            || any_dependent_name_ref(*answer)) return true;
        // `decltype(a) w;` of a parameter `auto a`: so is `decltype(w)`. And `T`, not
        // marked in the closure of the pattern, is the type of `k()` until `k` is
        // bound to the closure of the instance.
        const std::function<bool(const Node&)> holds_open_type = [&](const Node& t) {
            if (t.kind == NodeKind::DecltypeExpr)
                return has_unresolved_decltype_argument(t, st, nested, nullptr);
            if (t.kind == NodeKind::NameRef
                && (!t.resolved_decl || (g_closures_are_of_the_pattern && t.text.substr(0, 8) == "__lambda"))) {
                ++g_arguments_without_a_type;
                return true;
            }
            const bool named_by_parts = t.kind == NodeKind::QualifiedName || t.kind == NodeKind::TemplateId;
            if (t.kind == NodeKind::ParamDecl)   // `int (*)(int a)`: `a` names no type
                return !t.children.empty() && t.children[0] && holds_open_type(*t.children[0]);
            return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) {
                return c && !(named_by_parts && c->kind == NodeKind::NameRef) && holds_open_type(*c);
            });
        };
        return holds_open_type(*answer);
    }
    static thread_local std::vector<const Declaration*> active;
    // The aliases that the outermost question has read to the end: `type` of each class of a chain leads to the next
    // one by the path, by its last name and by the arguments, and a chain of n classes would be read 4^n times.
    static thread_local std::set<std::pair<const Declaration*, bool>> read;
    static thread_local int questions = 0;
    const struct Question {
        Question() { ++questions; }
        ~Question() { if (--questions == 0) read.clear(); }
    } question;
    const Declaration* decl = n.resolved_decl;
    // `R` of `using R = decltype(t);` in an instance whose names are not bound yet. (`M` in a member
    // alias `using p = P<M>;` may be a type that the class inherits from an instance.)
    if (st && n.kind == NodeKind::NameRef && !decl && !n.is_dependent && !(scope && scope->kind == ScopeKind::Class)) {
        ++g_arguments_without_a_type;
        return true;
    }
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        decl = n.children[0]->resolved_decl;
        // `conditional_t<a, G, conditional_t<b, H, E>>`: the second one is an argument of the first, asked about below.
        if (decl && decl->is_template && decl->ast_node
            && decl->ast_node->kind == NodeKind::UsingAliasDecl
            && std::find(active.begin(), active.end(), decl) == active.end()) {
            active.push_back(decl);
            NodePtr expanded = expand_alias_template_pattern(n, *decl);
            const bool unresolved = expanded
                && has_unresolved_decltype_argument(*expanded, st, nested, decl->owning_scope);
            active.pop_back();
            if (unresolved) return true;
        }
    }
    if (decl && decl->ast_node && !decl->is_template && !read.count({decl, nested})) {
        if (const Node* target = ast_helpers::alias_target_of(*decl->ast_node)) {
            if (std::find(active.begin(), active.end(), decl) != active.end()) return true;
            active.push_back(decl);
            const bool unresolved =
                has_unresolved_decltype_argument(*target, st, nested, decl->owning_scope);
            active.pop_back();
            if (unresolved) return true;
            // Within an alias template its other ids are not looked into.
            if (std::none_of(active.begin(), active.end(), [](const Declaration* d) { return d->is_template; })) read.insert({decl, nested});
        }
    }
    // A member alias of a class-template specialisation (`W<int>::type`)
    // names its target with the arguments put in (#3187).
    if (st && n.kind == NodeKind::QualifiedName && n.children.size() >= 2
        && n.children[n.children.size() - 2]
        && n.children[n.children.size() - 2]->kind == NodeKind::TemplateId) {
        if (NodePtr target = reduce_member_alias_for_key(n, *st)) {
            static thread_local int depth = 0;
            if (depth > 16) return true;
            ++depth;
            const Node* head = n.children[n.children.size() - 2]->children[0].get();
            const Declaration* primary = head ? head->resolved_decl : nullptr;
            const bool unresolved = has_unresolved_decltype_argument(
                *target, st, nested, primary ? primary->owning_scope : nullptr);
            --depth;
            if (unresolved) return true;
        }
    }
    const bool below = nested || n.kind == NodeKind::TemplateId;
    for (const auto& child : n.children) {
        const bool names_no_argument = n.kind == NodeKind::QualifiedName
            || (n.kind == NodeKind::TemplateId && &child == &n.children[0])
            || (n.kind == NodeKind::MemberAccess && &child != &n.children[0]);
        if (child && !(names_no_argument && child->kind == NodeKind::NameRef && !child->resolved_decl)
            && has_unresolved_decltype_argument(*child, st, below, scope))
            return true;
    }
    return false;
}

}  // namespace

// #2760 — `n` mentions `decltype(v)` / `decltype((v))` of a variable
// whose declared type is still the bare name of a class template
// (`B b(3);` before `apply_ctad` rewrites the slot into `B<int>`), also
// through a non-template alias (`using X = decltype(b);`). One-sided:
// anything else — a dependent or not-yet-answerable `decltype` — is
// NOT this, and is left to the callers' own rules.
bool mentions_pending_ctad_decltype(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr && n.children.size() == 1) {
        const Declaration* d = decltype_named_variable(n);
        return d && type_is_pending_ctad_name(*d->ast_node->children[0]);
    }
    static thread_local std::vector<const Declaration*> active;
    const Declaration* decl = n.resolved_decl;
    if (decl && decl->ast_node && !decl->is_template) {
        if (const Node* target = ast_helpers::alias_target_of(*decl->ast_node)) {
            if (std::find(active.begin(), active.end(), decl) != active.end())
                return false;
            active.push_back(decl);
            const bool hit = mentions_pending_ctad_decltype(*target);
            active.pop_back();
            if (hit) return true;
        }
    }
    for (const auto& child : n.children)
        if (child && mentions_pending_ctad_decltype(*child)) return true;
    return false;
}

namespace {

// `cls` in `n` with no argument list after it: the injected-class-name.
bool names_class_without_arguments(const Node& n, std::string_view cls) {
    if (n.kind == NodeKind::NameRef) return n.text == cls;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* c = n.children[i].get();
        if (!c || (i == 0 && n.kind == NodeKind::TemplateId && c->kind == NodeKind::NameRef)
            || (i > 0 && n.kind == NodeKind::QualifiedName && c->kind == NodeKind::NameRef)) continue;
        if (names_class_without_arguments(*c, cls)) return true;
    }
    return false;
}

NodePtr inline_type_alias_target(const Node& head, const Node& loc_from,
                                  const TargetMaps& maps,
                                  std::string_view member = "type") {
    // Bail out if any requested arg still references a dependent
    // template param — see `any_dependent_name_ref` rationale above.
    bool waits = false;
    // `typename W<N>::type::template cat<List<int>>::type` in a template: whose `cat` that is, each instance says.
    if (!head.children.empty() && head.children[0] && head.children[0]->kind == NodeKind::QualifiedName
        && head.children[0]->children.size() > 2 && head.children[0]->children[0]
        && head.children[0]->children[0]->kind == NodeKind::TemplateId && any_dependent_name_ref(*head.children[0])) return nullptr;
    if (head.children.size() >= 2 && head.children[1]) {
        for (const auto& c : head.children[1]->children) {
            if (!c || !any_dependent_name_ref(*c)) continue;
            if (!c->is_default_filled_arg) return nullptr;
            waits = true;
        }
    }
    // Look up the primary template's TemplateDecl. Prefer the
    // `type_alias_classes` entry when present (primary carries
    // `using type = X;` directly). Fall back to the generic
    // `class_templates` entry — needed for traits whose primary is
    // empty and `using type` lives only in specs (CB-52
    // make_signed/make_unsigned, CB-53 enable_if). The downstream
    // `select_specialization` then picks the matching spec and
    // `extract_type_alias_target` reads from the spec's class body.
    // #2058 (round 3, G1): the template the head's pin names.
    const Node* primary_tdecl = type_alias_template_for_use(head, maps);
    if (!primary_tdecl) return nullptr;
    if (waits && !only_defaults_wait(head, *primary_tdecl, maps)) return nullptr;
    // `W<f()>` with a function that is not constexpr names no class: refused where
    // the argument is evaluated, also when the member does not ask for its value.
    if (head.children.size() > 1 && head.children[1] && never_constant_in(*head.children[1])) return nullptr;
    if (may_name_unplaced_specialization(head, *primary_tdecl, maps)) return nullptr;
    if (NodePtr full = with_class_defaults(head, *primary_tdecl, maps)) {
        return inline_type_alias_target(*full, loc_from, maps, member);
    }
    // #2760 — with specialisations to choose from, an argument that
    // is `decltype` of a variable whose slot still holds a placeholder
    // for a deduced class type cannot pick one. The matcher reads a
    // `decltype` operand's DECLARED type, so before `apply_ctad`
    // `RR<decltype((b))>::type` for `B b(3);` matched `RR<T&>` with
    // `T = B` — the template's bare name — and committed it, with no
    // `decltype` left in the result for the check below to see. Keep
    // the member alias; a later fold retries it. Deliberately NOT the
    // value fold's wider `has_unresolved_decltype_argument`: that also
    // declines a `decltype` merely not answerable YET (an unpinned
    // member call inside std/iterator's `iter_const_reference_t`), which
    // no later pass re-folds here (`std::const_iterator<I>`, 991rv-f).
    if (head.children.size() >= 2 && head.children[1]
        && mentions_pending_ctad_decltype(*head.children[1])) {
        Declaration* primary = maps.st
            ? maps.st->primary_for_template_decl(primary_tdecl) : nullptr;
        if (primary && !maps.st->specializations_of(primary).empty()) {
            return nullptr;
        }
    }
    const Node* body_tdecl = primary_tdecl;
    SpecMatch spec_match;
    std::vector<NodePtr> pad_storage;   // #735: owns substituted defaults
    bool used_spec = false;
    if (head.children.size() >= 2 && head.children[1]) {
        const long untyped = g_arguments_without_a_type;
        switch (pick_specialization_for_fold(maps, *primary_tdecl,
                                             *head.children[1],
                                             spec_match, pad_storage,
                                             nullptr,
                                             enclosing_of_head(
                                                 *primary_tdecl, head, maps))) {
        case FoldSpecPick::Spec:
            body_tdecl = spec_match.spec->ast_node;
            used_spec = true;
            break;
        case FoldSpecPick::Undecided:
            return nullptr;   // #2033 / #2058 — undecided, not the primary
        case FoldSpecPick::Primary: {
            // Nor is the primary proven while a type argument is a `decltype`
            // with no answer yet: it matches no specialisation. (A value is
            // decided by the pick itself: `conditional_t<requires { typename
            // iter_reference_t<I>; } && false, …>` in std/iterator.)
            const Declaration* primary = maps.st
                ? maps.st->primary_for_template_decl(primary_tdecl) : nullptr;
            if (primary && !maps.st->specializations_of(primary).empty()) {
                // `C<decltype(id(x))>` in an instance where `x` is not bound yet: this body is folded again.
                if (g_arguments_without_a_type != untyped) return nullptr;
                const auto& args = head.children[1]->children;
                for (std::size_t i = 0; i < args.size(); ++i) {
                    if (!args[i]) continue;
                    // `C<decltype(id(x))>` in a template with a `T x`: each instance has its value. `is_same<B, int>::value`
                    // with `using B = Box<decltype(h.t)>;` has one when the class of `h` is made.
                    const bool value = binds_non_type_parameter(primary_tdecl, i);
                    if ((value && concept_arg_is_dependent(*args[i], *maps.st))
                        || ((!value || nttp_arg_wants_evaluation(*args[i], *primary_tdecl->children[0], i, *maps.ti))
                            && has_unresolved_decltype_argument(*args[i], maps.st))) return nullptr;
                }
            }
            break;
        }
        }
    }
    const Node* cd = class_decl_from_spec_or_template(*body_tdecl);
    if (!cd) return nullptr;
    const Node* target = extract_type_alias_target(*cd, member);
    if (!target) return nullptr;
    // `using type = integral_constant;` names the class of the head.
    const Node* own = cd->children.empty() ? nullptr : cd->children[0].get();
    if (own && own->kind == NodeKind::TemplateId && !own->children.empty())
        own = own->children[0].get();   // a specialisation, `pick<T*>`
    if (maps.st && own && own->kind == NodeKind::NameRef
        && names_class_without_arguments(*target, own->text)) {
        Node named;
        named.kind = NodeKind::QualifiedName;
        auto leaf = std::make_unique<Node>();
        leaf->kind = NodeKind::NameRef;
        leaf->text = member;
        named.start_loc = leaf->start_loc = loc_from.start_loc;
        named.end_loc = leaf->end_loc = loc_from.end_loc;
        named.children.push_back(deep_copy(head));
        named.children.push_back(std::move(leaf));
        const long guesses = undecided_alias_pick_count();
        NodePtr type = reduce_member_alias_for_key(named, *maps.st);
        return undecided_alias_pick_count() == guesses ? std::move(type) : nullptr;
    }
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
        if (!build_mapping(*primary_tdecl, head, mapping, *maps.ti, &pack_mapping,
                           &owned_defaults)) {
            return nullptr;
        }
    }
    const NodePtr in_class = in_class_of_head(*target, head, *primary_tdecl,
                                              *body_tdecl, maps);
    SubstitutionResult sub = substitute(in_class ? *in_class : *target, mapping,
                                        pack_mapping, *maps.ti);
    if (!sub.ok || !sub.tree) return nullptr;
    // #2876 — a member alias other than `type` (only ever reached for a
    // `sizeof` / `alignof` operand) may name its class's own members
    // (`using V = U;`): lifted out of the class they are requalified
    // `Head<args>::U`, exactly as a lifted static member's initializer
    // is, so the slot's next round folds them too.
    const bool of_constant = member == "type" && maps.st && names_constant_of_class_pattern(*target, mapping, pack_mapping);
    if (member != "type" || of_constant) {
        sub.tree = requalify_lifted_initializer(std::move(sub.tree), *cd,
                                                target, head, mapping,
                                                pack_mapping, *maps.ti);
    }
    // `using type = bool_constant<value>;`: with the value, or the class is asked when there is an instance.
    if (of_constant) {
        Node holder;
        holder.kind = NodeKind::TemplateArgList;
        holder.children.push_back(std::move(sub.tree));
        fold_template_arg_constants(holder, *maps.st);
        if (names_member_of(holder, template_id_name(head))) return nullptr;
        sub.tree = std::move(holder.children[0]);
    }
    // Expanding a primary's pack can expose a concrete decltype call before
    // its callable/return type is ready. Keep the member alias until the
    // shared type authority can answer it, as for trait arguments above.
    const Declaration* written_in = maps.st
        ? maps.st->primary_for_template_decl(primary_tdecl) : nullptr;
    if (has_unresolved_decltype_argument(*sub.tree, maps.st, /*nested=*/false,
                                         written_in ? written_in->owning_scope : nullptr))
        return nullptr;
    // Its place is lost with the alias: a `decltype` only the template's own
    // scope can answer goes on as the answer.
    if (written_in && sub.tree->kind == NodeKind::DecltypeExpr
        && !infer_decltype_type(*sub.tree, *maps.st, nullptr, maps.st->instance_registry())) {
        if (NodePtr answer = infer_decltype_type(*sub.tree, *maps.st, written_in->owning_scope,
                                                 maps.st->instance_registry()))
            sub.tree = std::move(answer);
    }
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
    // The type of `B b(3);` is not known yet (#2797): a later fold expands it.
    if (tid.children[1] && mentions_pending_ctad_decltype(*tid.children[1])) return nullptr;
    // `G<T>::template ptr<int>`: the member that `G` declares, never the
    // `ptr` of another class.
    if (maps.st && member_alias_template_of_class_template(tid, *maps.st))
        return expand_member_alias_template(tid, *maps.st);
    // `W<1>::type::push<int>`: whose `push` that is, the class `W<1>` says.
    if (maps.st && owner_of_member_template_not_made(tid, *maps.st)) {
        ++g_arguments_without_a_type;
        return nullptr;
    }
    std::string_view nm = template_id_name(tid);
    auto it = maps.collected->alias_templates.find(nm);
    if (it == maps.collected->alias_templates.end()) {
        return nullptr;
    }
    const Node* tdecl = it->second;
    const Node* ad = alias_decl_from_template(*tdecl);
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
    // #2058 (round 3, G1) — `alias_templates` is first-wins by bare
    // name: a head PINNED to another same-named ALIAS template
    // (`my::cond_t` beside `std::cond_t`) reads that one's body; a head
    // pinned to anything else is not this fold's (nothing is folded).
    bool pinned_other = false;
    if (!head_decl && unpinned_head_is_a_guess(nm, maps)) {
        return nullptr;   // #2058 (round 4, G1) — a guess decides no pick
    }
    if (head_decl && head_decl->ast_node && head_decl->ast_node != ad) {
        const Node* hit = nullptr;
        if (auto ait = maps.collected->alias_templates_all.find(nm);
            ait != maps.collected->alias_templates_all.end()) {
            for (const Node* cand : ait->second) {
                if (alias_decl_from_template(*cand) == head_decl->ast_node) {
                    hit = cand;
                    break;
                }
            }
        }
        if (!hit) return nullptr;
        tdecl = hit;
        ad = alias_decl_from_template(*tdecl);
        pinned_other = true;
    }
    if (!ad || ad->children.size() < 2) return nullptr;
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
        pinned_other ? maps.collected->class_member_alias_set.count(tdecl) > 0
                     : maps.collected->class_member_alias_templates.count(nm) > 0;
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
        // `maps.collected->class_templates` when the resolver hasn't pinned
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
                auto it_ct = maps.collected->class_templates.find(outer_nm);
                if (it_ct != maps.collected->class_templates.end()) {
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
    if (!build_mapping(*tdecl, tid, mapping, *maps.ti, &pack_map_target,
                       &owned_defaults)) {
        return nullptr;
    }
    SubstitutionResult sub = substitute(*target, mapping, pack_map_target, *maps.ti);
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

bool read_step_of_chain(Node& type, const TargetMaps& maps);
// Try to recognise `<head>::type` where head is a TemplateId (or a
// `using` alias onto one) for a class template that has a `using type
// = X;` member. On match, returns X with template parameters
// substituted by the call args (and partial-spec mapping merged in
// when a more-specialised spec matched).
NodePtr try_inline_type_alias(const Node& qname, const TargetMaps& maps,
                              bool any_member) {
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    const Node& leaf = *qname.children.back();
    if (leaf.kind != NodeKind::NameRef
        || (leaf.text != "type" && (!any_member || leaf.text.empty()))) {
        return nullptr;
    }
    if (const NodePtr read = named_through_class(qname)) {
        return try_inline_type_alias(*read, maps, any_member);
    }
    const Node* head =
        resolve_type_alias_head(
            qname.children[qname.children.size() - 2].get(), maps,
            qname.children.size() >= 3
                ? qname.children[qname.children.size() - 3].get() : nullptr);
    if (!head) {
        return nullptr;
    }
    NodePtr res = inline_type_alias_target(*head, qname, maps, leaf.text);
    // `using type = ratio<A::num, g>;` with a member `g` of the same class: the class has to be asked.
    if (res && any_dependent_name_ref(*res) && !any_dependent_name_ref(qname)) return nullptr;
    return res && read_step_of_chain(*res, maps) ? std::move(res) : nullptr;
}

// `T()` where `T` is a value-alias class (or a `using` alias onto
// one) — value-initialised temporary of `integral_constant<…,V>` is
// observably `V` once the implicit `operator T() const` runs: where the
// expression is converted to an arithmetic type (`Reading::arithmetic`).
// Same substrate as `T::value`; we collapse the construct + convert
// chain directly so the tree-interp doesn't need to model
// constructor / conversion-operator dispatch on this pattern.
bool operator_is_declared_for(const Node& operation, std::string_view name, const TargetMaps& maps);
// Does `tid`, whose name is not bound yet, perhaps name a function: `rank<decltype(Box(x))>()` with a `rank` of the program
// beside the class `std::rank`?
bool may_name_a_function(const Node& tid, const TargetMaps& maps) {
    if (!maps.st || tid.kind != NodeKind::TemplateId || tid.children.empty() || !tid.children[0]
        || tid.children[0]->kind != NodeKind::NameRef || tid.children[0]->resolved_decl) return false;
    if (!maps.function_templates) {
        maps.function_templates = std::make_shared<std::unordered_set<std::string_view>>();
        for (const auto& d : maps.st->all_decls())
            if (d && d->kind == DeclKind::Function && d->is_template) maps.function_templates->insert(d->name);
    }
    return maps.function_templates->count(tid.children[0]->text) != 0;
}
NodePtr try_inline_value_alias_default_ctor(
    const Node& call_expr, const Node* operation,
    const TargetMaps& maps) {
    if (call_expr.kind != NodeKind::CallExpr
        || call_expr.children.size() < 2) {
        return nullptr;
    }
    // Empty arg list — only the default `T()` / `T{}` shape is safe. A
    // single-arg `T(x)` would be a copy/conversion construction
    // that we don't yet model.
    const Node& args = *call_expr.children[1];
    if ((args.kind != NodeKind::ArgList && args.kind != NodeKind::InitList) || !args.children.empty()) {
        return nullptr;
    }
    // `std::true_type()`: the alias as `std::true_type::value` finds it.
    const Node* const callee = call_expr.children[0].get();
    if (callee && may_name_a_function(*callee, maps)) return nullptr;
    const bool qualified = callee && callee->kind == NodeKind::QualifiedName && callee->children.size() >= 2;
    const Node* head = resolve_value_alias_head(
        qualified ? callee->children.back().get() : callee, maps,
        qualified ? callee->children[callee->children.size() - 2].get() : nullptr);
    if (!head || (operation && operator_is_declared_for(*operation, template_id_name(*head), maps))) return nullptr;
    const ReadFor read{true, operation};
    // An alias template says nothing itself: what it names must be such a
    // class (`make_index_sequence<3>()` is an object without a `value`).
    const auto is_constant_class = [&](const Node& tid) {
        return tid.kind == NodeKind::TemplateId && !tid.children.empty() && tid.children[0]
            && (standard_constant_template(*tid.children[0]) || value_alias_template_for_use(tid, maps));
    };
    if (!is_constant_class(*head)) {
        const NodePtr target = try_inline_alias_template(*head, maps);
        return target && is_constant_class(*target) ? inline_value_alias_expr(*target, call_expr, maps, read) : nullptr;
    }
    return inline_value_alias_expr(*head, call_expr, maps, read);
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

// #2791 — does the declaration `vd` (reached through `wrapper`: the
// TemplateDecl, the DeclModifierList or the VarDecl itself) of a
// variable template, at the declared type `type` (substituted), name
// an OBJECT whose identity a use can observe? Only a `constexpr` or a
// `const` variable is a value every read may replace by its
// initialiser, and only one that is not computed at run time; a
// reference to something that has a name is that name.
// The modifier list a variable template's declaration sits in:
// `TemplateDecl(params, [RequiresClause,] DeclModifierList(kw…, VarDecl))`
// (`template_wrapped_decl` already looks through it, to the VarDecl),
// or the spec's registered node itself.
const Node* modifier_list_of(const Node* n) {
    if (n && n->kind == NodeKind::TemplateDecl) {
        for (const auto& c : n->children) {
            if (c && c->kind == NodeKind::DeclModifierList) return c.get();
        }
        return nullptr;
    }
    return n && n->kind == NodeKind::DeclModifierList ? n : nullptr;
}

bool has_modifier(const Node* n, KeywordId k) {
    for (n = modifier_list_of(n);
         n && n->kind == NodeKind::DeclModifierList && !n->children.empty();
         n = n->children.back().get()) {
        for (const auto& kw : n->children) {
            if (kw && kw->kind == NodeKind::TokenKw && kw->keyword_id == k)
                return true;
        }
    }
    return false;
}

bool has_constexpr_modifier(const Node* n) {
    return has_modifier(n, KeywordId::Constexpr);
}

bool has_thread_local_modifier(const Node* n) {
    return has_modifier(n, KeywordId::ThreadLocal);
}

// An array is an object whatever its specifiers: a use subscripts it, takes
// its address or its size, and none of that is said of a braced list (#1491).
bool is_array_through_aliases(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (!t || t->kind == NodeKind::ArrayType) return t != nullptr;
        const Declaration* d = t->resolved_decl;
        t = d && d->ast_node && !d->is_template ? ast_helpers::alias_target_of(*d->ast_node)
                                                : nullptr;
    }
    return false;
}

bool is_class_through_aliases(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        t = ast_helpers::peel_cv(t);
        const Node* head = t && t->kind == NodeKind::TemplateId && !t->children.empty()
            ? t->children[0].get() : t;
        if (head && !head->resolved_decl && head->kind == NodeKind::QualifiedName
            && !head->children.empty()) head = head->children.back().get();
        const Declaration* const d = head ? head->resolved_decl : nullptr;
        const Node* def = d ? d->ast_node.get() : nullptr;
        if (def && def->kind == NodeKind::TemplateDecl) def = class_decl_from_template(*def);
        if (!def || def->kind == NodeKind::ClassDecl) return def != nullptr;
        t = !d->is_template ? ast_helpers::alias_target_of(*def) : nullptr;
    }
    return false;
}

// The initialiser of a reference that a use can stand for: no temporary.
bool names_its_referent(const Node& init) {
    const Node& e = *ast_helpers::peel_parens(&init);
    switch (e.kind) {
    case NodeKind::NameRef:
    case NodeKind::QualifiedName:
    case NodeKind::TemplateId:
    case NodeKind::SubscriptExpr:
    case NodeKind::StringLit:
        return true;
    case NodeKind::MemberAccess:
        return !e.children.empty() && e.children[0]
            && (e.punct_id == PunctuatorId::Arrow || names_its_referent(*e.children[0]));
    case NodeKind::UnaryOp:
        return e.punct_id == PunctuatorId::Star;
    default:
        return false;
    }
}

bool var_template_names_object(const Node* wrapper, const Node* type, const Node* init,
                               const SymbolTable* st, const Declaration* primary,
                               bool assume = false) {
    if (is_array_through_aliases(type)) return true;
    if (!type || has_constexpr_modifier(wrapper)) return false;
    const bool reference = type->kind == NodeKind::ReferenceType;
    if (init && RunTimeInitializer(st, primary ? primary->owning_scope : nullptr, assume)
                    .runs(init, !reference)) return true;
    if (reference && init) return !names_its_referent(*init);
    const Node* t = type;
    while (t && t->kind == NodeKind::QualifiedType
           && t->keyword_id != KeywordId::Const && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->kind == NodeKind::ReferenceType) return false;
    // A constant of class type is no constant expression ([expr.const]): one
    // object, constructed once.
    return !type_is_const_through_aliases(type) || is_class_through_aliases(type);
}

// The primary's own answer, read before any argument is known: an
// object-naming primary's DEPENDENT use is left as written, so that
// each instance body names its own specialisation's object
// (`materialize_var_template_objects_in`) instead of a copy of the
// primary's initialiser.
bool primary_names_object(const Node& primary_tdecl, const SymbolTable* st, bool assume = false) {
    const Node* vd = var_decl_from_template(primary_tdecl);
    if (!vd || vd->children.empty() || !vd->children[0]) return false;
    const Node* type = vd->children[0].get();
    if (is_array_through_aliases(type)) return true;
    const Declaration* const primary = st ? st->primary_for_template_decl(&primary_tdecl) : nullptr;
    const Node* const init = var_decl_init(*vd);
    if (init && !has_constexpr_modifier(&primary_tdecl)
        && RunTimeInitializer(st, primary ? primary->owning_scope : nullptr, assume)
               .runs(init, type->kind != NodeKind::ReferenceType)) return true;
    // A dependent declared type (`T v;`) is decided per use, after
    // substitution; here only `const` WRITTEN on it settles it.
    if (type->kind == NodeKind::QualifiedType
        && type->keyword_id == KeywordId::Const && !is_class_through_aliases(type)) {
        return false;
    }
    if (type->is_dependent) return !has_constexpr_modifier(&primary_tdecl);
    return var_template_names_object(&primary_tdecl, type, init, st, primary, assume);
}

// The TemplateParamList of the template a TemplateId head (or a
// TemplateDecl) names; null when unknown.
const Node* template_params_of(const Node* tdecl) {
    return tdecl && tdecl->kind == NodeKind::TemplateDecl
                && !tdecl->children.empty() && tdecl->children[0]
                && tdecl->children[0]->kind == NodeKind::TemplateParamList
        ? tdecl->children[0].get() : nullptr;
}

const Node* template_param_at_index(const Node* params, std::size_t i) {
    if (!params || params->children.empty()) return nullptr;
    const Node* p = params->children[std::min(i, params->children.size() - 1)].get();
    if (i >= params->children.size() && p && !p->is_pack) return nullptr;
    return p;
}

bool mentions_injected_class_name(const Node& n, const Node* param,
                                  bool type_slot);

// The arguments of a TemplateArgList, each against its parameter of
// `params` (null: unknown, and a bare class-template name there is
// taken as a template-template argument).
bool args_mention_injected_class_name(const Node& args, const Node* params) {
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        const Node* a = args.children[i].get();
        if (a && mentions_injected_class_name(
                     *a, template_param_at_index(params, i), false)) {
            return true;
        }
    }
    return false;
}

// #2791 — does the template argument `n` name a class template's
// INJECTED-CLASS-NAME (`B` written inside `template<class T> struct B`)?
// That is the dependent current specialisation, which instantiation
// replaces by `B<int>`; nothing marks it `is_dependent`, so a fold over
// the pattern would otherwise spell `sv<B*>` literally. The test is the
// instantiator's own (`is_dependent_injected_class_name_arg`): a bare
// class-template name binding a TYPE parameter; and a bare class-template
// name under a declarator (`B*`, `const B`, `B&`, `B::type`) can only be
// one (`type_slot`).
bool mentions_injected_class_name(const Node& n, const Node* param,
                                  bool type_slot) {
    if (n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName) {
        if (param && is_dependent_injected_class_name_arg(*param, &n))
            return true;
        if (type_slot) {
            const Declaration* d = n.resolved_decl;
            if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
                && n.children.back()) {
                d = n.children.back()->resolved_decl;
            }
            if (d && d->kind == DeclKind::Type && d->is_template) return true;
        }
        if (n.kind == NodeKind::NameRef) return false;
    }
    if (n.kind == NodeKind::TemplateId) {
        // The head names a template, never the injected-class-name.
        if (n.children.size() < 2 || !n.children[1]) return false;
        const Node* head = n.children[0].get();
        if (head && head->kind == NodeKind::QualifiedName
            && !head->children.empty()) {
            head = head->children.back().get();
        }
        const Declaration* hd = head ? head->resolved_decl : nullptr;
        return args_mention_injected_class_name(
            *n.children[1],
            template_params_of(hd ? hd->template_decl_node.get() : nullptr));
    }
    for (const auto& c : n.children) {
        if (c && mentions_injected_class_name(*c, nullptr, true)) return true;
    }
    return false;
}

// Is this `template<class V> int H::b = sizeof(V);`, moved into its class or not?
bool defines_member_outside(const Node& tdecl) {
    const Node* vd = var_decl_from_template(tdecl);
    return vd && vd->children.size() >= 2 && vd->children[1]
        && (vd->is_out_of_line_static_def || vd->children[1]->kind == NodeKind::QualifiedName);
}

const Node* pinned_var_template_of(const Node& tid);

// `f<int>` for a function template `f`, `__iife_vt_0<int>()` (lower_lambdas.cpp):
// lowering resolves these for an object declared late (`Lowerer::late_objects_`).
bool names_function_specialization(const Node& n) {
    if (n.kind != NodeKind::TemplateId || n.children.empty() || !n.children[0]) return false;
    const Node& head = *n.children[0];
    const bool member = head.kind == NodeKind::QualifiedName && head.children.size() == 2
        && head.children[0] && head.children[1];
    const Node& name = member ? *head.children[1] : head;
    if (name.kind != NodeKind::NameRef) return false;
    if (name.text.substr(0, 7) == "__iife_") return true;
    const Declaration* const cls = member ? head.children[0]->resolved_decl : nullptr;
    const auto* const found = cls && cls->introduced_scope ? cls->introduced_scope->find_direct(name.text) : nullptr;
    const Declaration* const d = name.resolved_decl ? name.resolved_decl
        : found && found->size() == 1 ? found->front() : head.resolved_decl;
    return d && d->kind == DeclKind::Function && d->is_template;
}

// A type that is no template's specialisation, or an expression of literals,
// names (of such a variable template's specialisation too) and built-in
// operators.
bool needs_no_resolution(const Node& n, int depth = 0) {
    if (names_function_specialization(n)) return true;
    if (n.kind == NodeKind::TemplateId) {
        const Node* td = depth < 16 ? pinned_var_template_of(n) : nullptr;
        const Node* vd = td && td->children.size() > 1 ? td->children[1].get() : nullptr;
        if (!vd || vd->kind != NodeKind::VarDecl || n.children.size() < 2) return false;
        const auto simple = [&](const NodePtr& c) {
            return !c || needs_no_resolution(*c, depth + 1);
        };
        return simple(n.children[1]) && simple(vd->children[0])
            && (vd->children.size() < 3 || simple(vd->children[2]));
    }
    if (n.resolved_decl && n.resolved_decl->is_template) return false;
    switch (n.kind) {
    case NodeKind::NameRef:
    case NodeKind::QualifiedName:
        break;
    case NodeKind::BuiltinType:
    case NodeKind::PointerType:
    case NodeKind::ReferenceType:
    case NodeKind::FunctionType:   // of `int (*)(int)`, its parameters
    case NodeKind::ParamList:
    case NodeKind::ParamDecl:
    case NodeKind::MemberPointerType:
    case NodeKind::QualifiedType:
    case NodeKind::ArrayType:
    case NodeKind::IntegerLit:
    case NodeKind::FloatLit:
    case NodeKind::CharLit:
    case NodeKind::StringLit:
    case NodeKind::BoolLit:
    case NodeKind::NullPtrLit:
    case NodeKind::SizeofExpr:
    case NodeKind::SizeofType:
    case NodeKind::ParenExpr:
    case NodeKind::UnaryOp:
    case NodeKind::BinaryOp:
    case NodeKind::TernaryExpr:
    case NodeKind::CastExpr:
    case NodeKind::TemplateArgList:
    case NodeKind::ArgList:
    case NodeKind::InitList:
        break;
    case NodeKind::CallExpr: {   // `T(40)`, `Tracked(1)`
        const Node* callee = n.children.empty() ? nullptr : n.children[0].get();
        if (!callee
            || (callee->kind != NodeKind::BuiltinType && !names_function_specialization(*callee)
                && !(callee->resolved_decl && callee->resolved_decl->kind == DeclKind::Type)))
            return false;
        break;
    }
    default:
        return false;
    }
    return std::all_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return !c || needs_no_resolution(*c, depth); });
}

// Is `tdecl` a member of the class of `scope` as opposed to `template <> L S::m<int>{8};`?
bool is_declared_in_class(const Scope& scope, const Node& tdecl) {
    const Node* cls = scope.owning_decl ? scope.owning_decl->ast_node.get() : nullptr;
    if (cls && cls->kind == NodeKind::TemplateDecl) cls = class_decl_from_template(*cls);
    if (!cls) return true;
    for (const auto& body : cls->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children)
            if (m.get() == &tdecl) return true;
    }
    return false;
}

// `template <> …`
bool is_explicit_specialization(const Node* tdecl) {
    return tdecl && tdecl->kind == NodeKind::TemplateDecl && !tdecl->children.empty()
        && tdecl->children[0] && tdecl->children[0]->kind == NodeKind::TemplateParamList
        && tdecl->children[0]->children.empty();
}

// Is one of the arguments a value that nobody has computed yet?
bool value_argument_has_no_value(const Node& args, const Node& primary_tdecl, SymbolTable& st) {
    const Node* const params = primary_tdecl.children.empty() ? nullptr : primary_tdecl.children[0].get();
    for (std::size_t i = 0; params && !params->children.empty() && i < args.children.size(); ++i) {
        const Node* const param = params->children[std::min(i, params->children.size() - 1)].get();
        const Node* const arg = args.children[i].get();
        if (arg && param && param->kind == NodeKind::TemplateNonTypeParam && !param->children.empty() && param->children[0]
            && !any_dependent_name_ref(*arg) && argument_awaits_the_backend(*arg, *param->children[0], st)) return true;
    }
    return false;
}

// #2791 — the one object of the specialisation `tid` (concrete
// arguments) of the object-naming variable template `primary_tdecl`,
// declared at namespace scope next to the primary under the name
// `vt<args>` (registry spelling, defaults filled) and found again by
// that name: every use of `vt<int>`, in any body, names ONE variable.
// Its definition (`type` and `init` already substituted) is parked in
// `SymbolTable::pending_var_template_objects` until
// `drain_var_template_objects` can insert it. Null: not declarable
// (a class-scope member template, an argument the speller refuses) —
// the caller keeps the fold.
// `spec_tdecl`: the TemplateDecl of the specialisation picked, if any.
const Declaration* declare_var_template_object(
        const Node& tid, const Node& primary_tdecl, const Node& body_vd,
        const Node* wrapper, const Node* spec_tdecl, NodePtr type, NodePtr init,
        const TargetMaps& maps, const std::string& use_ns) {
    SymbolTable* st = maps.st;
    if (!st || !type) return nullptr;
    Declaration* primary = st->primary_for_template_decl(&primary_tdecl);
    if (!primary || !primary->owning_scope) return nullptr;
    // A static member's object lives beside its class, under the name the
    // class gives it (`H<int>::b<char>`).
    Scope* scope = primary->owning_scope;
    std::string owner;
    const Node* anchor = &primary_tdecl;
    while (scope->kind == ScopeKind::Class && scope->owning_decl && scope->parent
           && !scope_inside_template(scope)) {
        owner = std::string(scope->owning_decl->name) + "::" + owner;
        // An instance is in no list of declarations; its template is.
        const Declaration* pattern = scope->owning_decl->specialization_of;
        anchor = pattern && pattern->template_decl_node ? pattern->template_decl_node
                                                        : scope->owning_decl->ast_node;
        scope = scope->parent;
    }
    if (scope->kind != ScopeKind::Global
        && scope->kind != ScopeKind::Namespace) {
        return nullptr;
    }
    // The declaration in the class says nothing of the definition's
    // initialiser when that is written outside.
    if (!owner.empty() && !init && !has_modifier(&primary_tdecl, KeywordId::Inline)
        && !defines_member_outside(primary_tdecl)) return nullptr;
    std::vector<const Node*> requested;
    for (const auto& a : tid.children[1]->children) {
        if (!a) return nullptr;
        requested.push_back(a.get());
    }
    std::vector<NodePtr> pad_storage;
    pad_requested_with_primary_defaults(requested, &primary_tdecl,
                                        pad_storage, *maps.ti);
    // The object's identity is spelled under the INSTANCE-KEY contract
    // (`spell_template_argument_for_key`: the integral NTTP by value
    // against the primary's parameter, else the registry key through
    // the CB-212 alias hook) — never a speller of its own: `vt<Id<int>>`,
    // `vt<std::decay_t<int>>` and `vt<int>` are ONE variable.
    const Node* params =
        !primary_tdecl.children.empty() && primary_tdecl.children[0]
                && primary_tdecl.children[0]->kind
                       == NodeKind::TemplateParamList
            ? primary_tdecl.children[0].get() : nullptr;
    // `vt<typename If<(same<int, char>), int, double>::type>` is `vt<double>`: the alias is read by a value.
    const long guesses = undecided_alias_pick_count();
    Node values;
    values.kind = NodeKind::TemplateArgList;
    bool wants = false;
    for (const Node* r : requested) {
        if (!r) return nullptr;
        NodePtr named = type_naming_nttp_to_evaluate(*r, *st);
        wants |= named != nullptr;
        values.children.push_back(named ? std::move(named) : deep_copy(*r));
        wants |= (mentions_alias_template(*r, *st) && expose_values_behind_aliases(values.children.back(), *st))
            || nested_nttp_arg_wants_evaluation(*r, *maps.ti);
    }
    if (wants || some_nttp_arg_wants_evaluation(primary_tdecl, requested, *maps.ti)) {
        evaluate_arg_copies(maps, values, params, maps.cur_inline_depth,
                            [](const std::vector<const Node*>&) { return false; });
        if (values.children.size() != requested.size()) return nullptr;
        for (std::size_t i = 0; i < requested.size(); ++i) requested[i] = values.children[i].get();
    }
    // Each translation unit has its own `static` one, or one of an unnamed
    // namespace; they share the scope under `--program`.
    std::string name = owner + std::string(primary->name);
    bool own_of_tu = owner.empty() && has_modifier(&primary_tdecl, KeywordId::Static);
    for (const Scope* s = scope; s && !own_of_tu; s = s->parent)
        own_of_tu = s->is_unnamed_namespace;
    if (own_of_tu && primary_tdecl.tu_index != 0)
        name = "$tu" + std::to_string(primary_tdecl.tu_index) + "::" + name;
    name += '<';
    for (std::size_t i = 0; i < requested.size(); ++i) {
        if (!requested[i]) return nullptr;
        const Node* param = nullptr;
        if (params && !params->children.empty()) {
            const std::size_t pi = std::min(i, params->children.size() - 1);
            param = params->children[pi].get();
            if (i >= params->children.size() && param && !param->is_pack)
                param = nullptr;
        }
        if (i) name += ", ";
        const std::size_t tj = canonical::nttp_param_type_index(param, params);
        if (!spell_template_argument_for_key(
                *requested[i], param, name, *st,
                tj < requested.size() ? requested[tj] : nullptr)) {
            return nullptr;
        }
    }
    name += '>';
    // A type that an alias picks before its condition has a value is a guess, and no name for an object.
    const InstanceRegistry* const made = st->instance_registry();
    if (undecided_alias_pick_count() != guesses && (!made || !made->root_ast())) return nullptr;
    if (const auto* bucket = scope->find_direct(name)) {
        for (Declaration* d : *bucket) {
            if (d && d->kind == DeclKind::Variable) return d;
        }
    }
    // Lowering has collected the globals already: an object nobody is told
    // of would never be emitted. The caller keeps the value fold.
    // The same for one whose initialiser needs a pass that is over (a call to
    // resolve, a constructor to pick, an instance to make).
    if (st->var_template_objects_closed()) {
        if (!st->late_object_sink() || !needs_no_resolution(*type)) return nullptr;
        if (init && !needs_no_resolution(*init)) {
            // A constant of another template or a trait in it (`fits<F>`) may be all there is.
            Node folded;
            folded.kind = NodeKind::VarDecl;
            folded.start_loc = body_vd.start_loc;
            folded.end_loc = body_vd.end_loc;
            folded.children.push_back(deep_copy(*type));
            folded.children.push_back(deep_copy(*body_vd.children[1]));
            folded.children.push_back(std::move(init));
            rewrite(folded, maps, maps.cur_inline_depth + 1, use_ns);
            fold_intrinsics(folded, *st);
            init = std::move(folded.children[2]);
            if (!init || !needs_no_resolution(*init)) return nullptr;
        }
    }
    const std::string_view interned = st->intern(name);
    auto vd = std::make_unique<Node>();
    vd->kind = NodeKind::VarDecl;
    vd->start_loc = body_vd.start_loc;
    vd->end_loc = body_vd.end_loc;
    vd->tu_index = primary_tdecl.tu_index;
    vd->tu_order = primary_tdecl.tu_order;
    auto nm = std::make_unique<Node>();
    nm->kind = NodeKind::NameRef;
    nm->text = interned;
    nm->start_loc = body_vd.start_loc;
    nm->end_loc = body_vd.end_loc;
    vd->children.push_back(std::move(type));
    vd->children.push_back(std::move(nm));
    if (init) vd->children.push_back(std::move(init));
    Declaration* d = st->make_declaration(interned, DeclKind::Variable,
                                          scope, vd.get());
    d->location = vd->start_loc;
    // An explicit specialisation is defined where it is written, in the order
    // of the variables around it, and `inline` only when it says so.
    const bool written_out = is_explicit_specialization(spec_tdecl)
        && (owner.empty() || !is_declared_in_class(*primary->owning_scope, *spec_tdecl));
    if (written_out) {
        anchor = spec_tdecl;
        vd->tu_index = spec_tdecl->tu_index;
        vd->tu_order = spec_tdecl->tu_order;
    }
    // A templated variable's initialisation is unordered
    // ([basic.start.dynamic]/1): the first-read route of an `inline`
    // variable, which is also what makes every TU's `vt<int>` one.
    d->is_inline = !written_out || has_modifier(spec_tdecl, KeywordId::Inline);
    d->is_constexpr = has_constexpr_modifier(wrapper);
    d->is_implicit_instance = !is_explicit_specialization(spec_tdecl);
    vd->children[1]->resolved_decl = d;
    // Its initialiser may use other variable templates; declared first,
    // so a cycle (`a<T> = b<T>`, `b<T> = a<T>`) finds this object.
    if (vd->children.size() >= 3 && vd->children[2]) {
        rewrite(*vd, maps, maps.cur_inline_depth + 1, use_ns);
    }
    auto mods = std::make_unique<Node>();
    mods->kind = NodeKind::DeclModifierList;
    mods->start_loc = vd->start_loc;
    mods->end_loc = vd->end_loc;
    mods->tu_index = vd->tu_index;
    mods->tu_order = vd->tu_order;
    auto add_kw = [&](KeywordId k) {
        auto kw = std::make_unique<Node>();
        kw->kind = NodeKind::TokenKw;
        kw->keyword_id = k;
        kw->start_loc = vd->start_loc;
        kw->end_loc = vd->start_loc;
        mods->children.push_back(std::move(kw));
    };
    if (d->is_inline) add_kw(KeywordId::Inline);
    if (d->is_constexpr) add_kw(KeywordId::Constexpr);
    if (has_thread_local_modifier(wrapper)) add_kw(KeywordId::ThreadLocal);
    mods->children.push_back(std::move(vd));
    const Node& declaration = *mods;
    st->pending_var_template_objects().push_back(
        {anchor, std::move(mods)});
    if (st->var_template_objects_closed()) st->late_object_sink()(declaration, scope);
    return d;
}

// `object`, the name of a specialization of a variable template, as the callee of a call: the full path
// `::n::add<5>`. Overload resolution leaves the `operator()` that it picks on the callee, and the object is
// looked up by name again; `add<5>` alone is found only from `n`, or is another one, `::add<5>`.
NodePtr object_as_callee(NodePtr object) {
    const Declaration* const d = object->kind == NodeKind::NameRef ? object->resolved_decl : nullptr;
    if (!d || d->kind != DeclKind::Variable) return object;
    std::vector<const Scope*> outer;
    for (const Scope* s = d->owning_scope; s && s->kind != ScopeKind::Global; s = s->parent) {
        if (s->kind != ScopeKind::Namespace) return object;
        if (s->is_unnamed_namespace) continue;
        if (s->name.empty()) return object;
        outer.push_back(s);
    }
    if (outer.empty()) {
        object->is_global_qualified = true;
        return object;
    }
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = object->start_loc;
    path->end_loc = object->end_loc;
    path->is_global_qualified = true;
    path->resolved_decl = d;
    for (auto ns = outer.rbegin(); ns != outer.rend(); ++ns) {
        auto part = std::make_unique<Node>();
        part->kind = NodeKind::NameRef;
        part->text = (*ns)->name;
        part->resolved_decl = (*ns)->owning_decl;
        part->start_loc = object->start_loc;
        part->end_loc = object->start_loc;
        path->children.push_back(std::move(part));
    }
    path->children.push_back(std::move(object));
    return path;
}

// Path (1) of the rewrite loop: `name<args>` where `name` is a
// registered variable template → the (spec-selected) initializer
// with template parameters substituted. Returns null when the fold
// doesn't apply (unknown name, dependent args with specs pending,
// substitution failure).
// Is `c`, a part of `n`, used as the variable it names: the operand of `&` or
// what a reference is bound to?
bool takes_address_of(const Node& n, const Node& c) {
    if (c.kind != NodeKind::TemplateId) return false;
    if (n.kind == NodeKind::UnaryOp && n.punct_id == PunctuatorId::Amp) return true;
    return n.kind == NodeKind::VarDecl && n.children.size() >= 3 && n.children[2].get() == &c
        && n.children[0] && n.children[0]->kind == NodeKind::ReferenceType;
}

// The variable template of a namespace that `tid` names; null for one of a class
// (an instance has its own) and for a head not looked up yet.
const Node* namespace_var_template_of(const Node& tid, const SymbolTable& st) {
    const Node* td = pinned_var_template_of(tid);
    const Declaration* d = td ? st.primary_for_template_decl(td) : nullptr;
    return d && d->owning_scope && d->owning_scope->kind != ScopeKind::Class ? td : nullptr;
}

bool is_addressed_template(const Node& tid, const SymbolTable& st) {
    if (const Node* td = namespace_var_template_of(tid, st);
        td && st.addressed_variable_templates.count(td)) return true;
    return st.addressed_variable_template_names.count(template_id_name(tid)) != 0;
}

// Is it, or may it be? `reading`: how this place reads it (`reading_of`). The object of a member access or of a call and what a function returns keep the
// value unless the program takes the address of a specialisation of that template
// somewhere, when both must be one object.
bool use_needs_object(const Node& n, const Node& c, const TargetMaps& maps, Reading reading) {
    if (takes_address_of(n, c)) return true;
    const SymbolTable* const st = maps.st;
    if (c.kind != NodeKind::TemplateId || !st) return false;
    // The parameters of a call that converts its arguments take no reference.
    if (reading.object && n.kind != NodeKind::SizeofType && !(n.kind == NodeKind::ArgList && reading.arithmetic))
        return true;
    return (n.kind == NodeKind::ArgList || n.kind == NodeKind::InitList
            || n.kind == NodeKind::ReturnStmt
            || ((n.kind == NodeKind::MemberAccess || n.kind == NodeKind::CallExpr) && n.children[0].get() == &c))
        && is_addressed_template(c, *st);
}

void note_addressed_templates(const Node& n, SymbolTable& st, bool returns_reference = false) {
    if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::LambdaExpr) {
        returns_reference = !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::ReferenceType;
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        if (takes_address_of(n, *c)
            || (returns_reference && n.kind == NodeKind::ReturnStmt
                && c->kind == NodeKind::TemplateId)) {
            if (const Node* td = namespace_var_template_of(*c, st))
                st.addressed_variable_templates.insert(td);
            else
                st.addressed_variable_template_names.insert(template_id_name(*c));
        }
        note_addressed_templates(*c, st, returns_reference);
    }
}

// The `const` a `constexpr` variable's type has ([dcl.constexpr]/6), on the
// element of an array.
void add_object_const(NodePtr& type) {
    NodePtr* slot = &type;
    while ((*slot)->kind == NodeKind::ArrayType && !(*slot)->children.empty()
           && (*slot)->children[0]) {
        slot = &(*slot)->children[0];
    }
    if (type_is_const_through_aliases(slot->get())
        || (*slot)->kind == NodeKind::ReferenceType) {
        return;
    }
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = (*slot)->start_loc;
    q->end_loc = (*slot)->end_loc;
    q->children.push_back(std::move(*slot));
    *slot = std::move(q);
}

// Does `n` name, without a qualifier, a member of `cls` that is of `kind`: `call<F>(x)`, `&call<F>`?
bool names_member_of(const Node& n, const Scope& cls, DeclKind kind) {
    if (n.kind == NodeKind::NameRef) {
        const auto* found = cls.find_direct(n.text);
        return found && std::any_of(found->begin(), found->end(),
                                    [&](const Declaration* d) { return d && d->kind == kind; });
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        // The `m` of `x.m` and of `X::m` is no name of this class.
        if (i > 0 && (n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess)) break;
        if (n.children[i] && names_member_of(*n.children[i], cls, kind)) return true;
    }
    return false;
}

// `tree`, a part of the declaration of the member variable template `primary`
// with the arguments of the use `tid` put in, as it reads outside the class:
// what it names of the members of the class is named through the class.
NodePtr outside_class(NodePtr tree, const Node& tid, const Declaration* primary, DeclKind kind,
                      const SubstitutionMap& mapping, const SubstitutionPackMap& pack_map,
                      const TargetMaps& maps) {
    const Scope* home = primary ? primary->owning_scope : nullptr;
    const Declaration* cls = home && home->kind == ScopeKind::Class ? home->owning_decl : nullptr;
    const Node* cd = cls ? cls->ast_node.get() : nullptr;
    if (!cd || cd->kind != NodeKind::ClassDecl || !names_member_of(*tree, *home, kind))
        return tree;
    const Node* head = tid.children[0].get();
    NodePtr named;
    if (head->kind == NodeKind::QualifiedName && head->children.size() == 2
        && head->children[0]) {
        named = deep_copy(*head->children[0]);
    } else {
        named = std::make_unique<Node>();
        named->kind = NodeKind::NameRef;
        named->text = cls->name;
        named->resolved_decl = cls;
        named->start_loc = tid.start_loc;
        named->end_loc = tid.end_loc;
    }
    tree = requalify_lifted_initializer(std::move(tree), *cd, nullptr, *named, mapping,
                                        pack_map, *maps.ti, maps.st);
    pin_qualified_constant_calls(*tree, *maps.st, home);
    return tree;
}

// The initialiser calls a member function, or takes its address.
NodePtr initialiser_outside_class(NodePtr init, const Node& tid,
                                  const Declaration* primary,
                                  const SubstitutionMap& mapping,
                                  const SubstitutionPackMap& pack_map,
                                  const TargetMaps& maps) {
    return outside_class(std::move(init), tid, primary, DeclKind::Function, mapping, pack_map, maps);
}

bool names_any(const Node* n, const Node& params) {
    if (!n) return false;
    if (n->kind == NodeKind::NameRef) {
        for (const auto& p : params.children) {
            if (p && ast_helpers::template_param_name(*p) == n->text) return true;
        }
        return false;
    }
    for (const auto& c : n->children) {
        if (names_any(c.get(), params)) return true;
    }
    return false;
}

// `C<int>::vt<2>`, `vt` declared in the class template `C` as `N * sizeof(T)`:
// `T` is the argument the qualifier gives. False when a specialisation of `C`
// may be the class named: its instance then answers.
bool bind_enclosing_class_arguments(const Node& tid, const Declaration* primary,
                                    const Node& var_decl, SubstitutionMap& mapping,
                                    SubstitutionPackMap& pack_map,
                                    std::vector<NodePtr>& owned,
                                    const TargetMaps& maps) {
    const Scope* home = primary ? primary->owning_scope : nullptr;
    const Declaration* cls = home && home->kind == ScopeKind::Class ? home->owning_decl : nullptr;
    const Node* tdecl = cls && cls->is_template ? cls->template_decl_node.get() : nullptr;
    const Node* params = tdecl ? template_params_of(tdecl) : nullptr;
    if (!params || !names_any(&var_decl, *params)) return true;
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) return true;
    const Node* qualifier = head.children[head.children.size() - 2].get();
    if (qualifier && qualifier->kind != NodeKind::TemplateId)
        qualifier = alias_head_target(qualifier, nullptr, maps);
    if (!qualifier || qualifier->kind != NodeKind::TemplateId
        || template_id_name(*qualifier) != cls->name) return true;
    if (!maps.st->specializations_of(cls).empty()) return false;
    SubstitutionMap outer;
    SubstitutionPackMap outer_packs;
    if (!build_mapping(*tdecl, *qualifier, outer, *maps.ti, &outer_packs, &owned)) return false;
    mapping.insert(outer.begin(), outer.end());
    for (auto& [name, pack] : outer_packs) pack_map.emplace(name, std::move(pack));
    return true;
}

// Does the initializer leave out an argument that may name nothing: `typename T::type`, or the `A` of
// a concept that is given one? With such an argument the whole template-id is ill-formed
// ([temp.deduct.general]/8), so it stays until the argument is known.
bool loses_doubtful_argument(const Node& init, const SubstitutionMap& mapping,
                             const SubstitutionPackMap& packs) {
    const auto contains = [](const Node& n, auto&& is) {
        const auto walk = [&](auto&& self, const Node& m) -> bool {
            return is(m) || std::any_of(m.children.begin(), m.children.end(),
                                        [&](const NodePtr& c) { return c && self(self, *c); });
        };
        return walk(walk, n);
    };
    const auto left_out = [&](std::string_view parameter) {
        return !contains(init, [&](const Node& n) { return n.kind == NodeKind::NameRef && n.text == parameter; });
    };
    const auto doubtful = [&](const Node* a) { return a && any_dependent_name_ref(*a); };
    for (const auto& [parameter, a] : mapping)
        if (doubtful(a) && left_out(parameter)) return true;
    for (const auto& [parameter, arguments] : packs)
        if (std::any_of(arguments.begin(), arguments.end(), doubtful) && left_out(parameter)) return true;
    return false;
}

// `address`: such a use, of a constant as well (#2809).
// `T::A | T::B` in the initializer of a specialization: argument-dependent lookup finds what is
// declared after the template too ([temp.dep.candidate]), so the place of such an operator is
// taken away where that proves a function (#3253).
void see_later_operators(Node& n, const Node& written, const TargetMaps& maps) {
    if (n.tu_order && holds_unproven_operator(n, written, *maps.ti, maps.st)) {
        const std::uint32_t written = std::exchange(n.tu_order, 0);
        if (!operator_may_call_user_function(n)) n.tu_order = written;
    }
    for (const auto& c : n.children)
        if (c) see_later_operators(*c, written, maps);
}

bool has_operator(const Node& n) {
    return n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && has_operator(*c); });
}

NodePtr try_inline_var_template(const Node& tid, const TargetMaps& maps,
                                 const std::string& use_ns, bool address = false) {
    // `T::template vt<int>`: which class `T` is, the instance says.
    if (!tid.children.empty() && tid.children[0]
        && tid.children[0]->kind == NodeKind::QualifiedName
        && any_dependent_name_ref(*tid.children[0])) return nullptr;
    std::string_view nm = template_id_name(tid);
    const Node* primary_tdecl = pick_var_template(tid, nm, maps, use_ns);
    if (!primary_tdecl) return nullptr;
    if (NodePtr full = with_class_defaults(tid, *primary_tdecl, maps)) {
        return try_inline_var_template(*full, maps, use_ns, address);
    }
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
    // Defined outside its class: the definition has the initialiser, and the
    // names of the parameters it uses.
    if (primary && primary->template_decl_node && primary->template_decl_node != primary_tdecl
        && primary->owning_scope && primary->owning_scope->kind == ScopeKind::Class) {
        const Node* const declared = var_decl_from_template(*primary_tdecl);
        if (defines_member_outside(*primary->template_decl_node)
            && declared && !var_decl_init(*declared))
            primary_tdecl = primary->template_decl_node;
    }
    const bool has_specs =
        primary && !maps.st->specializations_of(primary).empty();
    // #2791 — likewise for a variable template that names an object:
    // `vt<T>` in a template body is the object of the specialisation
    // each instance substitutes, never the primary's initialiser.
    const bool object_primary =
        primary && (address || primary_names_object(*primary_tdecl, maps.st));
    const bool dependent_args =
        any_dependent_name_ref(*tid.children[1])
        || has_unresolved_decltype_argument(*tid.children[1], maps.st);
    const bool constrained = primary && primary->associated_constraints();
    // `vt<T, Ts...>` in a template: how many arguments that is, the instance says (#223).
    if (dependent_args
        && (any_dependent_pack_expansion(*tid.children[1]) || has_specs || object_primary || constrained
            || (primary && primary_names_object(*primary_tdecl, maps.st, true)))) {
        return nullptr;
    }
    // It names nothing where its constraints refuse the arguments ([temp.names]/8).
    if (constrained && template_constraints_fail(*primary, *tid.children[1], *maps.st, primary->owning_scope))
        return nullptr;
    // #3337 — a member variable template specialised for this instance of
    // its class (`template <> template <> constexpr int R<int>::vt<long>
    // = 7;`) is in no list of `primary`, which every instance shares.
    // A use pinned to an instance's own copy asks that copy's list: the
    // instantiator placed there the ones that name the instance.
    const Node* spread_spec = nullptr;
    std::vector<PathStep> tid_path;
    const Declaration* pinned = (maps.st ? template_of_named_class(tid, *maps.st) : nullptr);
    if (!pinned) pinned = pinned_template_decl(tid);
    if (!(pinned && is_member_of_instance(*pinned))
        && path_steps(tid, tid_path)
        && pick_spread_member_specialization(tid_path, maps, spread_spec)
               == MemberSpecPick::Undecided) {
        return nullptr;
    }
    // …and so is an argument naming a class template's injected-class-
    // name (`sv<B*>` inside `template<class T> struct B`): each instance
    // substitutes `B<int>` and names THAT object; spelled now it would
    // be a second object, `sv<B*>`, that no instance shares.
    if (object_primary
        && args_mention_injected_class_name(
               *tid.children[1], template_params_of(primary_tdecl))) {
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
        const Node* tparams =
            primary_tdecl->kind == NodeKind::TemplateDecl
                    && !primary_tdecl->children.empty()
                ? primary_tdecl->children[0].get()
                : nullptr;
        if (copy && copy->children.size() >= 2 && copy->children[1]) {
            auto& slots = copy->children[1]->children;
            for (std::size_t i = 0; i < slots.size(); ++i) {
                NodePtr& a = slots[i];
                if (!a) continue;
                // #2698 — a reference parameter's argument names an
                // object; its value is not the argument.
                if (tparams && nttp_param_binds_object(*tparams, i)) continue;
                // Nor is that of `(x)` for `decltype(auto) V`.
                if (a->kind == NodeKind::ParenExpr && template_arg_binds_object(*copy, i)) continue;
                if (NodePtr lit = fold_template_arg(*a, *maps.ti)) {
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
    // `is_pointer_v<conditional_t<(g(1) < 0), int*, A>>`, where only the backend has the value of `g(1)`: the id stays,
    // with the call written in it, until the second wave of the driver has put the value in the place of the call.
    if (!dependent_args && maps.st) {
        NodePtr copy = deep_copy(*use_tid);
        bool shown = false, waits = false;
        for (NodePtr& a : copy->children[1]->children)
            if (a && a->kind != NodeKind::CallExpr) waits |= hangs_on_a_call(a, *maps.st, shown);
        if (waits) {
            ++g_arguments_without_a_type;
            return shown ? std::move(copy) : nullptr;
        }
        if (shown) {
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
    if (spread_spec) {
        body_vd = spread_spec;
        used_spec = true;
    } else if (has_specs) {
        switch (pick_specialization_for_fold(maps, *primary_tdecl,
                                             *use_tid->children[1],
                                             spec_match, pad_storage,
                                             nullptr,
                                             enclosing_of_head(
                                                 *primary_tdecl, *use_tid,
                                                 maps))) {
        case FoldSpecPick::Spec:
            body_vd = var_decl_from_spec_node(*spec_match.spec->ast_node);
            used_spec = body_vd != nullptr;
            break;
        case FoldSpecPick::Undecided:
            return nullptr;   // #2058 — undecided, not the primary
        case FoldSpecPick::Primary:
            break;
        }
    }
    if (!body_vd) body_vd = var_decl_from_template(*primary_tdecl);
    if (!body_vd) return nullptr;
    const Node* init = var_decl_init(*body_vd);
    // A member variable template reads the parameters of its class.
    NodePtr init_in_class;
    const Node* const written_as = !used_spec ? primary_tdecl
        : spec_match.spec ? spec_match.spec->template_decl_node.get() : nullptr;
    if (init && primary && !object_primary && written_as) {
        init_in_class = tree_in_enclosing_class(*init, *use_tid, *primary,
                                                *written_as, *maps.st);
        if (init_in_class) init = init_in_class.get();
    }
    // #2791 — an object-naming template may have no initialiser
    // (`template<class T> M mt;`): its object is default-initialised.
    if (!init && !object_primary) return nullptr;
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
    } else if (!build_mapping(*primary_tdecl, *use_tid, mapping, *maps.ti, &pack_map,
                              &owned_defaults)) {
        return nullptr;
    }
    if (maps.st && !used_spec
        && !bind_enclosing_class_arguments(*use_tid, primary, *body_vd, mapping, pack_map,
                                           owned_defaults, maps)) {
        return nullptr;
    }
    // #2791 — `vt<int>` names a variable ([temp.pre]/1): an lvalue of
    // the declared type with ONE address, which a write through any
    // reference to it is seen by. Replacing the use by its initialiser
    // is right only for a `constexpr` / `const` variable read as a
    // value; any other specialisation becomes its own namespace-scope
    // variable and the use a name of it.
    if (!dependent_args && body_vd->children.size() >= 2
        && body_vd->children[0]) {
        SubstitutionResult ty_sub =
            substitute(*body_vd->children[0], mapping, pack_map, *maps.ti);
        const Node* wrapper = used_spec && spec_match.spec
            ? spec_match.spec->ast_node : primary_tdecl;
        // `T::make()` is a function of the class that `T` is here.
        const auto names_object = [&](const Node* type) {
            if (var_template_names_object(wrapper, type, init, maps.st, primary)) return true;
            if (!init || !any_dependent_name_ref(*init)
                || (has_constexpr_modifier(wrapper) && !has_operator(*init))) return false;
            const SubstitutionResult own = substitute(*init, mapping, pack_map, *maps.ti);
            if (!own.ok || !own.tree) return false;
            if (has_constexpr_modifier(wrapper)) {
                see_later_operators(*own.tree, *init, maps);
                return holds_unproven_operator(*own.tree, *init, *maps.ti, maps.st);
            }
            return var_template_names_object(wrapper, type, own.tree.get(), maps.st, primary);
        };
        if (ty_sub.ok && ty_sub.tree
            && (names_object(ty_sub.tree.get())
                || (address && ty_sub.tree->kind != NodeKind::ReferenceType))) {
            // A static member of a class template: its instance has the object.
            if (primary && is_member_of_class_pattern(*primary)) return nullptr;
            // `v<k>` with `constexpr int k = f("b");` is the object `v<2>`: the id stays until the backend has the value.
            if (value_argument_has_no_value(*use_tid->children[1], *primary_tdecl, *maps.st)) {
                ++g_arguments_without_a_type;
                return nullptr;
            }
            NodePtr obj_init;
            if (init) {
                SubstitutionResult init_sub =
                    substitute(*init, mapping, pack_map, *maps.ti);
                if (!init_sub.ok || !init_sub.tree) return nullptr;
                obj_init = initialiser_outside_class(std::move(init_sub.tree), *use_tid,
                                                     primary, mapping, pack_map, maps);
            }
            if (has_constexpr_modifier(wrapper)) add_object_const(ty_sub.tree);
            const Declaration* d = declare_var_template_object(
                *use_tid, *primary_tdecl, *body_vd, wrapper, used_spec ? written_as : nullptr,
                std::move(ty_sub.tree), std::move(obj_init), maps, use_ns);
            if (d) {
                auto ref = std::make_unique<Node>();
                ref->kind = NodeKind::NameRef;
                ref->text = d->name;
                ref->resolved_decl = d;
                ref->start_loc = tid.start_loc;
                ref->end_loc = tid.end_loc;
                return ref;
            }
        }
    }
    if (!init || (dependent_args && loses_doubtful_argument(*init, mapping, pack_map))) return nullptr;
    SubstitutionResult sub = substitute(*init, mapping, pack_map, *maps.ti);
    if (!sub.ok || !sub.tree) return nullptr;
    if (primary && maps.st && !dependent_args) {
        const Node& name = *use_tid->children[0];
        const Node* const written = name.kind == NodeKind::QualifiedName && name.children.size() >= 2
            ? name.children[name.children.size() - 2].get() : nullptr;
        if (!give_requirements_to_instance(*sub.tree, class_of_head(*use_tid, *primary, *maps.st).instance, written, *maps.st))
            return nullptr;
    }
    if (!dependent_args) see_later_operators(*sub.tree, *init, maps);
    NodePtr replacement = initialiser_outside_class(
        std::move(sub.tree), *use_tid, primary, mapping, pack_map, maps);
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
            substitute(*body_vd->children[0], mapping, pack_map, *maps.ti);
        if (ty_sub.ok && ty_sub.tree) {
            // `C<int>::vt<char>` of the type `V`, a class in `C`: outside of `C` it is `C<int>::V`.
            if (tid.children[0]->kind == NodeKind::QualifiedName)
                ty_sub.tree = outside_class(std::move(ty_sub.tree), *use_tid, primary, DeclKind::Type,
                                            mapping, pack_map, maps);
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
    // [temp.pre]/1, [dcl.init.general]/16.9 — `vt<3>` names a variable
    // of the DECLARED type, whose value is the initializer converted to
    // it: `template<int N> constexpr unsigned char cv = N * 100;` makes
    // `cv<3>` the `unsigned char` 44, never the `int` 300 the bare
    // initializer is. The same rule the static-member read fold keeps
    // (`keep_member_value_type`, which also owns the template-argument
    // and array-bound contexts); a value it cannot type stays as it was.
    if (body_vd->children.size() >= 1 && body_vd->children[0]) {
        NodePtr kept = deep_copy(*replacement);
        NodePtr typed = keep_member_value_type(
            std::move(replacement), body_vd->children[0].get(), mapping,
            pack_map, maps);
        replacement = typed ? std::move(typed) : std::move(kept);
    }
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
constexpr int kMaxSlotRetries = kMaxInlineDepth;
// A variable template that grows (`x<N> = x<N> + 0`) leaves an expression as
// deep as this, which every later pass reads.
constexpr int kMaxVariableInlineDepth = 256;
// The value of a member read outside a template argument is left to the
// instance after so many levels when its chain has no end within
// `kMaxInlineDepth`: an endless `Q<N>::v = Q<N - 1>::v + …` would leave an
// expression as deep as that.
constexpr int kMaxExpressionInlineDepth = 64;

// A slot whose VALUE becomes part of a type, converted to a type of its
// own: an array bound (every dimension, in a declarator, an alias, a
// typedef or a `new[]`), a bit-field width, an `alignas` operand and an
// enumerator's value (the enumeration's underlying type).
bool value_slot_fixes_a_type(const Node& n, std::size_t i) {
    const Node* c = n.children[i].get();
    if (!c) return false;
    switch (n.kind) {
    case NodeKind::ArrayType:
        return i >= 1;
    case NodeKind::BitFieldDecl:
        return i >= 1 && i + 1 == n.children.size()
            && c->kind != NodeKind::NameRef;
    case NodeKind::Enumerator:
        return i >= 1;
    case NodeKind::TokenKw:
        return n.keyword_id == KeywordId::Alignas;
    default:
        return false;
    }
}

// wave-d10 — `n` structurally for `slot_fold_key`: every datum a fold
// of it can read — `append_pick_fingerprint`'s shape, text, integer
// value, keyword, punctuator, modifiers and pin, plus a floating
// literal's exact value (its binary64 bits and a wider format's stamp:
// `X<1.0L>` and `X<1.0000000000000000001L>` are two requests), a
// literal's ud-suffix and the pack flag.
void append_slot_fingerprint(const Node& n, std::string& out) {
    out += std::to_string(static_cast<int>(n.kind));
    out += ':';
    out.append(n.text.data(), n.text.size());
    out += ':';
    out += std::to_string(n.int_value);
    out += ':';
    out += std::to_string(static_cast<int>(n.keyword_id));
    out += ':';
    out += std::to_string(static_cast<int>(n.punct_id));
    out += ':';
    out += std::to_string(static_cast<int>(n.type_modifiers));
    if (n.int_literal_form) out += '#' + std::to_string(static_cast<int>(n.int_literal_form));
    out += ':';
    out += std::to_string(reinterpret_cast<std::uintptr_t>(n.resolved_decl));
    if (n.kind == NodeKind::FloatLit || n.kind == NodeKind::TokenFloatLit) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &n.float_value, sizeof bits);
        out += ':';
        out += std::to_string(bits);
        if (n.float_ext()) {
            out += ':';
            out += std::to_string(n.float_ext_se());
            out += ':';
            out += std::to_string(n.float_ext_sig());
            out += ':';
            out += std::to_string(n.float_ext_sig_hi());
        }
    }
    if (!n.ud_suffix.empty()) {
        out += ":u";
        out.append(n.ud_suffix.data(), n.ud_suffix.size());
    }
    if (n.is_pack) out += 'P';
    ast_helpers::append_function_type_flags(n, out);
    // `decltype((v))` is `const int&` in a `[=]` lambda and `int&` outside.
    if (n.kind == NodeKind::DecltypeExpr && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::ParenExpr)
        out += '@' + std::to_string(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope));
    append_function_qualifiers(n, out);
    out += n.is_dependent ? "d(" : "(";
    for (const auto& c : n.children) {
        if (c) append_slot_fingerprint(*c, out);
        else out += '-';
        out += ',';
    }
    out += ')';
}

// wave-d10 — the `TargetMaps::slot_folds` key of a slot holding `child`,
// or "" when the slot is not one that map files: a member read through
// a template-id (`Q<4>::v`) or a variable template's use (`f<4>`), the
// two shapes a recursive initializer re-requests. The key is the
// request as written (`append_slot_fingerprint`: shape, text, values
// and pins) plus everything else the slot's fold reads: the template-
// argument context `keep_member_value_type` converts by, whether the
// slot preserves objects or is `sizeof`'s operand, the namespace a
// variable template is looked up from, and whether a pick's arguments
// are being evaluated around it.
std::string slot_fold_key(const Node& child, const TargetMaps& maps,
                          const std::string& use_ns, bool preserve_objects,
                          bool size_operand) {
    if (child.kind == NodeKind::QualifiedName) {
        if (child.children.size() < 2) return std::string();
        const Node* head = child.children[child.children.size() - 2].get();
        if (!head || head->kind != NodeKind::TemplateId) return std::string();
    } else if (child.kind == NodeKind::TemplateId) {
        if (child.children.size() < 2
            || (!maps.collected->var_templates.count(template_id_name(child)) && !alias_template_of(child))) {
            return std::string();
        }
    } else {
        return std::string();
    }
    std::string key;
    key += std::to_string(maps.template_arg_nesting > 0);
    key += maps.template_arg_slot ? 's' : '-';
    key += std::to_string(
        reinterpret_cast<std::uintptr_t>(maps.template_arg_param));
    key += maps.template_arg_converted ? 'c' : '-';
    key += maps.alias_target_depth > 0 ? 'a' : '-';
    key += maps.template_arg_depth > 0 ? 't' : '-';
    key += maps.evaluating_pick_args > 0 ? 'e' : '-';
    key += maps.ignore_type_guess ? 'g' : '-';
    key += preserve_objects ? 'p' : '-';
    key += size_operand ? 'z' : '-';
    key += use_ns;
    key += '|';
    append_slot_fingerprint(child, key);
    return key;
}

// A type with nothing in it left to look up or to compute: `List<int, C*>`.
bool names_one_type(const Node& n) {
    if (n.is_dependent) return false;
    switch (n.kind) {
    case NodeKind::BuiltinType: return n.keyword_id != KeywordId::Auto;
    case NodeKind::NameRef:
        return n.resolved_decl && !n.resolved_decl->is_template && n.resolved_decl->ast_node
            && (n.resolved_decl->ast_node->kind == NodeKind::ClassDecl || n.resolved_decl->ast_node->kind == NodeKind::EnumDecl);
    case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::QualifiedType:
        return n.children.size() == 1 && n.children[0] && names_one_type(*n.children[0]);
    case NodeKind::TemplateId:
        return n.children.size() == 2 && n.children[0] && n.children[0]->kind == NodeKind::NameRef && n.children[1]
            && class_template_primary(*n.children[0])
            && std::all_of(n.children[1]->children.begin(), n.children[1]->children.end(),
                           [](const NodePtr& a) { return a && (is_template_arg_literal(*a) || names_one_type(*a)); });
    default: return false;
    }
}

// `If<false, Id<rest>, typename rest::template front<H>>::type::type`, where the folds above stop: the type it names,
// if the text of the templates says which. Each use of `rest` in the next list would copy the path otherwise.
void read_type_path(NodePtr& slot, const TargetMaps& maps) {
    if (!maps.st || slot->kind != NodeKind::QualifiedName || slot->children.size() < 2 || !slot->children[0]
        || slot->children[0]->kind != NodeKind::TemplateId || any_dependent_name_ref(*slot)) return;
    const UndecidedAliasPicksApart apart;
    const long guesses = undecided_alias_pick_count(), waits = class_requests_waited_for();
    NodePtr type = reduce_member_alias_for_key(*slot, *maps.st);
    if (!type || undecided_alias_pick_count() != guesses || class_requests_waited_for() != waits
        || !names_one_type(*type)) return;
    type->start_loc = slot->start_loc;
    type->end_loc = slot->end_loc;
    slot = std::move(type);
}

// `type` is the next step of a chain, `typename F<L<T...>, std::conditional_t<C, typename A::template push<H>, A>>::type`:
// puts the types in it that its arguments name. As written, `A` stands in it twice, and each step would be twice as long
// as the one before. False when it is that long and an argument names no type yet, before there are instances.
bool read_step_of_chain(Node& type, const TargetMaps& maps) {
    // Or `F_t<L<T...>, …>`.
    Node* const id = type.kind == NodeKind::QualifiedName && type.children.size() > 1 ? type.children[0].get()
        : alias_template_of(type) ? &type : nullptr;
    if (!maps.st || !id || id->kind != NodeKind::TemplateId || id->children.size() != 2 || !id->children[1]
        || any_dependent_name_ref(type)) return true;
    bool all = true;
    const UndecidedAliasPicksApart apart;
    for (NodePtr& a : id->children[1]->children) {
        if (!a || is_template_arg_literal(*a) || names_one_type(*a)) continue;
        std::string key;
        instantiate_internal::append_decltype_contexts(*a, key);
        append_pick_fingerprint(*a, key);
        if (const auto hit = maps.step_arguments.find(key); hit != maps.step_arguments.end()) {
            if (hit->second) a = deep_copy(*hit->second);
            else all = false;
            continue;
        }
        Node holder;
        holder.kind = NodeKind::TemplateArgList;
        holder.children.push_back(deep_copy(*a));
        const long untrusted = maps.untrusted_reads, cuts = maps.bound_cuts, cut_picks = maps.cut_picks,
                   guessed = maps.guessed_primary_picks, guesses = undecided_alias_pick_count();
        evaluate_arg_copies(maps, holder, nullptr, maps.cur_inline_depth, [](const std::vector<const Node*>&) { return false; });
        // `L<int>::push<char>`: the pass has no place for it.
        if (holder.children.size() == 1 && holder.children[0] && !names_one_type(*holder.children[0]))
            reduce_inferred_alias_ids(holder.children[0], *maps.st);
        const bool known = holder.children.size() == 1 && holder.children[0] && names_one_type(*holder.children[0])
            && maps.untrusted_reads == untrusted && maps.bound_cuts == cuts && maps.cut_picks == cut_picks
            && maps.guessed_primary_picks == guessed && undecided_alias_pick_count() == guesses;
        // A guess in here is this question's: the step has the argument as written.
        maps.untrusted_reads = untrusted;
        maps.bound_cuts = cuts;
        maps.cut_picks = cut_picks;
        maps.guessed_primary_picks = guessed;
        maps.step_arguments[std::move(key)] = known ? deep_copy(*holder.children[0]) : nullptr;
        if (known) a = std::move(holder.children[0]);
        else all = false;
    }
    int nodes = kMaxNodesOfUndecidedType;
    const InstanceRegistry* const registry = maps.st->instance_registry();
    return all || (registry && registry->root_ast()) || !has_more_nodes_than(type, nodes);
}

// wave-d10 — `folded` (a slot's fold, no cut in it) as one constant of
// the same type, for `TargetMaps::slot_folds`: a literal stays one, a
// constant expression becomes the literal `try_fold_constant` makes of
// it when that literal has the expression's own type, and a cast to a
// builtin type (`keep_member_value_type`'s `(unsigned char)(…)`) keeps
// the cast over its folded operand. Null for anything else: such a
// slot is not filed, and is folded afresh each time as before.
NodePtr slot_constant(const Node& folded, const TargetMaps& maps) {
    if (is_template_arg_literal(folded)) return deep_copy(folded);
    if (!maps.st || !maps.ti) return nullptr;
    const Node* operand = &folded;
    const Node* cast_type = nullptr;
    if (folded.kind == NodeKind::CastExpr && folded.children.size() == 2
        && folded.children[0] && folded.children[1]
        && folded.children[0]->kind == NodeKind::BuiltinType) {
        cast_type = folded.children[0].get();
        operand = folded.children[1].get();
    }
    NodePtr lit = is_template_arg_literal(*operand)
        ? deep_copy(*operand) : try_fold_constant(*operand, *maps.ti);
    if (!lit) return nullptr;
    NodePtr want = infer_type(*operand, *maps.st, nullptr,
                              maps.st->instance_registry());
    NodePtr have = infer_type(*lit, *maps.st, nullptr,
                              maps.st->instance_registry());
    const Node* w = ast_helpers::peel_cv(want.get());
    const Node* h = ast_helpers::peel_cv(have.get());
    std::string ws, hs;
    if (!w || !h || w->kind != NodeKind::BuiltinType
        || !canonical::spell(*w, ws, *maps.ti)
        || !canonical::spell(*h, hs, *maps.ti) || ws != hs) {
        return nullptr;
    }
    if (!cast_type) return lit;
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::CastExpr;
    cast->start_loc = folded.start_loc;
    cast->end_loc = folded.end_loc;
    cast->children.push_back(deep_copy(*cast_type));
    cast->children.push_back(std::move(lit));
    return cast;
}

// A written reference (including an alias) or decltype(auto) initializer
// retains the source expression's object identity. Other initializers copy
// its value, so the existing constant-member fold remains applicable there.
bool preserves_object_type(const Node* type, int depth = 0) {
    if (!type || depth > 8) return false;
    if (type->kind == NodeKind::ReferenceType
        || type->kind == NodeKind::DecltypeExpr) return true;
    if (type->kind == NodeKind::QualifiedType && !type->children.empty())
        return preserves_object_type(type->children[0].get(), depth + 1);
    if (const Node* next = value_category::alias_hop_through_pin(type))
        return preserves_object_type(next, depth + 1);
    return false;
}

// Is `type` an arithmetic or enumeration type?
bool names_scalar(const Node* type) {
    for (int hop = 0; type && hop < 8; ++hop) {
        type = ast_helpers::peel_cv(type);
        if (type->kind == NodeKind::BuiltinType)
            return !type_contains_auto_anchor(*type);
        const Declaration* d = type->resolved_decl;
        if (!d && type->kind == NodeKind::QualifiedName && !type->children.empty() && type->children.back())
            d = type->children.back()->resolved_decl;
        if (d && d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) return true;
        type = value_category::alias_hop_through_pin(type);
    }
    return false;
}

// `int(x)`, `E(x)`: the functional cast to an arithmetic or enumeration type,
// which is `(E)x` ([expr.type.conv]/1).
bool casts_to_scalar(const Node& call) {
    return call.children.size() == 2 && call.children[1] && call.children[1]->kind == NodeKind::ArgList
        && call.children[1]->children.size() == 1 && names_scalar(call.children[0].get());
}

// `f(x)` with one function `f`, whose parameters are such types and take a
// copy of the argument: its value is all they read.
bool takes_scalar_values(const Node& call) {
    if (call.children.size() != 2 || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList) return false;
    const Node* callee = call.children[0].get();
    const Declaration* f = callee->resolved_decl;
    if (!f && callee->kind == NodeKind::QualifiedName && !callee->children.empty() && callee->children.back())
        f = callee->children.back()->resolved_decl;
    if (!f || f->kind != DeclKind::Function || f->is_template || !f->ast_node || !f->owning_scope) return false;
    const auto* overloads = f->owning_scope->find_direct(f->name);
    if (!overloads || overloads->size() != 1) return false;
    for (const auto& c : f->ast_node->children) {
        if (!c || c->kind != NodeKind::ParamList) continue;
        return std::all_of(c->children.begin(), c->children.end(), [](const NodePtr& p) {
            return p && p->kind == NodeKind::ParamDecl && !p->is_pack && !p->children.empty()
                && names_scalar(p->children[0].get()); });
    }
    return false;
}

bool takes_only_values(const Node& call) {
    return casts_to_scalar(call) || takes_scalar_values(call);
}

// Is `type` a class, whose constructors may tell an lvalue from a value? Or a class
// template, whose arguments the initialiser gives, or an alias template (`Ref<int>`),
// which may be one or a reference.
bool names_class(const Node* type) {
    for (int hop = 0; type && hop < 8; ++hop) {
        type = ast_helpers::peel_cv(type);
        if (type->kind == NodeKind::TemplateId && !type->children.empty() && type->children[0])
            type = type->children[0].get();
        const Declaration* d = type->resolved_decl;
        if (!d && type->kind == NodeKind::QualifiedName && !type->children.empty() && type->children.back())
            d = type->children.back()->resolved_decl;
        if (d && d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl) return true;
        if (d && d->is_template && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl) return true;
        type = value_category::alias_hop_through_pin(type);
    }
    return false;
}

// Does the initialisation of a `type` bind a reference to the initialiser, or
// may it: a reference, a class with its constructors, or a type that is known in
// an instance?
bool takes_object(const Node* type) {
    while (type && type->kind == NodeKind::ArrayType && !type->children.empty()) type = type->children[0].get();
    return type && (preserves_object_type(type) || names_class(type) || any_dependent_name_ref(*type));
}

// The type that `template <…> struct C { static constexpr T m = …; };` declares the
// member of `C<…>::m` with; null when it is not found.
const Node* declared_member_type(const Node& e, const TargetMaps& maps) {
    if (e.kind != NodeKind::QualifiedName || e.children.size() < 2 || !e.children.back()) return nullptr;
    const Node* const head = e.children[e.children.size() - 2].get();
    if (!head || head->kind != NodeKind::TemplateId) return nullptr;
    const auto it = maps.collected->class_templates.find(template_id_name(*head));
    const Node* const tdecl = it != maps.collected->class_templates.end()
        ? class_template_for_use(*head, it->second, maps, nullptr) : nullptr;
    const Node* const cd = tdecl ? class_decl_from_template(*tdecl) : nullptr;
    if (!cd) return nullptr;
    for (const auto& body : cd->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (std::size_t k = 0; k < body->children.size(); ++k) {
            const Node* const member = body->children[k] ? constant_static_data_member_decl(*body, k) : nullptr;
            if (member && member->children.size() >= 2 && member->children[1]
                && member->children[1]->text == e.children.back()->text) return member->children[0].get();
        }
    }
    return nullptr;
}

// Can an operator with the operand `e` be a function, which takes the other operand
// by reference: is `e` of a class or an enumeration, or of a type not known yet?
// A constant of `C<…>` has the type that is declared: `Q<N - 1>::v + Q<N - 1>::v` is
// folded in each `Q`, before the one below has an instance.
bool may_have_operators(const Node& e, const TargetMaps& maps) {
    switch (e.kind) {
    case NodeKind::IntegerLit:
    case NodeKind::FloatLit:
    case NodeKind::BoolLit:
    case NodeKind::CharLit:
    case NodeKind::SizeofType:
    case NodeKind::SizeofExpr: return false;
    case NodeKind::CastExpr:
    case NodeKind::NamedCast:
        if (!e.children.empty() && names_scalar(e.children[0].get())) return false;
        break;
    case NodeKind::QualifiedName:
        if (const Node* declared = declared_member_type(e, maps)) {
            for (int hop = 0; hop < 16; ++hop) {
                const Node* const next = value_category::alias_hop_through_pin(ast_helpers::peel_cv(declared));
                if (!next) break;
                declared = next;
            }
            const bool builtin = ast_helpers::peel_cv(declared)->kind == NodeKind::BuiltinType;
            return names_class(declared) || (!builtin && names_scalar(declared));   // an enumeration
        }
        break;
    case NodeKind::UnaryOp:
        if (e.punct_id == PunctuatorId::Star || e.punct_id == PunctuatorId::Amp) break;
        [[fallthrough]];
    case NodeKind::ParenExpr:
    case NodeKind::BinaryOp:
    case NodeKind::TernaryExpr:
        return std::any_of(e.children.begin(), e.children.end(),
                           [&](const NodePtr& c) { return c && may_have_operators(*c, maps); });
    default: break;
    }
    if (!maps.st) return false;
    const NodePtr type = infer_type(e, *maps.st, nullptr, maps.st->instance_registry());
    const Node* t = type.get();
    for (int hop = 0; t && hop < 16; ++hop) {
        t = ast_helpers::peel_cv(t);
        if (t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
        else if (const Node* next = value_category::alias_hop_through_pin(t)) t = next;
        else break;
    }
    if (!t) return maps.template_arg_depth == 0;
    switch (t->kind) {
    case NodeKind::BuiltinType: return type_contains_auto_anchor(*t);
    case NodeKind::PointerType:
    case NodeKind::ArrayType:
    case NodeKind::FunctionType: return false;
    default: return true;
    }
}

// `vt<int>`, `Traits<int>::k`, also in `( )`, `?:` and `,`: may be replaced by a value.
bool may_be_folded(const Node& e) {
    switch (e.kind) {
    case NodeKind::TemplateId:
    case NodeKind::QualifiedName: return true;
    case NodeKind::ParenExpr:
    case NodeKind::TernaryExpr:
    case NodeKind::CommaExpr:
        return std::any_of(e.children.begin(), e.children.end(), [](const NodePtr& c) { return c && may_be_folded(*c); });
    case NodeKind::BinaryOp:
        return e.punct_id == PunctuatorId::Comma && e.children.size() == 2 && may_be_folded(*e.children[1]);
    default: return false;
    }
}

// Is `arg`, `less<int>`, an object as the argument of a template parameter of the type `param`: `S<less<int>>`? `param` is
// null where the template is not known yet, one of several of the name.
bool takes_the_object(const Node* param, const Node& arg) {
    const Node* const type = param && param->kind == NodeKind::ReferenceType ? param->children[0].get() : param;
    if (type && (arg.kind != NodeKind::TemplateId || !nttp_type_is_deduced(*type))) return names_class(type);
    const Node* const tdecl = pinned_var_template_of(arg);
    const Node* const vd = tdecl ? var_decl_from_template(*tdecl) : nullptr;
    return vd && !vd->children.empty() && vd->children[0] && names_class(vd->children[0].get());
}

// How child `i` of `n` is read. A call takes its arguments as they are until its
// function is known, and so does an operator and the initialisation of a class object;
// a reference binds to one. An operand of a built-in operator, a condition and the
// initialiser of a scalar are converted: `f(std::is_same<T, U>())` chooses
// `f(std::true_type)`, `int(std::is_same<T, U>())` is a number. `outer`: the answer for
// `n`, which goes for the operands of `( )`, `?:` and `,` and for the elements of a list.
Reading reading_of(const Node& n, std::size_t i, Reading outer, const TargetMaps& maps) {
    const auto operand_of = [&](std::size_t other) {
        return n.children.size() > other && n.children[i] && n.children[other]
            && may_be_folded(*n.children[i]) && may_have_operators(*n.children[other], maps);
    };
    const Node* const c = n.children[i].get();
    if (!c) return {};
    const bool last = i + 1 == n.children.size();
    const Node* const type = n.children[0].get();
    switch (n.kind) {
    case NodeKind::ParenExpr:
    case NodeKind::ExprStmt:
    case NodeKind::InitList: return outer;
    case NodeKind::ArgList: return {true, outer.arithmetic};
    case NodeKind::CommaExpr: return {outer.object, outer.arithmetic && last};
    case NodeKind::TernaryExpr:
        if (i == 0) return {false, true};
        return {outer.object || operand_of(3 - i), outer.arithmetic};
    case NodeKind::BinaryOp:
        switch (n.punct_id) {
        case PunctuatorId::Comma: return {outer.object, outer.arithmetic && last};
        case PunctuatorId::Plus: case PunctuatorId::Minus: case PunctuatorId::Star: case PunctuatorId::Slash:
        case PunctuatorId::Percent: case PunctuatorId::Amp: case PunctuatorId::Pipe: case PunctuatorId::Caret:
        case PunctuatorId::LeftShift: case PunctuatorId::RightShift: case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr: case PunctuatorId::Equal: case PunctuatorId::NotEqual: case PunctuatorId::Less:
        case PunctuatorId::Greater: case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
            return {operand_of(1 - i), true};
        default: return {operand_of(1 - i), false};
        }
    case NodeKind::UnaryOp:
        return {outer.object || n.punct_id == PunctuatorId::Amp,
                n.punct_id == PunctuatorId::LogicalNot || n.punct_id == PunctuatorId::Plus
                    || n.punct_id == PunctuatorId::Minus || n.punct_id == PunctuatorId::Tilde};
    // `C<int>::p[0]`, `C<int>::p.o`: the list that initializes `p` has no type of its own. Not `adjacent<5>(v).empty()`.
    case NodeKind::SubscriptExpr: return {(i == 0 && may_be_folded(*c)) || operand_of(0), value_slot_fixes_a_type(n, i)};
    case NodeKind::MemberAccess: return {(i == 0 && may_be_folded(*c)) || outer.object, value_slot_fixes_a_type(n, i)};
    case NodeKind::CastExpr:
    case NodeKind::NamedCast: return {type && takes_object(type), i == 1 && type && names_scalar(type)};
    case NodeKind::CallExpr:
        return {outer.object || (i == 1 && c->kind == NodeKind::InitList && takes_object(type)),
                i == 1 && takes_only_values(n)};
    case NodeKind::TemplateNonTypeParam:
    case NodeKind::ParamDecl:
    case NodeKind::VarDecl: {
        if (i != 2) return {n.kind == NodeKind::TemplateNonTypeParam && outer.object, false};
        const Node* held = ast_helpers::peel_cv(type);
        while (held && held->kind == NodeKind::ArrayType && !held->children.empty() && c->kind == NodeKind::InitList)
            held = ast_helpers::peel_cv(held->children[0].get());
        return {n.kind == NodeKind::TemplateNonTypeParam ? outer.object || takes_the_object(ast_helpers::peel_cv(type), *c) : takes_object(type),
                held && names_scalar(held)};
    }
    case NodeKind::NewExpr: return {i == 1 && takes_object(type), value_slot_fixes_a_type(n, i)};
    case NodeKind::ReturnStmt: return maps.returned;
    case NodeKind::CoReturnStmt:
    case NodeKind::CoYieldExpr: return {true, false};   // of functions of the promise
    case NodeKind::Capture: return {i == 1 && n.is_pack, value_slot_fixes_a_type(n, i)};
    case NodeKind::MemInit: return {i == 1, value_slot_fixes_a_type(n, i)};
    case NodeKind::IfStmt:   // The statements in it are `ExprStmt`s.
    case NodeKind::WhileStmt:
    case NodeKind::DoStmt:
    case NodeKind::SwitchStmt: return {outer.object, c->kind != NodeKind::ExprStmt};
    case NodeKind::ForStmt: return {outer.object, i == 1};
    case NodeKind::CaseLabel:
    case NodeKind::NoexceptSpec:
    case NodeKind::ConceptDecl: return {outer.object, true};
    case NodeKind::RequiresClause: return {false, true};
    case NodeKind::StaticAssertDecl: return {false, i == 0};
    case NodeKind::TemplateArgList: {
        // The parameter may be of class type, or `auto`.
        const Node* const param = maps.template_arg_param ? ast_helpers::peel_cv(maps.template_arg_param) : nullptr;
        return {takes_the_object(param, *c), !param || param->kind != NodeKind::BuiltinType || !ast_helpers::is_auto_builtin(*param)};
    }
    // #2863: `sizeof(L<int>::n)` is parsed as a type-id that names, once
    // resolved, the static member: an expression whose TYPE is the answer
    // ([expr.sizeof]/1), which the initializer does not have.
    case NodeKind::SizeofType: return {true, value_slot_fixes_a_type(n, i)};
    case NodeKind::ArrayType:
    case NodeKind::Block: return {false, value_slot_fixes_a_type(n, i)};
    case NodeKind::ClassBody:
    case NodeKind::DeclModifierList:   // `explicit(…)`
        return {n.kind == NodeKind::DeclModifierList && outer.object,
                i > 0 && n.children[i - 1] && n.children[i - 1]->kind == NodeKind::TokenKw
                    && n.children[i - 1]->keyword_id == KeywordId::Explicit && c->kind == NodeKind::ParenExpr};
    default: return {outer.object, value_slot_fixes_a_type(n, i)};
    }
}

// Sets `TargetMaps::returned` for the body of the function or lambda `n`.
struct ReturnScope {
    const TargetMaps& maps;
    Reading saved = maps.returned;
    ReturnScope(const Node& n, const TargetMaps& m) : maps(m) {
        const auto of_type = [](const Node* type) { return Reading{takes_object(type), type && names_scalar(type)}; };
        if (n.kind == NodeKind::FuncDef) {
            maps.returned = n.children.empty() ? Reading{} : of_type(n.children[0].get());
        } else if (n.kind == NodeKind::LambdaExpr) {
            maps.returned = {};
            for (std::size_t i = 2; i + 1 < n.children.size(); ++i)
                if (n.children[i] && n.children[i]->kind != NodeKind::RequiresClause)
                    maps.returned = of_type(n.children[i].get());
        } else if (n.kind == NodeKind::CtorDef || n.kind == NodeKind::DtorDef || n.kind == NodeKind::ClassBody) {
            maps.returned = {};
        }
    }
    ~ReturnScope() { maps.returned = saved; }
};

// May `C<…>() @ x` call an operator function that is declared outside a class for the class
// template `name`, or for every type?
bool operator_is_declared_for(const Node& operation, std::string_view name, const TargetMaps& maps) {
    if (!maps.st) return false;
    if (!maps.operators_of) {
        maps.operators_of = std::make_shared<std::unordered_map<std::string_view, std::unordered_set<std::string_view>>>();
        for (const auto& d : maps.st->all_decls()) {
            if (!d || d->kind != DeclKind::Function || d->name.substr(0, 8) != "operator" || !d->ast_node
                || (d->owning_scope && d->owning_scope->kind == ScopeKind::Class)) continue;
            const Node* const tdecl = d->template_decl_node ? d->template_decl_node
                : d->ast_node->kind == NodeKind::TemplateDecl ? d->ast_node.get() : nullptr;
            const Node* const fn = tdecl ? template_wrapped_decl(*tdecl) : d->ast_node;
            const auto is_parameter = [&](const Node& t) {   // The template's own `T`.
                const Node* const params = tdecl && !tdecl->children.empty() ? tdecl->children[0].get() : nullptr;
                return params && params->kind == NodeKind::TemplateParamList
                    && std::any_of(params->children.begin(), params->children.end(), [&](const NodePtr& p) {
                           return p && ast_helpers::template_param_name(*p) == t.text; });
            };
            if (!fn) continue;
            for (const auto& list : fn->children) {
                if (!list || list->kind != NodeKind::ParamList) continue;
                bool any = false, other = false;
                for (const auto& param : list->children) {
                    const Node* t = param && !param->children.empty() ? param->children[0].get() : nullptr;
                    while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
                           && !t->children.empty()) t = t->children[0].get();
                    if (t && t->kind == NodeKind::QualifiedName && !t->children.empty()) t = t->children.back().get();
                    if (t && t->kind == NodeKind::TemplateId) (*maps.operators_of)[d->name].insert(template_id_name(*t));
                    if (t && (t->kind == NodeKind::TemplateId || t->kind == NodeKind::NameRef))
                        (t->kind == NodeKind::NameRef && is_parameter(*t) ? any : other) = true;
                }
                if (any && !other) (*maps.operators_of)[d->name].insert(std::string_view());   // `operator+(T, int)`
            }
        }
    }
    const auto it = maps.operators_of->find("operator" + std::string(punct_spelling(operation.punct_id)));
    return it != maps.operators_of->end() && (it->second.count(name) || it->second.count(std::string_view()));
}

void rewrite(Node& n, const TargetMaps& maps, int inline_depth = 0,
              const std::string& ns_prefix = std::string(),
              Reading outer) {
    // decltype observes the declared type/category, not an initializer
    // substituted for the named object (#2357).
    if (n.kind == NodeKind::DecltypeExpr) return;
    const RequirementParameters requirement(n);
    struct ArgDepthScope {
        const TargetMaps& m;
        int saved;
        ~ArgDepthScope() { m.template_arg_depth = saved; }
    } arg_depth_scope{maps, maps.template_arg_depth};
    if (n.kind == NodeKind::TemplateArgList) {
        ++maps.template_arg_depth;
    } else if (n.kind == NodeKind::Block || n.kind == NodeKind::LambdaExpr
               || n.kind == NodeKind::ClassBody
               || n.kind == NodeKind::FuncDef) {
        maps.template_arg_depth = 0;
    }
    std::string child_prefix = ns_prefix;
    if (n.kind == NodeKind::NamespaceDecl && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !n.children[0]->text.empty()) {
        child_prefix += std::string(n.children[0]->text) + "::";
    }
    // The template-argument context of the folds below (see
    // `keep_member_value_type`), restored for the caller on return.
    struct ArgContextScope {
        const TargetMaps& m;
        int depth = m.template_arg_nesting;
        bool slot = m.template_arg_slot;
        const Node* param = m.template_arg_param;
        bool converted = m.template_arg_converted;
        ~ArgContextScope() {
            m.template_arg_nesting = depth;
            m.template_arg_slot = slot;
            m.template_arg_param = param;
            m.template_arg_converted = converted;
        }
    } arg_context{maps};
    int arg_nesting = arg_context.depth;
    if (n.kind == NodeKind::Block || n.kind == NodeKind::LambdaExpr
        || n.kind == NodeKind::ClassBody || n.kind == NodeKind::FuncDef) {
        arg_nesting = 0;
    }
    const struct DecltypeOperand {
        bool& flag;
        bool saved;
        ~DecltypeOperand() { flag = saved; }
    } decltype_operand{maps.decltype_operand, maps.decltype_operand};
    if (n.kind == NodeKind::DecltypeExpr) maps.decltype_operand = true;
    if (n.kind == NodeKind::TemplateArgList || n.kind == NodeKind::Block)
        maps.decltype_operand = false;
    const Node* arg_params = nullptr;
    if (n.kind == NodeKind::TemplateArgList) {
        if (maps.next_arg_list == &n) arg_params = maps.next_arg_params;
        maps.next_arg_list = nullptr;
        maps.next_arg_params = nullptr;
    }
    // `__make_integer_seq<S, T, N>` has no declaration: `N` is a `T`.
    const bool integer_seq = std::exchange(maps.next_arg_list_is_integer_seq, false) && n.children.size() == 3;
    const Node* const operator_around = maps.operator_of_slot;
    maps.operator_of_slot = nullptr;
    const Node* nttp_default = n.kind == NodeKind::TemplateNonTypeParam
        ? ast_helpers::template_param_default(n) : nullptr;
    // #2201: taking an address or binding a reference needs the object,
    // not its folded initializer. Calls also retain argument categories
    // until overload resolution determines each parameter's binding.
    // `P(Id<char>::v)` with an enumeration `P` is a cast and wants the value;
    // so does `f(Id<char>::v)` with `f(int)`.
    const ReturnScope returns(n, maps);
    const bool values_only = maps.read_for_value == &n;
    maps.read_for_value = nullptr;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        // Each argument of a list is a template-argument slot, and so
        // is a non-type parameter's default: it is an argument of every
        // use that omits it.
        maps.template_arg_nesting = arg_nesting;
        maps.template_arg_slot = false;
        maps.template_arg_param = nullptr;
        maps.template_arg_converted = false;
        if (n.kind == NodeKind::TemplateArgList
            || (nttp_default && n.children[i].get() == nttp_default)) {
            ++maps.template_arg_nesting;
            maps.template_arg_slot = true;
            if (nttp_default) maps.template_arg_param = n.children[0].get();
            else if (integer_seq && i == 2) maps.template_arg_param = n.children[1].get();
            else template_arg_binds(arg_params, i, &maps.template_arg_param);
        } else if (value_slot_fixes_a_type(n, i)) {
            ++maps.template_arg_nesting;
            maps.template_arg_slot = true;
            maps.template_arg_converted = true;
        }
        Reading reading = reading_of(n, i, outer, maps);
        if (values_only) reading.object = false;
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
                    // `maps.collected->type_aliases` registered THIS slot as the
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
            // `using S = Mul<D<1>, D<3>>;` with `using Mul = D<A::l + B::l>;` is `D<4>` from here on: each
            // reader of `S` would have to look behind `Mul` for a value otherwise.
            if (maps.st && n.children[i]) {
                if (NodePtr shown = type_over_constants(*n.children[i], *maps.st)) {
                    maps.retired.push_back(std::move(n.children[i]));
                    n.children[i] = std::move(shown);
                }
            }
            // The target node itself stays (see above), but what it
            // CONTAINS is an ordinary type position: a template
            // argument in it is folded exactly as it would be in a
            // variable's declared type. Without this descent
            // `using G = cond<i4<int>::value, int, long>::type;` kept
            // the member-constant argument unfolded and filed
            // `cond<i4<int>::value, …>` under that spelling, while the
            // same type written as a variable's type folded to
            // `cond<true, …>`. A DEPENDENT target (an alias inside a
            // template, an alias template) is left to the use that
            // supplies its arguments, as before: folding the pattern
            // reads a dependent member through whatever its names
            // resolve to before substitution (`K<O<U>::template
            // tr<T>::value>` picked a namespace-scope `tr`, and a
            // `long` `Bl<T, T>::value` became an `int` argument of a
            // `template<auto V>`).
            if (n.children[i] && !any_dependent_name_ref(*n.children[i])) {
                ++maps.alias_target_depth;
                rewrite(*n.children[i], maps, inline_depth, child_prefix);
                --maps.alias_target_depth;
            }
            continue;
        }
        // `o.vt<2>` names a member of the class of `o`, never a `vt` found
        // from here; the resolver spells it `::O::vt<2>` once the type of
        // `o` is known (#3128).
        if (n.kind == NodeKind::MemberAccess && i == 1 && n.children[i]
            && n.children[i]->kind == NodeKind::TemplateId) {
            rewrite(*n.children[i], maps, inline_depth, child_prefix);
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
        // The same for a QUALIFIED declarator — an out-of-line static
        // data member definition or an explicit specialisation of one
        // (`template <> const int C<char>::n = 4;`): `C<char>::n` there
        // DECLARES the member, it does not read it. Folding it to the
        // member's value left `(VarDecl … (IntegerLit 1) (IntegerLit 4))`
        // and the specialisation could never be matched to `C<char>`.
        if (n.kind == NodeKind::VarDecl && i == 1
            && n.children[i]
            && n.children[i]->kind == NodeKind::QualifiedName) {
            continue;
        }
        // And for a using-declaration: `using Id<long>::type;` declares `type`,
        // and the type `long` in its place would not say so.
        if (n.kind == NodeKind::UsingDecl && n.children[i]
            && n.children[i]->kind == NodeKind::QualifiedName) {
            rewrite(*n.children[i], maps, inline_depth, child_prefix);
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
        std::vector<Node*> pinned;
        NodePtr written;   // the slot at `kMaxExpressionInlineDepth`
        NodePtr type_as_written;   // the name of a type, when a fold replaces it
        int retries = 0;
        // wave-d10 — a request this pass already folded in the same
        // context (`TargetMaps::slot_folds`): its constant, or, when its
        // fold was cut at this depth or above, the slot as written.
        std::string slot_key;
        const bool named_for_type = maps.decltype_operand && n.children[i]
            && pinned_var_template_of(*n.children[i]);
        if (n.children[i] && !named_for_type
            && !use_needs_object(n, *n.children[i], maps, reading)) {
            slot_key = slot_fold_key(
                *n.children[i], maps, child_prefix, reading.object,
                i == 0 && (n.kind == NodeKind::SizeofType
                           || n.kind == NodeKind::SizeofExpr));
        }
        const Node* const operation = n.kind == NodeKind::UnaryOp
                || (n.kind == NodeKind::BinaryOp && n.punct_id != PunctuatorId::Comma) ? &n
            : n.kind == NodeKind::ParenExpr || n.kind == NodeKind::BinaryOp || n.kind == NodeKind::CommaExpr
                || (n.kind == NodeKind::TernaryExpr && i > 0) ? operator_around : nullptr;
        if (!slot_key.empty() && reading.arithmetic)
            slot_key += operation ? "=" + std::string(punct_spelling(operation->punct_id)) : "=v";
        if (!slot_key.empty()) {
            auto hit = maps.slot_folds.find(slot_key);
            if (hit != maps.slot_folds.end()) {
                if (!hit->second.cut) {
                    NodePtr v = deep_copy(*hit->second.value);
                    v->start_loc = n.children[i]->start_loc;
                    v->end_loc = n.children[i]->end_loc;
                    n.children[i] = std::move(v);
                    continue;
                }
                if (inline_depth >= hit->second.depth) {
                    ++maps.bound_cuts;
                    changed = false;
                }
            }
        }
        const long slot_cuts = maps.bound_cuts;
        const std::size_t slot_copy_cuts = maps.member_copy_fold_cut.size();
        const long slot_untrusted = maps.untrusted_reads;
        const long slot_cut_picks = maps.cut_picks;
        const long slot_guesses = maps.guessed_primary_picks;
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
            if (inline_depth >= kMaxInlineDepth) {
                ++maps.bound_cuts;   // #2058 G2 — a fold cut by the bound
                break;
            }
            maps.cur_inline_depth = inline_depth;   // #2058 F2
            if (inline_depth == kMaxExpressionInlineDepth && !written
                && maps.template_arg_depth == 0 && maps.template_arg_nesting == 0
                && child->kind == NodeKind::QualifiedName) {
                written = deep_copy(*child);
            }
            // A member template named through a class is read as the
            // member of that class, never as a namesake. With one meaning it
            // is read before the class has an instance, and so is a member
            // the path itself tells (#3262).
            const HeadPin pin = maps.st && names_member_template_head(*child, true)
                ? pin_member_template_heads(*child, maps, &pinned, true) : HeadPin::Done;
            if (pin != HeadPin::Done) {
                // No class yet, but the alias template it declares is known.
                if (NodePtr named = expand_member_alias_template(*child, *maps.st)) {
                    n.children[i] = std::move(named);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
                if (pin == HeadPin::Guess && !path_tells_member_template(*child, maps)) break;
            }
            // 1) Variable-template inline expansion (with
            // specialisation dispatch — see the helper).
            if (named_for_type) break;
            if (child->kind == NodeKind::TemplateId
                && child->children.size() >= 2) {
                if (inline_depth >= kMaxVariableInlineDepth) {
                    ++maps.bound_cuts;
                } else if (auto inlined =
                        try_inline_var_template(*child, maps, child_prefix,
                                                use_needs_object(n, *child, maps, reading))) {
                    n.children[i] = n.kind == NodeKind::CallExpr && i == 0 ? object_as_callee(std::move(inlined))
                                                                           : std::move(inlined);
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
            // The `v` of a call `v<int>(1)` that nobody has pinned is a set of functions, and no alias `n::v`.
            const bool functions = n.kind == NodeKind::CallExpr && i == 0 && child->kind == NodeKind::TemplateId
                && !child->children.empty() && child->children[0] && child->children[0]->kind == NodeKind::NameRef
                && !child->children[0]->resolved_decl;
            if (child->kind == NodeKind::TemplateId
                && child->children.size() >= 2 && !functions) {
                if (auto inlined = try_inline_alias_template(*child, maps)) {
                    if (maps.ti) semantics::fold_array_bounds(*inlined, *maps.ti);
                    if (!slot_inlined) type_as_written = std::move(n.children[i]);
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
            // 2) `Cls<args>::value` inlining for bool_constant-shaped
            // class templates, plus alias-peeling for `using
            // name = …<…>;`-headed accesses.
            if (!reading.object && child->kind == NodeKind::QualifiedName) {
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
            // #2876 — the OPERAND of `sizeof` / `alignof` takes any
            // member alias (`sizeof(typename types<S>::U)`): the type
            // is consumed there for its size alone. Without it a static
            // member's initialiser inlined into a template argument at
            // instantiation (`bb<nar<int, true>::value>`, `nar<S, true>`
            // a partial specialisation) could not fold, so the argument
            // kept its name and selected bb's primary.
            if (child->kind == NodeKind::QualifiedName) {
                const bool size_operand =
                    i == 0 && (n.kind == NodeKind::SizeofType
                               || n.kind == NodeKind::SizeofExpr);
                if (auto inlined =
                        try_inline_type_alias(*child, maps, size_operand)) {
                    if (maps.ti) semantics::fold_array_bounds(*inlined, *maps.ti);
                    if (!slot_inlined) type_as_written = std::move(n.children[i]);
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
            if (!reading.object && child->kind == NodeKind::QualifiedName) {
                if (auto inlined = try_inline_class_member(*child, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
            // 3) `Cls<args>()` value-init temp on a value-alias class —
            // collapses to the same `value` expression as path (2).
            if (child->kind == NodeKind::CallExpr && reading.arithmetic) {
                if (auto inlined =
                        try_inline_value_alias_default_ctor(*child, operation, maps)) {
                    n.children[i] = std::move(inlined);
                    changed = true;
                    slot_inlined = true;
                    continue;
                }
            }
        }
        // #2058 (round 3, G2) — the slot's fold was still progressing
        // when the per-slot retry cap stopped it: a cut like the depth
        // bound's (`TargetMaps::Settled::Cut`).
        if (changed) ++maps.bound_cuts;
        if (!slot_inlined && !pinned.empty() && n.children[i]) unpin_heads(*n.children[i], pinned);
        if (n.kind == NodeKind::TemplateId && i == 1 && n.children[i]
            && n.children[i]->kind == NodeKind::TemplateArgList) {
            maps.next_arg_list = n.children[i].get();
            maps.next_arg_params = template_param_list_of(n);
            maps.next_arg_list_is_integer_seq = template_id_name(n) == "__make_integer_seq";
        }
        if (n.children[i]) {
            if (n.kind == NodeKind::CallExpr && i == 1
                && (casts_to_scalar(n) || (maps.template_arg_depth > 0 && takes_scalar_values(n))))
                maps.read_for_value = n.children[i].get();
            maps.operator_of_slot = operation;
            rewrite(*n.children[i], maps,
                    slot_inlined ? inline_depth + 1 : inline_depth,
                    child_prefix, reading);
        }
        if (slot_inlined && written && maps.bound_cuts != slot_cuts)
            n.children[i] = std::move(written);
        if (slot_inlined && n.children[i]) read_type_path(n.children[i], maps);
        // `using type = typename If<rest::template has<H>(), Id<rest>, typename rest::template front<H>>::type::type;`: the
        // call has no value here, and each list would have three copies of the one after it.
        bool stays_as_written = false;
        if (int nodes = kMaxNodesOfUndecidedType; type_as_written && maps.st && n.children[i]
            && has_more_nodes_than(*n.children[i], nodes) && !names_one_type(*n.children[i])) {
            n.children[i] = std::move(type_as_written);
            stays_as_written = true;
        }
        // `const Ref<G>` with `using Ref = T&;` is `G&` ([dcl.ref]/1, #3250).
        if (Node* const q = n.children[i].get(); q && q->kind == NodeKind::QualifiedType && q->children.size() == 1
            && q->children[0] && q->children[0]->kind == NodeKind::ReferenceType) {
            NodePtr reference = std::move(q->children[0]);
            n.children[i] = std::move(reference);
        }
        if (slot_inlined && !slot_key.empty() && n.children[i]) {
            if (maps.bound_cuts != slot_cuts
                || maps.member_copy_fold_cut.size() != slot_copy_cuts) {
                auto& f = maps.slot_folds[slot_key];
                if (!f.cut || inline_depth < f.depth) {
                    f.cut = true;
                    f.depth = inline_depth;
                    f.value.reset();
                }
            } else if (stays_as_written
                       || (maps.untrusted_reads == slot_untrusted
                           && maps.cut_picks == slot_cut_picks
                           && maps.guessed_primary_picks == slot_guesses)) {
                NodePtr c = stays_as_written ? nullptr : slot_constant(*n.children[i], maps);
                if (!c && (stays_as_written || names_one_type(*n.children[i]))) c = deep_copy(*n.children[i]);
                if (c) {
                    auto& f = maps.slot_folds[slot_key];
                    f.cut = false;
                    f.depth = 0;
                    f.value = std::move(c);
                }
            }
        }
    }
}

// The maps of a fold over `decl_sources`: the tree being rewritten itself
// (`fold_variable_templates`), or declarations outside it (#371).
std::shared_ptr<const CollectedMaps> collect_maps_from(
        const std::vector<const Node*>& decl_sources, SymbolTable* st,
        bool kept = false) {
    auto maps = std::make_shared<CollectedMaps>();
    maps->st = st;
    maps->kept = kept;
    // Aliases first — the class-template classifier peels `: true_type`
    // bases through them.
    TemplatesSeen seen;
    for (const Node* src : decl_sources) {
        if (src) collect_type_aliases(*src, *maps, seen, {&seen.prefixes.front()});
    }
    for (const TemplatesSeen::One& t : seen.all) {
        if (!t.in_decltype) collect_template(*t.decl, *maps, t.in_class_body, *t.ns_prefix);
    }
    // Fixpoint pass for transitive value-alias classes:
    // `A : B<…>; B : bool_constant<…>;` needs `A` registered too so
    // `A<X>::value` synthesises `<B<X>>::value` and the next fold
    // pass collapses through B. Bounded by depth of inheritance.
    std::vector<const Node*> templates;
    for (const TemplatesSeen::One& t : seen.all) {
        if (class_decl_from_template(*t.decl)) templates.push_back(t.decl);
    }
    for (int pass = 0; pass < 8; ++pass) {
        bool changed = false;
        collect_indirect_value_aliases(templates, *maps, changed);
        if (!changed) break;
    }
    return maps;
}

// CPPLET_DBG_FOLD_MAPS=stats: print what each window kept.
bool fold_maps_stats() {
    static const bool on = [] {
        const char* v = std::getenv("CPPLET_DBG_FOLD_MAPS");
        return v && std::string_view(v) == "stats";
    }();
    return on;
}

template <typename Map>
bool same_entries(const Map& a, const Map& b) {
    if (a.size() != b.size()) return false;
    for (const auto& e : a) {
        auto it = b.find(e.first);
        if (it == b.end() || !(it->second == e.second)) return false;
    }
    return true;
}
template <typename Set>
bool same_members(const Set& a, const Set& b) {
    if (a.size() != b.size()) return false;
    for (const auto& e : a) {
        if (b.find(e) == b.end()) return false;
    }
    return true;
}

// The first member in which two collections of one root differ; null when
// they are the same.
const char* first_difference(const CollectedMaps& a, const CollectedMaps& b) {
    if (!same_entries(a.var_templates, b.var_templates))
        return "var_templates";
    if (!same_entries(a.var_template_quals, b.var_template_quals))
        return "var_template_quals";
    if (!same_entries(a.var_templates_all, b.var_templates_all))
        return "var_templates_all";
    if (!same_entries(a.value_alias_classes, b.value_alias_classes))
        return "value_alias_classes";
    if (!same_entries(a.type_alias_classes, b.type_alias_classes))
        return "type_alias_classes";
    if (!same_entries(a.alias_templates, b.alias_templates))
        return "alias_templates";
    if (!same_members(a.class_member_alias_templates,
                      b.class_member_alias_templates))
        return "class_member_alias_templates";
    if (!same_entries(a.type_aliases, b.type_aliases)) return "type_aliases";
    if (!same_members(a.type_aliases_shared, b.type_aliases_shared))
        return "type_aliases_shared";
    if (!same_entries(a.class_templates, b.class_templates))
        return "class_templates";
    if (!same_entries(a.class_templates_all, b.class_templates_all))
        return "class_templates_all";
    if (!same_entries(a.alias_templates_all, b.alias_templates_all))
        return "alias_templates_all";
    if (!same_members(a.value_alias_set, b.value_alias_set))
        return "value_alias_set";
    if (!same_members(a.type_alias_set, b.type_alias_set))
        return "type_alias_set";
    if (!same_members(a.class_member_alias_set, b.class_member_alias_set))
        return "class_member_alias_set";
    if (!same_entries(a.member_definitions, b.member_definitions))
        return "member_definitions";
    if (!same_entries(a.member_specializations, b.member_specializations))
        return "member_specializations";
    if (!same_entries(a.spread_member_specializations,
                      b.spread_member_specializations))
        return "spread_member_specializations";
    return nullptr;
}
}  // namespace

// The collected maps of one root while a `FoldMapWindow` is open.
class FoldMapCache {
public:
    int open_windows = 0;
    std::uint64_t window = 0;   // the open one, counted over the process
    const Node* root = nullptr;
    std::uint64_t epoch = 0;   // `named_node_epoch()` at the collection
    std::shared_ptr<const CollectedMaps> maps;
    long uses = 0;
    long collections = 0;

    void drop() {
        root = nullptr;
        maps.reset();
    }
};

namespace {
// The maps of the TU root: the kept ones while a window is open and they
// are still valid, a fresh collection otherwise.
std::shared_ptr<const CollectedMaps> root_maps(const Node& tu_root,
                                               SymbolTable& st) {
    FoldMapCache* cache = st.fold_map_cache().get();
    if (!cache || cache->open_windows == 0) {
        return collect_maps_from({&tu_root}, &st);
    }
    ++cache->uses;
    if (!cache->maps || cache->root != &tu_root
        || cache->epoch != named_node_epoch()) {
        cache->drop();
        ++cache->collections;
        cache->maps = collect_maps_from({&tu_root}, &st, /*kept=*/true);
        cache->root = &tu_root;
        cache->epoch = named_node_epoch();
    } else if (fold_maps_checked()) {
        const std::shared_ptr<const CollectedMaps> fresh =
            collect_maps_from({&tu_root}, &st);
        if (const char* member = first_difference(*cache->maps, *fresh)) {
            std::fprintf(stderr,
                         "cpplet: CPPLET_DBG_FOLD_MAPS: the kept fold maps are "
                         "stale: `%s` differs from a fresh collection\n",
                         member);
            std::abort();
        }
    }
    return cache->maps;
}
}  // namespace

void open_fold_map_window(SymbolTable& st) {
    std::shared_ptr<FoldMapCache>& cache = st.fold_map_cache();
    if (!cache) cache = std::make_shared<FoldMapCache>();
    if (cache->open_windows++ == 0) {
        static std::uint64_t windows = 0;
        cache->window = ++windows;
        cache->drop();
        cache->uses = 0;
        cache->collections = 0;
    }
}

DeclarationsState declarations_state(SymbolTable& st) {
    const FoldMapCache* const cache = st.fold_map_cache().get();
    if (!cache || cache->open_windows == 0) return {};
    return {cache->window, named_node_epoch()};
}

bool fold_maps_checked() {
    static const bool on = std::getenv("CPPLET_DBG_FOLD_MAPS") != nullptr;
    return on;
}

void close_fold_map_window(SymbolTable& st, const char* pass) {
    FoldMapCache& cache = *st.fold_map_cache();
    if (--cache.open_windows != 0) return;
    if (cache.uses != 0 && fold_maps_stats()) {
        std::fprintf(stderr, "[fold-maps] %s: uses=%ld collections=%ld\n",
                     pass, cache.uses, cache.collections);
    }
    cache.drop();
}

// Files each explicit specialisation of a static data member or a member
// function with the member it specialises (`Declaration::member_specializations`):
// the constant evaluator reads a member through its pin and has no other list.
static void file_member_specializations(const Node& root, const TargetMaps& maps) {
    std::vector<std::pair<const Node*, const Node*>> all;   // the declaration, its name
    for (const auto& [name, defs] : maps.collected->spread_member_specializations)
        for (const Node* vd : defs) all.emplace_back(vd, vd->children[1].get());
    for (const auto& [key, defs] : maps.collected->member_specializations)
        for (const Node* vd : defs) all.emplace_back(vd, vd->children[1].get());
    std::vector<semantics::MemberSpecialization> written;
    semantics::collect_member_specializations(root, written);
    for (const auto& ms : written) {
        if (!ms.def || (ms.def->kind != NodeKind::FuncDef && ms.def->kind != NodeKind::FuncDecl)) continue;
        for (const auto& c : ms.def->children)
            if (c && c->kind == NodeKind::QualifiedName && !c->children.empty()
                && c->children[0].get() == ms.qualifier) all.emplace_back(ms.def, c.get());
    }
    if (all.empty()) return;
    for (const auto& d : maps.st->all_decls()) {
        if (d) d->member_specializations.clear();
    }
    for (const auto& [def, name] : all) {
        std::vector<PathStep> path;
        if (!path_steps(*name, path) || path.size() < 2) continue;
        const Declaration* cls =
            classes_of_path(path, true, maps)[path.size() - 2];
        const Scope* body = cls ? class_scope_of(*cls) : nullptr;
        const auto* found = body ? body->find_direct(path.back().name) : nullptr;
        if (!found) continue;
        const DeclKind kind = def->kind == NodeKind::VarDecl ? DeclKind::Variable : DeclKind::Function;
        for (Declaration* d : *found) {
            if (d && d->kind == kind) d->member_specializations.emplace_back(def);
        }
    }
}

namespace {

// The path of `expr`, a static data member, from the template-ids in it: an
// alias on the way is written out, a plain class that does not declare the
// next name is its one base. `through_alias`: one was.
bool path_through_aliases(const Node& expr, std::vector<PathStep>& path,
                          bool& through_alias) {
    if (!path_steps(expr, path)) return false;
    for (int hop = 0; hop < 32; ++hop) {
        std::size_t at = path.size();
        const Node* target = nullptr;
        for (std::size_t k = path.size() - 1; k-- > 0 && !target; ) {
            const PathStep& s = path[k];
            const Declaration* d = s.tid || !s.node ? nullptr : s.node->resolved_decl;
            // The step after a namespace has no pin of its own.
            const Declaration* ns = !d && !s.tid && k > 0 && path[k - 1].node
                ? path[k - 1].node->resolved_decl : nullptr;
            if (ns && ns->kind == DeclKind::Namespace && ns->introduced_scope) {
                const auto* found = ns->introduced_scope->find_direct(s.name);
                d = found && !found->empty() ? found->front() : nullptr;
            }
            if (!d || !d->ast_node) continue;
            at = k;
            target = ast_helpers::alias_target_of(*d->ast_node);
            if (target) {
                through_alias = true;
            } else if (d->ast_node->kind == NodeKind::ClassDecl
                       && !class_body_declares(*d->ast_node, path[k + 1].name)) {
                for (const auto& c : d->ast_node->children) {
                    if (!c || c->kind != NodeKind::BaseSpec) continue;
                    if (target || c->children.empty()) return false;
                    target = c->children[0].get();
                }
            }
        }
        if (!target) return true;
        std::vector<PathStep> steps;
        if (!path_steps(*target, steps)) return false;
        path.erase(path.begin(),
                   path.begin() + static_cast<std::ptrdiff_t>(at + 1));
        path.insert(path.begin(), steps.begin(), steps.end());
    }
    return false;
}

// The template-id of the `k`-th step from the end of `path`, a member of the
// classes `around` (the innermost first), with the arguments it leaves to
// defaults written out: `O<int>::M<char>` as `M<char, int>` for
// `template <class U, class W = T> struct M;`. As written when a class around
// has no arguments in the path.
NodePtr step_with_defaults_of_path(const std::vector<PathStep>& path, std::size_t k,
                                   const Node& tdecl,
                                   const std::vector<const Declaration*>& around,
                                   const target::TargetInfo& ti) {
    const Node& written = *path[path.size() - 1 - k].tid;
    NodePtr full = deep_copy(written);
    if (tdecl.children.empty() || !tdecl.children[0]
        || tdecl.children[0]->kind != NodeKind::TemplateParamList) return full;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::vector<NodePtr> owned;
    for (std::size_t c = k; c < around.size(); ++c) {
        if (!around[c]->template_decl_node) continue;
        if (c + 1 >= path.size()) return full;
        const Node* tid = path[path.size() - 2 - c].tid;
        if (!tid || !build_mapping(*around[c]->template_decl_node, *tid, mapping, ti,
                                   &packs, &owned)) return full;
    }
    const auto& params = tdecl.children[0]->children;
    auto& args = full->children[1]->children;
    std::vector<NodePtr> filled;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node* name = params[i] ? ast_helpers::template_param_name_node(*params[i]) : nullptr;
        if (!name || params[i]->is_pack) return full;
        if (i >= args.size()) {
            const Node* def = ast_helpers::template_param_default(*params[i]);
            if (!def) return full;
            SubstitutionResult r = substitute(*def, mapping, packs, ti);
            if (!r.ok || !r.tree) return full;
            filled.push_back(std::move(r.tree));
        }
        mapping[name->text] = i < args.size() ? args[i].get() : filled.back().get();
    }
    for (NodePtr& f : filled) args.push_back(std::move(f));
    return full;
}

// An explicit specialisation of a variable template ([temp.expl.spec]/1) and an
// explicit instantiation definition ([temp.explicit]/10) define the variable
// whether or not the program names it: its constructor and its destructor run.
void declare_defined_specializations(const Node& container, const TargetMaps& maps,
                                     const std::string& ns) {
    const Node* before = nullptr;
    const Node* before_that = nullptr;
    // The objects go into the tree later (`drain_var_template_objects`).
    for (const auto& c : container.children) {
        if (!c) continue;
        const Node* const previous = before;
        const Node* const second = before_that;
        before_that = before;
        before = c.get();
        if (c->kind == NodeKind::NamespaceDecl) {
            std::string inner = ns;
            if (!c->children.empty() && c->children[0] && c->children[0]->kind == NodeKind::NameRef)
                inner += std::string(c->children[0]->text) + "::";
            for (const auto& body : c->children)
                if (body && body->kind == NodeKind::NamespaceBody)
                    declare_defined_specializations(*body, maps, inner);
            continue;
        }
        const bool specialised = is_explicit_specialization(c.get());
        const bool instantiated = !specialised && previous && previous->kind == NodeKind::TokenKw
            && previous->keyword_id == KeywordId::Template
            && !(second && second->kind == NodeKind::TokenKw
                 && second->keyword_id == KeywordId::Extern);
        if (!specialised && !instantiated) continue;
        const Node* const vd = var_decl_from_spec_node(*c);
        if (!vd || vd->children.size() < 2 || !vd->children[0] || !vd->children[1]
            || vd->children[1]->kind != NodeKind::TemplateId) continue;
        const Node* const primary_tdecl =
            pick_var_template(*vd->children[1], template_id_name(*vd->children[1]), maps, ns);
        const Declaration* const primary =
            primary_tdecl ? maps.st->primary_for_template_decl(primary_tdecl) : nullptr;
        if (!primary || !primary->owning_scope) continue;
        // Of a static member, `template <> L S::m<int>;` is a declaration
        // ([temp.expl.spec]/14). An instance has its own members.
        if (primary->owning_scope->kind == ScopeKind::Class
            && ((specialised && !var_decl_init(*vd)) || is_member_of_class_pattern(*primary)))
            continue;
        const Node* const primary_vd = var_decl_from_template(*primary_tdecl);
        const Node* const primary_init = primary_vd ? var_decl_init(*primary_vd) : nullptr;
        if (!var_template_names_object(specialised ? c.get() : primary_tdecl,
                                       vd->children[0].get(),
                                       specialised ? var_decl_init(*vd) : primary_init,
                                       maps.st, primary)) continue;
        const NodePtr object = try_inline_var_template(*vd->children[1], maps, ns);
        const Declaration* const made = object ? object->resolved_decl : nullptr;
        const auto* const named = made ? made->owning_scope->find_direct(made->name) : nullptr;
        if (!named) continue;
        for (Declaration* d : *named)
            if (d == made) d->is_implicit_instance = false;
    }
}

}  // namespace

bool bind_constants_of_plain_classes(Node& n, SymbolTable& st) { return bind_members_of_plain_classes(n, st); }

MemberConstant member_constant_of_instance(const Node& expr,
                                           const Declaration& member,
                                           const target::TargetInfo& ti) {
    if (member.member_specializations.empty()) return {};
    std::vector<PathStep> want;
    bool through_alias = false;
    const bool known = path_through_aliases(expr, want, through_alias);
    // Without an alias in front the folds of this file have read the name.
    const MemberConstant unknown{nullptr, through_alias};
    if (!known) return unknown;
    // The classes around the member, the innermost first.
    std::vector<const Declaration*> classes;
    for (const Scope* s = member.owning_scope; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams) continue;
        if (s->kind != ScopeKind::Class || !s->owning_decl) break;
        classes.push_back(s->owning_decl);
    }
    bool undecided = false;
    for (const Node* vd : member.member_specializations) {
        std::vector<PathStep> have;
        if (!path_steps(*vd->children[1], have)) return unknown;
        std::size_t outermost = 0;
        while (outermost < have.size() && !have[outermost].tid) ++outermost;
        SameArguments verdict = SameArguments::Yes;
        for (std::size_t k = 0; outermost + k < have.size(); ++k) {
            const PathStep& s = have[have.size() - 1 - k];
            const Declaration* const d = k == 0 ? &member
                : k <= classes.size() ? classes[k - 1] : nullptr;
            SameArguments step = SameArguments::Undecided;
            if (k < want.size() && d) {
                const PathStep& w = want[want.size() - 1 - k];
                if (w.name == s.name && !w.tid && !s.tid) {
                    step = SameArguments::Yes;
                } else if (w.name == s.name && w.tid && s.tid
                           && d->template_decl_node
                           && !any_dependent_name_ref(*w.tid->children[1])) {
                    const Node& tdecl = *d->template_decl_node;
                    if (!tdecl.children.empty() && tdecl.children[0])
                        step = compare_completed_arguments(
                            tdecl, *w.tid, *s.tid,
                            *step_with_defaults_of_path(want, k, tdecl, classes, ti),
                            *step_with_defaults_of_path(have, k, tdecl, classes, ti), ti);
                }
            }
            if (step != SameArguments::Yes) verdict = step;
            if (step == SameArguments::No) break;
        }
        if (verdict == SameArguments::No) continue;
        if (verdict == SameArguments::Yes) return {vd, vd->children.size() < 3 || !vd->children[2]};
        undecided = true;
    }
    return undecided ? unknown : MemberConstant{};
}

long variable_picks_without_a_verdict() { return g_picks_without_a_verdict; }
long arguments_without_a_type() { return g_arguments_without_a_type; }
ClosuresAreOfThePattern::ClosuresAreOfThePattern()
    : outer_(std::exchange(g_closures_are_of_the_pattern, true)) {}
ClosuresAreOfThePattern::~ClosuresAreOfThePattern() { g_closures_are_of_the_pattern = outer_; }
void note_argument_without_a_type() { ++g_arguments_without_a_type; }
bool holds_an_operand(const Node& n) {
    return n.kind == NodeKind::NoexceptExpr || n.kind == NodeKind::RequiresExpr
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_an_operand(*c); });
}

bool fold_variable_templates(Node& root, SymbolTable* st) {
    const long without_a_verdict = g_picks_without_a_verdict;
    if (st) name_enclosing_classes(root, *st);
    const std::shared_ptr<const CollectedMaps> collected =
        collect_maps_from({&root}, st);
    if (st) {
        file_member_specializations(root, TargetMaps(st->target_info(), collected));
        // Specialisations are picked below: `S<B<1>>` and the pattern
        // `S<B<sizeof(C) == 4>>` have their values before it, and after the
        // instantiation a class filled in for `T` has a layout.
        fold_template_arg_constants_of_known_type(root, *st);
    }
    // #2171 — this pass evaluates its own picks (#2058):
    // `pick_specialization_evaluating_args` stays off inside it.
    NttpArgEvaluationGuard own_evaluation;
    if (!collected->names_a_target()) return false;
    if (!collected->var_templates.empty()) note_addressed_templates(root, *st);
    TargetMaps maps(st->target_info(), collected);
    // #2058 (round 2, N1) — before any pick compares two template-ids
    // (`same<K<false>, K<0>>`), each spells its non-type arguments as the
    // parameter's type does.
    normalize_fixed_nttp_args_in(root, st->target_info());
    {
        // The key of a type asks for values of its own (`reduce_member_in_class_body`), hundreds of times. The
        // rewrite takes its maps from before it, too, and adds no declaration.
        std::optional<FoldMapWindow> fold_maps;
        if (st && st->tu_root() == &root) fold_maps.emplace(*st, "fold_variable_templates");
        rewrite(root, maps);
    }
    if (st && root.kind == NodeKind::Root && !collected->var_templates.empty())
        declare_defined_specializations(root, maps, std::string());
    // #2791 — only into a TU: a constraint's one-expression wrapper
    // (constraint.cpp) is a temporary the objects would be lost with.
    drain_var_template_objects(root, *st);
    return g_picks_without_a_verdict != without_a_verdict;
}

void fold_variable_templates_in(Node& subtree,
                                 const std::vector<const Node*>& decl_sources,
                                 SymbolTable* st) {
    // The paths in the body ask for the same few members of the same classes; what the fold puts in place of one names
    // the same type.
    const DecltypeAnswersKept one_question;
    NttpArgEvaluationGuard own_evaluation;   // #2171 — see above
    // The live TU root, as opposed to a few declarations of a constraint.
    const bool whole_tu = decl_sources.size() == 1 && decl_sources[0] && st->tu_root() == decl_sources[0];
    const std::shared_ptr<const CollectedMaps> collected =
        whole_tu ? root_maps(*decl_sources[0], *st)
                 : collect_maps_from(decl_sources, st);
    if (!collected->names_a_target()) return;
    TargetMaps maps(st->target_info(), collected);
    maps.st = st;
    if (whole_tu) (void)pin_member_template_heads(subtree, maps);
    normalize_fixed_nttp_args_in(subtree, st->target_info());   // #2058 N1 — see above
    rewrite(subtree, maps);
}

bool fold_variable_ids_over_calls(Node& root, InstanceRegistry& registry, SymbolTable& st) {
    std::vector<Node*> parents;
    int aliases = 0;
    const std::function<bool(const Node&)> names_a_type_of_an_expression = [&](const Node& n) {
        if (n.kind == NodeKind::DecltypeExpr) return true;
        // `decltype(d)::rep`: the class has been put in for the `decltype`. `P<int>::arg<1>::type` has no pin.
        if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::TemplateId) return true;
        const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
        if (const Node* target = d && d->ast_node && !d->is_template && aliases < 16
                ? ast_helpers::alias_target_of(*d->ast_node) : nullptr) {
            ++aliases;   // `using R = decltype(f(a));`
            const bool over_an_expression = names_a_type_of_an_expression(*target);
            --aliases;
            return over_an_expression;
        }
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && names_a_type_of_an_expression(*c); });
    };
    const std::function<void(Node&)> walk = [&](Node& parent) {
        bool waits = false;
        for (const auto& c : parent.children) {
            if (!c || c->kind == NodeKind::TemplateDecl) continue;
            if (c->kind == NodeKind::TemplateId && c->children.size() == 2 && c->children[0] && c->children[1]) {
                const Node* const head = c->children[0].get();
                const Declaration* d = head->resolved_decl;   // `std::is_same_v`: of the whole name
                if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
                    d = head->children.back()->resolved_decl;
                waits |= d && d->is_template && d->kind == DeclKind::Variable
                    && names_a_type_of_an_expression(*c->children[1]);
            }
            walk(*c);
        }
        if (waits) parents.push_back(&parent);
    };
    walk(root);
    for (const auto& inst : registry.entries())
        if (inst && !inst->pruned && inst->tree) walk(*inst->tree);
    for (Node* parent : parents) fold_variable_templates_in(*parent, {&root}, &st);
    const bool made_objects = !st.pending_var_template_objects().empty();
    drain_var_template_objects(root, st);
    return made_objects;
}


namespace {
// #2171 — one answer per request per TU (`pick_fingerprint`: the
// primary and every argument structurally, pins included). `spec` null:
// the evaluate-first pick answered no specialisation. `storage` owns
// what the bindings borrow (the evaluated copies), for the TU.
// The classes there were when a question was asked that got no answer. The next instance, or the
// next base that is named, `struct A : If<V, B, C>::type`, can be the one whose size or member decides.
struct ClassesKnown {
    std::size_t instances = 0, without_base = 0;
    ClassesKnown() = default;
    explicit ClassesKnown(const SymbolTable& st)
        : instances(st.instance_registry() ? st.instance_registry()->entries().size() : 0),
          without_base(st.classes_with_unnamed_base.size()) {}
    bool operator==(const ClassesKnown& o) const { return instances == o.instances && without_base == o.without_base; }
};

struct EvaluatedPick {
    Declaration* spec = nullptr;
    bool decided_primary = false;   // #2172 — no spec, PROVEN
    ClassesKnown asked_with{};      // when it is neither
    SubstitutionMap spec_mapping;
    SubstitutionPackMap spec_pack_mapping;
    std::vector<NodePtr> storage;
};
struct EvaluatedArgs {
    std::vector<NodePtr> values;   // one per argument, null where it is kept as written
    bool complete = true;          // no value is missing
    ClassesKnown asked_with{};     // when one is
    bool is_known(const SymbolTable& st) const { return complete || asked_with == ClassesKnown(st); }
};
std::unordered_map<std::string, EvaluatedPick>& evaluate_first_memo() {
    static std::unordered_map<std::string, EvaluatedPick> memo;
    return memo;
}
}  // namespace

namespace {
std::unordered_map<std::string, EvaluatedArgs>& evaluated_key_args_memo();
}  // namespace

void reset_evaluate_first_pick_memo() {
    evaluate_first_memo().clear();
    evaluated_key_args_memo().clear();
}

namespace {
// #2848 — a class template-id written inside the TYPE argument `arg`
// (`box<L<int>::n>`) has a non-type argument that wants evaluation
// (`nttp_arg_wants_evaluation`, one level down).
bool nested_nttp_arg_wants_evaluation(const Node& arg,
                                      const target::TargetInfo& ti, int depth) {
    if (depth > 8 || arg.kind == NodeKind::DecltypeExpr) return false;
    if (array_bound_wants_evaluation(arg, ti)) return true;   // `char[g(7)]`
    if (arg.kind == NodeKind::TemplateId) {
        if (const Node* tdecl = class_template_decl_of(arg)) {
            const Node& args = *arg.children[1];
            for (std::size_t i = 0; i < args.children.size(); ++i) {
                if (args.children[i]
                    && nttp_arg_wants_evaluation(*args.children[i],
                                                 *tdecl->children[0], i, ti)) {
                    return true;
                }
            }
        }
    }
    for (const auto& c : arg.children) {
        if (c && nested_nttp_arg_wants_evaluation(*c, ti, depth + 1)) {
            return true;
        }
    }
    return false;
}

}  // namespace

bool calls_in_a_template_argument(const Node& t, bool in_argument) {
    if (t.kind == NodeKind::DecltypeExpr || t.kind == NodeKind::SizeofExpr) return false;
    if (in_argument && t.kind == NodeKind::CallExpr) return true;
    return std::any_of(t.children.begin(), t.children.end(), [&](const NodePtr& c) {
        return c && calls_in_a_template_argument(*c, in_argument || t.kind == NodeKind::TemplateArgList);
    });
}

namespace {
// Which alias templates have a call in a template argument of what they stand for, and which class templates in a member.
using AliasesOverCalls = std::unordered_map<const Declaration*, bool>;

// Is there a call in a template argument of what the alias template `alias` stands for, or behind an alias template there?
// The same for the members of a class template.
bool stands_for_a_call(const Declaration& alias, AliasesOverCalls& known) {
    const auto [entry, is_new] = known.emplace(&alias, false);
    if (!is_new) return entry->second;
    const Node* target = alias.ast_node ? ast_helpers::alias_target_of(*alias.ast_node) : nullptr;
    if (!target && alias.kind == DeclKind::Type) target = alias.template_decl_node;
    const std::function<bool(const Node&)> behind_an_alias = [&](const Node& n) {
        if (n.kind == NodeKind::DecltypeExpr) return false;
        const Declaration* const inner = alias_template_of(n);
        return (inner && stands_for_a_call(*inner, known))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && behind_an_alias(*c); });
    };
    const bool over_a_call = target && (calls_function_in_argument(*target, false) || behind_an_alias(*target));
    if (over_a_call) known[&alias] = true;
    return over_a_call;
}

// What `type` stands for where that has a call without a value; null for any other type.
NodePtr type_behind_alias_over_call(const Node& type, SymbolTable& st, AliasesOverCalls& known) {
    const Declaration* named = nullptr;
    if (type.kind == NodeKind::TemplateId) {
        named = alias_template_of(type);
        if (!named) named = member_alias_template_of_class_template(type, st);
    } else if (type.kind == NodeKind::QualifiedName && type.children.size() == 2 && type.children[0]
               && type.children[0]->kind == NodeKind::TemplateId && !type.children[0]->children.empty()) {
        named = class_template_primary(*type.children[0]->children[0]);
    }
    if (!named || !stands_for_a_call(*named, known) || any_dependent_name_ref(type)) return nullptr;
    NodePtr shown = deep_copy(type);
    bool changed = false;
    return hangs_on_a_call(shown, st, changed) && changed ? std::move(shown) : nullptr;
}
}  // namespace

void show_calls_behind_aliases(Node& root, InstanceRegistry& registry, SymbolTable& st) {
    AliasesOverCalls known;
    const std::function<void(Node&, bool)> walk = [&](Node& n, bool in_instance) {
        if (n.kind == NodeKind::TemplateDecl) return;
        for (auto& c : n.children) {
            if (!c) continue;
            if (NodePtr shown = type_behind_alias_over_call(*c, st, known)) {
                if (in_instance) registry.retire(std::move(c));
                c = std::move(shown);
            }
            walk(*c, in_instance);
        }
    };
    walk(root, false);
    for (const auto& inst : registry.entries())
        if (inst && !inst->pruned && inst->tree) walk(*inst->tree, true);
}

bool type_hangs_on_a_call(const Node& type, SymbolTable& st) {
    NodePtr copy = deep_copy(type);
    bool shown = false;
    return !any_dependent_name_ref(type) && hangs_on_a_call(copy, st, shown);
}

bool type_waits_for_a_value(const Node& type, const target::TargetInfo& ti) {
    return nested_nttp_arg_wants_evaluation(type, ti);
}

namespace {
// Is a type asked about in `t`: `conditional_t<random_access_iterator<I>, …>`? The answer can change while the classes
// are being completed, and is read where the type is used; the sum of two constants can be read at any time.
bool asks_about_a_type(const Node& t) {
    if (t.kind == NodeKind::RequiresExpr || t.kind == NodeKind::NoexceptExpr) return true;
    if (t.kind == NodeKind::CallExpr && !t.children.empty() && t.children[0] && t.children[0]->kind == NodeKind::NameRef
        && rules::is_intrinsic_callee_name(t.children[0]->text)) return true;
    if (t.kind == NodeKind::TemplateId && !t.children.empty() && t.children[0]) {
        const Node& head = *t.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
        if (!d || d->kind == DeclKind::Concept || d->kind == DeclKind::Variable) return true;
    }
    return std::any_of(t.children.begin(), t.children.end(), [](const NodePtr& c) { return c && asks_about_a_type(*c); });
}
}  // namespace

bool shows_a_computed_value(const Node& type, int hops) {
    if (type.kind == NodeKind::TemplateId && type.children.size() >= 2 && type.children[1]) {
        const Node* const of_class = class_template_decl_of(type);
        const Declaration* const alias = of_class ? nullptr : alias_template_of(type);
        const Node* const tdecl = alias ? alias->template_decl_node : of_class;
        const Node* const params = tdecl && !tdecl->children.empty() ? tdecl->children[0].get() : nullptr;
        for (std::size_t i = 0; params && !params->children.empty() && i < type.children[1]->children.size(); ++i) {
            const Node* const arg = type.children[1]->children[i].get();
            if (arg && params->children[std::min(i, params->children.size() - 1)]->kind == NodeKind::TemplateNonTypeParam
                && arg->kind != NodeKind::NameRef && !is_template_arg_literal(*arg) && !asks_about_a_type(*arg)) return true;
        }
        const Node* const target = alias && alias->ast_node && hops < 8 ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
        if (target && shows_a_computed_value(*target, hops + 1)) return true;
    }
    // `typename Sum<A, B>::type` with a `using type = D<A::l + B::l>;` in `Sum`.
    if (type.kind == NodeKind::QualifiedName && type.children.size() == 2 && type.children[0] && type.children[1]
        && type.children[0]->kind == NodeKind::TemplateId && !type.children[0]->children.empty() && type.children[0]->children[0]) {
        const Declaration* const cls = class_template_primary(*type.children[0]->children[0]);
        const Node* const target = cls && hops < 8 ? member_alias_in_pattern(*cls, type.children[1]->text) : nullptr;
        if (target && shows_a_computed_value(*target, hops + 1)) return true;
    }
    return std::any_of(type.children.begin(), type.children.end(),
                       [&](const NodePtr& c) { return c && shows_a_computed_value(*c, hops); });
}

namespace {
// The type `arg` names through a member alias, where that type is one
// `nested_nttp_arg_wants_evaluation` asks for; null otherwise, and where the
// member was read from a primary template on a guess.
NodePtr type_naming_nttp_to_evaluate(const Node& arg, SymbolTable& st, int hops) {
    if (arg.kind == NodeKind::NameRef) {
        // `using Y = S<int>::type;`, and `Y` is the argument.
        const Node* const named = value_category::alias_hop_through_pin(&arg);
        if (!named || hops > 16 || any_dependent_name_ref(*named)) return nullptr;
        return type_naming_nttp_to_evaluate(*named, st, hops + 1);
    }
    // What a name stands for: `D<A::l + B::l>` behind `using S = Mul<D<1>, D<3>>;`.
    if (hops > 0 && arg.kind == NodeKind::TemplateId && class_template_decl_of(arg)
        && !any_dependent_name_ref(arg) && nested_nttp_arg_wants_evaluation(arg, st.target_info(), 0))
        return deep_copy(arg);
    if (arg.kind == NodeKind::DecltypeExpr) {
        // `decltype(p)` with a `Box<S<int>::type> p;`
        const NodePtr named = hops > 16 || any_dependent_name_ref(arg) ? nullptr : infer_decltype_type(arg, st, nullptr, st.instance_registry());
        return named ? type_naming_nttp_to_evaluate(*named, st, hops + 1) : nullptr;
    }
    const long guesses = undecided_alias_pick_count();
    NodePtr type;
    if (arg.kind == NodeKind::QualifiedName) {
        type = member_alias_type_as_written(arg, st);
    } else if (arg.kind == NodeKind::TemplateId) {
        type = try_reduce_alias_template_id(arg, st);
        // `mul_t<R, Q>` for `typename mul<R, Q>::type`: not reduced while a value is missing.
        const Declaration* const alias = type || hops > 16 ? nullptr : alias_template_of(arg);
        if (alias && !any_dependent_name_ref(arg))
            if (const NodePtr target = expand_alias_template_pattern(arg, *alias))
                return type_naming_nttp_to_evaluate(*target, st, hops + 1);
        // `Box<S<int>::type>`
        if (!type && !alias && hops <= 16 && class_template_decl_of(arg)) {
            NodePtr whole;
            for (std::size_t i = 0; i < arg.children[1]->children.size(); ++i) {
                const Node* const inner = arg.children[1]->children[i].get();
                if (!inner || any_dependent_name_ref(*inner)) continue;
                NodePtr named = type_naming_nttp_to_evaluate(*inner, st, hops + 1);
                // No specialization is compared with a member's type inside of a type, one with its values either.
                if (!named && inner->kind == NodeKind::QualifiedName) named = member_alias_type_as_written(*inner, st);
                if (!named || undecided_alias_pick_count() != guesses) continue;
                if (!whole) whole = deep_copy(arg);
                whole->children[1]->children[i] = std::move(named);
            }
            return whole;
        }
    } else {
        // `S<int>::type*`, `const S<int>::type&`, `S(int, S*)`
        if (arg.kind != NodeKind::PointerType && arg.kind != NodeKind::ReferenceType
            && arg.kind != NodeKind::QualifiedType && arg.kind != NodeKind::ArrayType
            && arg.kind != NodeKind::FunctionType && arg.kind != NodeKind::ParamList && arg.kind != NodeKind::ParamDecl) return nullptr;
        for (std::size_t i = 0; i < arg.children.size(); ++i) {
            if (!arg.children[i] || (i > 0 && arg.kind != NodeKind::FunctionType && arg.kind != NodeKind::ParamList)) continue;
            NodePtr inner = type_naming_nttp_to_evaluate(*arg.children[i], st, hops);
            if (!inner) continue;
            if (!type) type = deep_copy(arg);
            type->children[i] = std::move(inner);
        }
        return type;
    }
    if (!type || undecided_alias_pick_count() != guesses) return nullptr;
    if (nested_nttp_arg_wants_evaluation(*type, st.target_info(), 0)) return type;
    // `C<D<1>>::S` is `Mul<D<1>, D<3>>`, and that a type with a value; `remove_cv_t<T>` is none.
    return hops <= 16 && type->kind == NodeKind::TemplateId && alias_template_of(*type) && shows_a_computed_value(*type)
        ? type_naming_nttp_to_evaluate(*type, st, hops + 1) : nullptr;
}

// `D<D<1>::l + D<3>::l>` for `Mul<D<1>, D<3>>`: what `type` stands for where a value is computed there from constants;
// null for any other type.
NodePtr type_over_constants(const Node& type, SymbolTable& st) {
    if (!shows_a_computed_value(type) || any_dependent_name_ref(type) || !mentions_alias_template(type, st)) return nullptr;
    NodePtr shown = type_naming_nttp_to_evaluate(type, st);
    if (!shown) {
        shown = deep_copy(type);
        if (!expose_values_behind_aliases(shown, st)) return nullptr;
    }
    return asks_about_a_type(*shown) ? nullptr : std::move(shown);
}
}  // namespace

bool pick_specialization_evaluating_args(
        SymbolTable& st, const Declaration& primary,
        const std::vector<const Node*>& requested_args, SpecMatch& out,
        bool* undecided, const EnclosingInstance* enclosing) {
    if (undecided) *undecided = false;
    const Node* tdecl = primary.template_decl_node;
    if (!tdecl || tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.empty() || !tdecl->children[0]
        || tdecl->children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const Node& params = *tdecl->children[0];
    bool wants = false, sizes_known = false;
    std::vector<const Node*> requested = requested_args;
    std::vector<NodePtr> reduced;
    for (std::size_t i = 0; i < requested.size(); ++i) {
        if (!requested[i]) return false;
        // The same behind a member alias: `S<int>::type`, a `K<R<int>::n>`.
        const Node* const param = i < params.children.size() ? params.children[i].get() : nullptr;
        if (param && param->kind == NodeKind::TemplateTypeParam) {
            if (NodePtr r = type_naming_nttp_to_evaluate(*requested[i], st)) {
                (nested_nttp_arg_wants_evaluation(*r, st.target_info(), 0) ? wants : sizes_known) = true;
                requested[i] = r.get();
                reduced.push_back(std::move(r));
            }
        }
        if (wants) continue;
        wants = nttp_arg_wants_evaluation(*requested[i], params, i, st.target_info())
            || auto_argument_wants_evaluation(*requested[i], params, i, st.target_info());
        // The match has compared the value of `sizeof(W)` and of a call.
        if (wants) {
            NodePtr value = fold_template_arg(*requested[i], st);
            if (!value) value = fold_concept_id_argument(*requested[i], st);   // `If<Ptr<C>, int, long>`
            if (value) {
                requested[i] = value.get();
                reduced.push_back(std::move(value));
                wants = false;
            }
        }
        // #2848 — or one level down, inside a type argument.
        if (!wants && i < params.children.size() && params.children[i]
            && params.children[i]->kind == NodeKind::TemplateTypeParam) {
            wants = nested_nttp_arg_wants_evaluation(*requested[i],
                                                     st.target_info());
            // `In<sizeof(Bx<int>)>`: the size of a class with an instance needs no evaluation.
            if (wants) {
                NodePtr copy = deep_copy(*requested[i]);
                fold_template_arg_constants(*copy, st);
                if (!nested_nttp_arg_wants_evaluation(*copy, st.target_info())) {
                    requested[i] = copy.get();
                    reduced.push_back(std::move(copy));
                    sizes_known = true;
                    wants = false;
                }
            }
        }
    }
    if (!wants && sizes_known) {
        SpecMatch known = select_specialization(st, primary, requested, enclosing ? *enclosing : EnclosingInstance{});
        if (undecided) *undecided = known.undecided;
        if (!known.spec) return false;
        for (NodePtr& r : reduced) known.mapping_storage.push_back(std::move(r));
        out = std::move(known);
        return true;
    }
    if (!wants) return false;
    // #2172 — from here on a false answer is "undecided" unless the
    // evaluation below proves the primary: an argument wanted a value
    // and none was computed (the pick is off inside this pass and
    // inside an evaluation, and has no TU root before
    // `instantiate_all`).
    if (undecided) *undecided = true;
    if (nttp_arg_evaluation_suppressed()) return false;
    const InstanceRegistry* reg = st.instance_registry();
    const Node* tu_root = reg ? reg->root_ast() : nullptr;
    if (!tu_root) return false;   // before `instantiate_all`
    // An evaluation never starts another one; the pick below runs this
    // pass's own evaluate-first.
    NttpArgEvaluationReentryGuard no_reentry;   // gc — see specialize.h
    std::string key =
        std::to_string(reinterpret_cast<std::uintptr_t>(tu_root));
    key += '|';
    key += pick_fingerprint(*tdecl, requested);
    if (enclosing) key += enclosing_fingerprint(*enclosing, st);
    auto& memo = evaluate_first_memo();
    auto it = memo.find(key);
    if (it != memo.end() && !it->second.spec && !it->second.decided_primary
        && !(it->second.asked_with == ClassesKnown(st))) {
        memo.erase(it);
        it = memo.end();
    }
    if (it == memo.end()) {
        EvaluatedPick ep;
        const std::shared_ptr<const CollectedMaps> collected =
            root_maps(*tu_root, st);
        if (collected->names_a_target()) {
            TargetMaps maps(st.target_info(), collected);
            Node holder;
            holder.kind = NodeKind::TemplateArgList;
            for (const Node* r : requested) {
                holder.children.push_back(deep_copy(*r));
            }
            normalize_fixed_nttp_args_in(holder, st.target_info());   // #2058 N1
            SpecMatch m;
            std::vector<NodePtr> pad;
            bool decided = false;
            const FoldSpecPick pick = pick_specialization_for_fold(
                maps, *tdecl, holder, m, pad, &decided,
                enclosing ? *enclosing : EnclosingInstance{});
            if (pick == FoldSpecPick::Primary && decided
                && maps.untrusted_reads == 0 && maps.cut_picks == 0) {
                ep.decided_primary = true;
            }
            if (pick == FoldSpecPick::Spec && m.spec) {
                ep.spec = m.spec;
                ep.spec_mapping = std::move(m.spec_mapping);
                ep.spec_pack_mapping = std::move(m.spec_pack_mapping);
                for (auto& c : holder.children) {
                    ep.storage.push_back(std::move(c));
                }
                for (auto& c : pad) ep.storage.push_back(std::move(c));
                for (auto& c : m.mapping_storage) {
                    ep.storage.push_back(std::move(c));
                }
            }
        }
        ep.asked_with = ClassesKnown(st);
        it = memo.emplace(std::move(key), std::move(ep)).first;
    }
    if (!it->second.spec) {
        if (undecided) *undecided = !it->second.decided_primary;
        return false;
    }
    if (undecided) *undecided = false;
    out.spec = it->second.spec;
    out.spec_mapping = it->second.spec_mapping;
    out.spec_pack_mapping = it->second.spec_pack_mapping;
    return true;
}

namespace {
// #2171 — the values `evaluate_nttp_args_for_key_in` found for one
// class template-id's arguments (`pick_fingerprint`), per TU.
std::unordered_map<std::string, EvaluatedArgs>& evaluated_key_args_memo() {
    static std::unordered_map<std::string, EvaluatedArgs> memo;
    return memo;
}

// The class template a TemplateId's head is pinned to (never an alias
// template — that is reduced, not keyed — nor a function template).
const Node* class_template_decl_of(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Type || !d->ast_node
        || d->ast_node->kind == NodeKind::UsingAliasDecl) {
        return nullptr;
    }
    const Node* td = d->template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
        || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    return td;
}

bool evaluate_nttp_args_for_key(Node& tid, SymbolTable& st,
                                const Node& tu_root) {
    const Node* tdecl = class_template_decl_of(tid);
    if (!tdecl) return false;
    const Node& params = *tdecl->children[0];
    Node& args = *tid.children[1];
    bool wants = false;
    for (std::size_t i = 0; i < args.children.size() && !wants; ++i) {
        if (!args.children[i]) return false;
        wants = nttp_arg_wants_evaluation(*args.children[i], params, i, st.target_info());
    }
    if (!wants) return false;
    std::vector<const Node*> requested;
    for (const auto& c : args.children) requested.push_back(c.get());
    std::string key =
        std::to_string(reinterpret_cast<std::uintptr_t>(&tu_root));
    key += '|';
    key += pick_fingerprint(*tdecl, requested);
    auto& memo = evaluated_key_args_memo();
    auto it = memo.find(key);
    if (it == memo.end() || !it->second.is_known(st)) {
        EvaluatedArgs found;
        std::vector<NodePtr>& values = found.values;
        values.resize(requested.size());
        const std::shared_ptr<const CollectedMaps> collected =
            root_maps(tu_root, st);
        if (collected->names_a_target()) {
            TargetMaps maps(st.target_info(), collected);
            Node holder;
            holder.kind = NodeKind::TemplateArgList;
            for (const Node* r : requested) {
                holder.children.push_back(deep_copy(*r));
            }
            normalize_fixed_nttp_args_in(holder, st.target_info());   // #2058 N1
            const long untrusted_before = maps.untrusted_reads;
            const long cut_picks_before = maps.cut_picks;
            evaluate_arg_copies(
                maps, holder, &params, 0,
                [&](const std::vector<const Node*>& req) {
                    return nttp_arg_not_yet_a_value(
                        *tdecl, req,
                        [&](const Node& x) {
                            return arg_has_pending_fold(x, maps);
                        }, st.target_info());
                });
            // The pick's trust rule: a value computed on an unread head
            // or after a pick answered on a cut is a guess — no value.
            if (maps.untrusted_reads == untrusted_before
                && maps.cut_picks == cut_picks_before
                && holder.children.size() == requested.size()) {
                for (std::size_t i = 0; i < requested.size(); ++i) {
                    if (holder.children[i]
                        && nttp_arg_wants_evaluation(*requested[i], params, i, st.target_info())
                        && (is_template_arg_literal(*holder.children[i])
                            || canonical::enumeration_nttp_value(*holder.children[i], st.target_info()))) {
                        values[i] = std::move(holder.children[i]);
                    }
                }
            }
        }
        for (std::size_t i = 0; i < requested.size(); ++i)
            if (!values[i] && nttp_arg_wants_evaluation(*requested[i], params, i, st.target_info())) found.complete = false;
        found.asked_with = ClassesKnown(st);
        it = memo.insert_or_assign(std::move(key), std::move(found)).first;
    }
    bool changed = false;
    const std::vector<NodePtr>& values = it->second.values;
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (!values[i]) continue;
        args.children[i] = deep_copy(*values[i]);
        changed = true;
    }
    if (changed) normalize_fixed_nttp_args_in(tid, st.target_info());
    return changed;
}

// The bound of the array type `n`, a constant expression that names no parameter,
// as its value: `char[V<int>::k]` is `char[4]`. The rules of trust are the ones above.
bool evaluate_array_bound(Node& n, SymbolTable& st, const Node& tu_root) {
    NodePtr& bound = n.children[1];
    auto& memo = evaluated_key_args_memo();
    std::string key = std::to_string(reinterpret_cast<std::uintptr_t>(&tu_root)) + "[]";
    append_pick_fingerprint(*bound, key);
    auto it = memo.find(key);
    if (it == memo.end() || !it->second.is_known(st)) {
        EvaluatedArgs found;
        std::vector<NodePtr>& value = found.values;
        value.resize(1);
        const std::shared_ptr<const CollectedMaps> collected = root_maps(tu_root, st);
        if (collected->names_a_target()) {
            TargetMaps maps(st.target_info(), collected);
            Node holder;
            holder.kind = NodeKind::TemplateArgList;
            holder.children.push_back(deep_copy(*bound));
            evaluate_arg_copies(maps, holder, nullptr, 0, [&](const std::vector<const Node*>& asked) {
                return asked[0] && arg_has_pending_fold(*asked[0], maps);
            });
            const auto v = maps.untrusted_reads == 0 && maps.cut_picks == 0
                    && holder.children.size() == 1 && holder.children[0]
                ? semantics::nttp_value(*holder.children[0], st.target_info()) : std::nullopt;
            if (v && *v > 0) {
                value[0] = std::make_unique<Node>();
                value[0]->kind = NodeKind::IntegerLit;
                value[0]->int_value = *v;
                value[0]->start_loc = bound->start_loc;
                value[0]->end_loc = bound->end_loc;
            }
        }
        found.complete = value[0] != nullptr;
        found.asked_with = ClassesKnown(st);
        it = memo.insert_or_assign(std::move(key), std::move(found)).first;
    }
    if (!it->second.values[0]) return false;
    bound = deep_copy(*it->second.values[0]);
    return true;
}

void evaluate_nttp_args_for_key_walk(Node& n, SymbolTable& st,
                                     const Node& tu_root, bool& changed) {
    for (auto& c : n.children) {
        if (c) evaluate_nttp_args_for_key_walk(*c, st, tu_root, changed);
    }
    if (n.kind == NodeKind::TemplateId
        && evaluate_nttp_args_for_key(n, st, tu_root)) {
        changed = true;
    }
}
}  // namespace

bool evaluate_array_bounds_in(Node& n, SymbolTable& st) {
    bool all = true;
    for (auto& c : n.children) all = (!c || evaluate_array_bounds_in(*c, st)) && all;
    if (!array_bound_wants_evaluation(n, st.target_info())) return all;
    // The passes ask it too, and cannot answer it themselves.
    NttpArgEvaluationForeignQuestion foreign;
    if (!st.tu_root() || nttp_arg_evaluation_suppressed()) return false;
    NttpArgEvaluationReentryGuard no_reentry;
    return evaluate_array_bound(n, st, *st.tu_root()) && all;
}

NodePtr member_type_with_values(const Node& arg, SymbolTable& st) {
    NodePtr type = type_naming_nttp_to_evaluate(arg, st);
    return type && evaluate_nttp_args_for_key_in(*type, st) && !nested_nttp_arg_wants_evaluation(*type, st.target_info())
        ? std::move(type) : nullptr;
}

bool evaluate_nttp_args_for_key_in(Node& n, SymbolTable& st) {
    if (nttp_arg_evaluation_suppressed()) return false;
    const InstanceRegistry* reg = st.instance_registry();
    const Node* tu_root = reg ? reg->root_ast() : nullptr;
    if (!tu_root) return false;   // before `instantiate_all`
    NttpArgEvaluationReentryGuard no_reentry;   // gc — see specialize.h
    bool changed = false;
    evaluate_nttp_args_for_key_walk(n, st, *tu_root, changed);
    return changed;
}

namespace {
// The TemplateDecl of the variable template the head of `tid` pins; null
// when it pins none.
const Node* pinned_var_template_of(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node* head = tid.children[0].get();
    if (head->kind == NodeKind::QualifiedName && !head->children.empty())
        head = head->children.back().get();
    const Declaration* d = head ? head->resolved_decl : nullptr;
    // A qualified head may carry its pin on the whole name.
    if (!d) d = tid.children[0]->resolved_decl;
    if (!d || d->kind != DeclKind::Variable || !d->is_template
        || !d->template_decl_node
        || d->template_decl_node->kind != NodeKind::TemplateDecl) {
        return nullptr;
    }
    return d->template_decl_node;
}

// #2791 — the head of `tid` pins an object-naming variable template.
const Node* object_var_template_of(const Node& tid, const SymbolTable* st) {
    const Node* td = pinned_var_template_of(tid);
    return td && primary_names_object(*td, st) ? td : nullptr;
}

// #2808 — a use the pattern could not fold because the template has
// specialisations, which of them `vt<T>` names is known in the instance, or
// because it names the class around it: `vt<C>` in `C<T>` is `vt<C<int>>`.
bool names_var_template_left_by_pattern(const Node& tid) {
    return pinned_var_template_of(tid) != nullptr;
}

bool mentions_instance_var_template(const Node& n) {
    if (names_var_template_left_by_pattern(n)) return true;
    for (const auto& c : n.children) {
        if (c && mentions_instance_var_template(*c)) return true;
    }
    return false;
}

// `arg_params`: the parameters of the template whose argument list `n` is.
void rewrite_object_var_templates(Node& n, const TargetMaps& maps, Reading outer = {}, const Node* arg_params = nullptr) {
    const ReturnScope returns(n, maps);
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        NodePtr& c = n.children[i];
        if (!c) continue;
        if (arg_params) template_arg_binds(arg_params, i, &maps.template_arg_param);
        const Reading reading = reading_of(n, i, outer, maps);
        maps.template_arg_param = nullptr;
        // `decltype` observes the declared type, not an object (#2357);
        // a specialisation's own declarator is its pattern.
        if (c->kind == NodeKind::DecltypeExpr) continue;
        if (n.kind == NodeKind::VarDecl && n.children.size() >= 2
            && c.get() == n.children[1].get()) {
            continue;
        }
        const bool address = use_needs_object(n, *c, maps, reading);
        if (c->kind == NodeKind::TemplateId && !address && !object_var_template_of(*c, maps.st)
            && (names_var_template_left_by_pattern(*c)
                || maps.collected->spread_member_specializations.count(
                       std::string(template_id_name(*c))) != 0)) {
            if (NodePtr value = try_inline_var_template(*c, maps, std::string())) {
                c = std::move(value);
                // `vt<T*> = vt<T>`, `fact<N> = N * fact<N - 1>`: the value names specializations of its own.
                if (mentions_instance_var_template(*c)) {
                    Node slot;
                    slot.kind = NodeKind::ParenExpr;
                    slot.start_loc = c->start_loc;
                    slot.end_loc = c->end_loc;
                    slot.children.push_back(std::move(c));
                    rewrite(slot, maps, 1, std::string(), reading);
                    c = std::move(slot.children[0]);
                }
                continue;
            }
        }
        if (const Node* primary = address ? pinned_var_template_of(*c)
                                          : object_var_template_of(*c, maps.st)) {
            if (NodePtr ref = try_inline_var_template(*c, maps, std::string(), address)) {
                c = n.kind == NodeKind::CallExpr && i == 0 ? object_as_callee(std::move(ref)) : std::move(ref);
                continue;
            }
            // An argument no fold can map — the injected-class-name
            // `A` of a class-template pattern, in the decoy instance
            // `bump<A>` its body requests — names no specialisation.
            // Before #2791 the primary's body had already folded the
            // use to its initialiser; keep that value when it does not
            // depend on the parameters, rather than an untyped id.
            const Node* vd = var_decl_from_template(*primary);
            const Node* init = vd ? var_decl_init(*vd) : nullptr;
            // Only for CONCRETE arguments: a dependent one (a member
            // template's `counter<U>`, a generic lambda's
            // `counter<decltype(x)>`) is named by a later instance.
            const Declaration* named = maps.st->primary_for_template_decl(primary);
            if (init && !(named && is_member_of_class_pattern(*named))
                && !any_dependent_name_ref(*init)
                && !any_dependent_name_ref(*c->children[1])
                && !type_hangs_on_a_call(*c->children[1], *maps.st)   // it does name one, which is known later
                && !has_unresolved_decltype_argument(*c->children[1],
                                                     maps.st)) {
                if (NodePtr value = deep_copy(*init)) {
                    value->start_loc = c->start_loc;
                    value->end_loc = c->end_loc;
                    c = std::move(value);
                    continue;
                }
            }
        }
        rewrite_object_var_templates(*c, maps, reading,
                                     n.kind == NodeKind::TemplateId && i == 1 ? template_param_list_of(n) : nullptr);
    }
}

// Find the namespace-scope container (Root / NamespaceBody) holding
// `anchor` — directly or under a modifier list — and its index there:
// the containers `collect_globals` walks.
// `ns`: the NamespaceDecl of that body, null for the root.
bool find_anchor_slot(Node& container, const Node* anchor, Node*& out,
                      std::size_t& index, const Node*& ns) {
    for (std::size_t i = 0; i < container.children.size(); ++i) {
        Node* c = container.children[i].get();
        if (!c) continue;
        for (const Node* w = c; w;
             w = (w->kind == NodeKind::DeclModifierList
                  && !w->children.empty())
                     ? w->children.back().get() : nullptr) {
            if (w == anchor) {
                out = &container;
                index = i;
                return true;
            }
        }
        if (c->kind != NodeKind::NamespaceDecl) continue;
        for (const auto& cc : c->children) {
            if (cc && cc->kind == NodeKind::NamespaceBody
                && find_anchor_slot(*cc, anchor, out, index, ns)) {
                if (out == cc.get()) ns = c;
                return true;
            }
        }
    }
    return false;
}
}  // namespace

void materialize_var_template_objects_in(Node& body, SymbolTable& st,
                                         const Node* tu_root,
                                         bool member_specializations) {
    if (!tu_root || (!member_specializations
                     && !mentions_instance_var_template(body))) {
        return;
    }
    NttpArgEvaluationGuard own_evaluation;   // #2171 — see above
    const std::shared_ptr<const CollectedMaps> collected =
        root_maps(*tu_root, st);
    if (!collected->names_a_target()) return;
    TargetMaps maps(st.target_info(), collected);
    rewrite_object_var_templates(body, maps);
}

// `template <> L N::vt<int>{43};` at global scope defines a member of `N`: the
// declaration `decl` of it goes into a part of `N` opened at that place.
// `ns`: the NamespaceDecl around the place, null at global scope.
static NodePtr in_own_namespace(NodePtr decl, const Node* ns, SymbolTable& st) {
    const Node* vd = decl.get();
    while (vd && vd->kind == NodeKind::DeclModifierList) vd = vd->children.back().get();
    const Declaration* const d = vd && vd->children.size() >= 2 && vd->children[1]
        ? vd->children[1]->resolved_decl : nullptr;
    const Scope* const here = ns ? st.scope_for(ns) : nullptr;
    for (Scope* s = d ? d->owning_scope : nullptr;
         s && s != here && s->kind == ScopeKind::Namespace && s->ast_node; s = s->parent) {
        auto part = std::make_unique<Node>();
        part->kind = NodeKind::NamespaceDecl;
        auto body = std::make_unique<Node>();
        body->kind = NodeKind::NamespaceBody;
        for (Node* n : {part.get(), body.get()}) {
            n->start_loc = decl->start_loc;
            n->end_loc = decl->end_loc;
            n->tu_index = decl->tu_index;
            n->tu_order = decl->tu_order;
        }
        body->children.push_back(std::move(decl));
        if (!s->is_unnamed_namespace) part->children.push_back(deep_copy(*s->ast_node->children[0]));
        part->children.push_back(std::move(body));
        st.bind_node_scope(part.get(), s);
        decl = std::move(part);
    }
    return decl;
}

void drain_var_template_objects(Node& root, SymbolTable& st) {
    if (root.kind != NodeKind::Root) return;
    auto& pending = st.pending_var_template_objects();
    while (!pending.empty()) {
        auto batch = std::move(pending);
        pending.clear();
        // Each goes right behind its anchor: the last first, and those of one
        // template stand in the order of their declaration.
        for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
            auto& p = *it;
            Node* container = nullptr;
            const Node* ns = nullptr;
            std::size_t index = 0;
            if (!find_anchor_slot(root, p.anchor, container, index, ns)) {
                root.children.push_back(std::move(p.var_decl));
                continue;
            }
            p.var_decl = in_own_namespace(std::move(p.var_decl), ns, st);
            container->children.insert(
                container->children.begin()
                    + static_cast<std::ptrdiff_t>(index + 1),
                std::move(p.var_decl));
        }
    }
}

}  // namespace semantics
