#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `typename Type` — strip the disambiguating `typename` keyword when
// the next sibling is already a type-shape node. cpplet's parser
// types resolve structurally so the keyword has no semantic effect
// in cpplet's pipeline. Recognising it explicitly lets `typename
// T::name` appear in arg-list / template-arg positions where bare
// `T::name` already works.
//
// Restricted to contexts where stripping is unambiguous: inside
// a `ParenGroup` (function-call arg), `ArgList` (already-folded
// arg list), `BracketGroup`, or after a punct that opens a new
// expression slot (`,` / `=` / `(` / `[`).
class TypenamePrefixRule : public Rule {
public:
    std::string_view name() const override { return "typename-prefix"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TokenKw;
    }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Typename;
    }
    std::size_t lookforward() const override { return 1; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        const Node* t = peek(p, i, 1);
        if (!is_kw(k, KeywordId::Typename)) return {};
        if (!t || !is_type_kind(t->kind)) return {};

        // Limit the contexts to avoid clashing with template-param
        // `typename T` (where the keyword introduces a template type
        // parameter, not a disambiguator) or `typename` followed by a
        // splice expression (handled by `typename-splice`).
        // `Block` parent is excluded — a requires-body is Block-shaped
        // and a leading `typename T::nested;` there is a *type
        // requirement* (`[TokenKw typename, ExprStmt(Type)]`) that
        // `eval_requires_expr` reads as a unit. Stripping the
        // keyword would collapse it to a bare simple-requirement.
        //
        // Exception: in a function-body Block, `typename X::Y name`
        // is a var-decl, not a type-requirement. Recognise this by
        // requiring the slot after the Type to be a NameRef (the
        // declarator name) — type-requirements are followed by a
        // terminator instead.
        const bool in_block_var_decl =
            p.kind == NodeKind::Block
            && peek(p, i, 2)
            && peek(p, i, 2)->kind == NodeKind::NameRef;
        if (p.kind != NodeKind::ParenGroup
            && p.kind != NodeKind::BracketGroup
            && p.kind != NodeKind::ArgList
            && p.kind != NodeKind::TemplateArgList
            && !in_block_var_decl) {
            return {};
        }
        if (i > 0 && !in_block_var_decl) {
            const Node* prev = peek(p, i, -1);
            // Allow only when prev is a separator that introduces a
            // new arg slot, OR a cv-qualifier token that prefixes a
            // type slot (`const typename T::name`), OR the typename
            // is at position 0. The cv-qualifier case is needed for
            // param lists like `(const typename Container::value_type&
            // v)` — without it, `typename` stays as a raw TokenKw
            // child and the surrounding ParenGroup never folds into
            // a ParamList.
            const bool ok_prev =
                !prev
                || is_punct(prev, PunctuatorId::Comma)
                || is_punct(prev, PunctuatorId::Assign)
                || is_punct(prev, PunctuatorId::LeftParen)
                || is_punct(prev, PunctuatorId::LeftBracket)
                || is_punct(prev, PunctuatorId::Semicolon)
                || is_kw(prev, KeywordId::Const)
                || is_kw(prev, KeywordId::Volatile);
            if (!ok_prev) return {};
        }

        // Hand the type node through verbatim — replace the
        // 2-slot `[typename, T]` window with just T.
        const std::size_t kw_idx = index_alive_offset(p, i, 0);
        const std::size_t t_idx = index_alive_offset(p, i, 1);
        auto type_owned = std::move(p.children[t_idx]);
        return {t_idx - kw_idx + 1, std::move(type_owned)};
    }
};

}  // namespace

RulePtr make_typename_prefix_rule() {
    return std::make_unique<TypenamePrefixRule>();
}
