#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/layout_attributes.h"

using namespace rules;

namespace {

bool is_decl_modifier_kw(KeywordId k) {
    switch (k) {
        case KeywordId::Static:
        case KeywordId::Virtual:
        case KeywordId::Inline:
        case KeywordId::Extern:
        case KeywordId::Explicit:
        case KeywordId::Friend:
        case KeywordId::Constexpr:
        case KeywordId::Consteval:
        case KeywordId::Constinit:
        case KeywordId::Mutable:
        case KeywordId::ThreadLocal:
            return true;
        default:
            return false;
    }
}

bool is_decl_kind(NodeKind k) {
    switch (k) {
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
        case NodeKind::VarDecl:
        case NodeKind::FieldDecl:
        // #2534 — `mutable int d : 4;` (and an attribute on a
        // bit-field): the modifier wraps the BitFieldDecl like any data
        // member, so `Declaration::is_mutable_member` and every reader
        // of the DeclModifierList shape see it. It used to stay a raw
        // `TokenKw mutable` sibling: a mutable bit-field was const in a
        // const member function and through a const object.
        case NodeKind::BitFieldDecl:
        case NodeKind::ClassDecl:
        case NodeKind::CtorDecl:
        case NodeKind::CtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::DeclModifierList:
            return true;
        default:
            return false;
    }
}

// `[Modifier-kw, Decl]` at file/namespace/class scope → DeclModifierList
// wrapping the decl with the modifier. Re-applies on the resulting node
// so chained modifiers (`static inline …`) stack inside one list.
//
// Special forms:
//   `[explicit, (expr), Decl]` — C++20 conditional explicit. The
//      parenthesised expression is absorbed as an extra child
//      immediately after the `explicit` token; scope-builder reads
//      it when computing `Declaration::is_explicit`.
//   `[AttributeList, Decl]`    — C++11 `[[…]]` attributes. The
//      AttributeList becomes a child of the DeclModifierList,
//      decorating the inner declaration. Semantics (per-attribute
//      effects) is intentionally not interpreted today.
//   `[extern, StringLit, Decl]` — the unbraced linkage specification
//      `extern "C" int f();`. The language string is absorbed as an
//      extra child right after the keyword, the same way the
//      conditional-explicit argument is. The braced
//      `extern "C" { … }` form is a different shape and folds to a
//      NamespaceDecl in the linkage-spec rule instead (#589).
class DeclModifierRule : public Rule {
public:
    std::string_view name() const override { return "decl-modifier"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TokenKw || k == NodeKind::AttributeList;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        // `Block` lets us absorb modifiers on function-local
        // declarations (e.g. `constexpr int x = 5;` inside `main`),
        // which previously stayed as raw `TokenKw` siblings of the
        // VarDecl. Without the wrapper, in-body `constexpr` locals
        // weren't visible as compile-time constants, so a
        // surrounding `static_assert` that reads them failed with
        // "access to uninitialised variable".
        //
        // `ParenGroup` is the init-statement of a `for` / `if` /
        // `switch` header (#1710): `for (constexpr int k = 2; ...)` —
        // its simple-declaration takes the same decl-specifiers as a
        // block-scope one, and without the wrapper the keyword stays a
        // raw TokenKw the header rules cannot place. Only the KEYWORD
        // form over a variable enters a ParenGroup (see `apply`): an
        // `[[...]]` before a declaration inside parentheses is a
        // parameter's attribute (param-list owns it), and a
        // decl-modifier keyword before a VarDecl in parentheses is
        // valid nowhere but an init-statement.
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            || k == NodeKind::Block
            || k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* m = peek(p, i);
        if (!m) return {};
        const bool m_is_attr = (m->kind == NodeKind::AttributeList);
        const bool m_is_kw = (m->kind == NodeKind::TokenKw
                               && is_decl_modifier_kw(m->keyword_id));
        if (!m_is_attr && !m_is_kw) return {};
        const bool in_parens = (p.kind == NodeKind::ParenGroup);
        if (in_parens && !m_is_kw) return {};

        // Detect `explicit ( expr )` conditional-explicit form. The
        // parenthesised expression sits immediately after the keyword
        // — either as ParenExpr (after paren-expr lifted the single
        // Expr) or as ParenGroup (still raw). `has_prefix_arg` covers
        // it and the linkage-specification language string below:
        // both sit at the same place (immediately after the keyword)
        // and become an extra child of the resulting list.
        bool has_prefix_arg = false;
        std::size_t cur = i + 1;
        if (m_is_kw && m->keyword_id == KeywordId::Explicit) {
            const Node* maybe_arg = peek(p, cur);
            if (maybe_arg
                && (maybe_arg->kind == NodeKind::ParenExpr
                     || maybe_arg->kind == NodeKind::ParenGroup)) {
                has_prefix_arg = true;
                ++cur;
            }
        }
        // `extern "C" <decl>` — without absorbing the string literal
        // the declaration never folds into the list and `extern` /
        // `"C"` are left as unreduced siblings, which reads to later
        // passes as "this region did not parse" (#712: it disabled
        // validate_redefinitions for the whole enclosing region).
        if (m_is_kw && m->keyword_id == KeywordId::Extern) {
            const Node* lang = peek(p, cur);
            if (lang && lang->kind == NodeKind::StringLit) {
                has_prefix_arg = true;
                ++cur;
            }
        }

        const Node* d = peek(p, cur);
        if (!d || !is_decl_kind(d->kind)) return {};
        // In an init-statement only a variable is declared.
        if (in_parens && d->kind != NodeKind::VarDecl
            && !is_modified_var_decl(d)) return {};

        // GNU's `aligned` on a variable is its `alignas`. That of a member stays in the list, where the layout reads it.
        if (m_is_attr && p.kind != NodeKind::ClassBody) {
            if (Node* const name = declared_variable_name(*p.children[cur])) {
                LayoutAttributes attributes;
                read_layout_attributes(*m, attributes);
                add_aligned_attributes(*name, attributes);
            }
        }

        // If the existing decl is already a modifier list, prepend onto
        // its children rather than nesting.
        if (d->kind == NodeKind::DeclModifierList) {
            auto rep = fresh(NodeKind::DeclModifierList, *m, *d);
            rep->children.push_back(std::move(p.children[i]));
            if (has_prefix_arg) {
                rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            }
            for (auto& c : p.children[cur]->children) {
                rep->children.push_back(std::move(c));
            }
            return {cur + 1 - i, std::move(rep)};
        }

        auto rep = fresh(NodeKind::DeclModifierList, *m, *d);
        rep->children.push_back(std::move(p.children[i]));
        if (has_prefix_arg) {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        }
        rep->children.push_back(std::move(p.children[cur]));
        return {cur + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_decl_modifier_rule() { return std::make_unique<DeclModifierRule>(); }
