#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Two forms:
//   `[Keyword(const), Type]` → `QualifiedType(const, T)` (prefix form).
//   `[PointerType T, Keyword(const)]` → `QualifiedType(const, T*)`
//      (suffix `T* const` — a const pointer to non-const T).
// Prefix-const fires above pointer-type / reference-type so they see
// the wrapped type as a Type. Suffix-const fires after pointer-type
// has folded `T*`, attaching the trailing `const` to the pointer.
class QualifiedTypeConstRule : public Rule {
public:
    std::string_view name() const override { return "qualified-type-const"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw || k == NodeKind::PointerType || k == NodeKind::MemberPointerType; }
    bool accepts_first_keyword_id(KeywordId k) const override { return k == KeywordId::Const; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenKw || is_type_kind(k); }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* a = peek(p, i);
        const Node* b = peek_alive_offset(p, i, 1);
        if (!a || !b) return {};
        // Prefix `const T`.
        if (is_kw(a, KeywordId::Const) && is_type_kind(b->kind)) {
            // Guard against `T * const Name` shape: when prev sibling
            // is a bare `*` punctuator, the `const` is trailing
            // pointer-qualifier (handled by pointer-type), not a
            // prefix qualifier of the following NameRef-as-Type.
            if (i > 0 && is_punct(peek_alive_offset(p, i, -1), PunctuatorId::Star)) {
                return {};
            }
            // Guard against `const std::vector<T>` ordering issue:
            // qualified-name needs to fold `std :: vector` first.
            // If the bare-Type next-slot is a NameRef followed by `::`,
            // wait for qualified-name to produce a QualifiedName before
            // wrapping it in QualifiedType.
            if (b->kind == NodeKind::NameRef
                && is_punct(peek_alive_offset(p, i, 2), PunctuatorId::ScopeResolution)) {
                return {};
            }
            // Same idea for `const X<T>` and `const N::X<T>`: defer
            // when a `<` follows a NameRef/QualifiedName so template-
            // id-typed can fold the `< args >` into a TemplateId.
            if ((b->kind == NodeKind::NameRef
                  || b->kind == NodeKind::QualifiedName)
                && is_punct(peek_alive_offset(p, i, 2), PunctuatorId::Less)) {
                return {};
            }
            auto rep = fresh(NodeKind::QualifiedType, *a, *b);
            rep->keyword_id = KeywordId::Const;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // Suffix `T* const` — only meaningful when the leading type is
        // a `PointerType` (or `MemberPointerType`). Allowing it on
        // arbitrary types would conflict with `T const` (suffix-const
        // on a class type), which we keep deferred for now to avoid
        // ambiguity with the prefix path.
        if (is_kw(b, KeywordId::Const)
            && (a->kind == NodeKind::PointerType
                 || a->kind == NodeKind::MemberPointerType)) {
            auto rep = fresh(NodeKind::QualifiedType, *a, *b);
            rep->keyword_id = KeywordId::Const;
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_qualified_type_const_rule() {
    return std::make_unique<QualifiedTypeConstRule>();
}
