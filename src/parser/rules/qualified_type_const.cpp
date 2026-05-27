#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Two forms, applied to both `const` and `volatile` qualifiers:
//   `[Keyword(const|volatile), Type]` → `QualifiedType(kw, T)`
//      (prefix form).
//   `[PointerType T, Keyword(const|volatile)]` → `QualifiedType(kw, T*)`
//      (suffix `T* const` / `T* volatile`).
// Prefix-qualifier fires above pointer-type / reference-type so they
// see the wrapped type as a Type. Suffix-qualifier fires after
// pointer-type has folded `T*`, attaching the trailing qualifier to
// the pointer. `volatile` is treated identically to `const` at the
// parser layer — cpplet's IR doesn't model the distinction, and the
// shared rule keeps `const volatile T` / `volatile const T` shapes
// folding regardless of qualifier order.
class QualifiedTypeConstRule : public Rule {
public:
    std::string_view name() const override { return "qualified-type-const"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw || k == NodeKind::PointerType || k == NodeKind::MemberPointerType; }
    bool accepts_first_keyword_id(KeywordId k) const override {
        return k == KeywordId::Const || k == KeywordId::Volatile;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenKw || is_type_kind(k); }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* a = peek(p, i);
        const Node* b = peek(p, i, 1);
        if (!a || !b) return {};
        auto is_cv_kw = [](const Node* n) {
            return is_kw(n, KeywordId::Const) || is_kw(n, KeywordId::Volatile);
        };
        // Prefix `const T` / `volatile T`.
        if (is_cv_kw(a) && is_type_kind(b->kind)) {
            // Guard against `T * const Name` shape: when prev sibling
            // is a bare `*` punctuator, the `const` is trailing
            // pointer-qualifier (handled by pointer-type), not a
            // prefix qualifier of the following NameRef-as-Type.
            if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Star)) {
                return {};
            }
            // Method-trailing pseudo-keyword guard: in
            // `R name() const override { ... }` (or `final`), the
            // `const` is the method's cv-qualifier and `override` /
            // `final` are trailing pseudo-keywords consumed by
            // func-def's trailer walk — NOT a type whose name happens
            // to be "override". Without this guard qualified-type-
            // const folds them into `QualifiedType<const>(NameRef
            // override)`, which the func-def matcher then doesn't
            // recognise as a trailer and the method declaration is
            // never folded. Resulting bug: virtual override breaks
            // because the IR collector sees raw tokens instead of a
            // FuncDef. Restricted to the case where the previous
            // sibling is a ParenGroup (the function's param-list) so
            // we don't break unusual but legal `const override`-typed
            // variable decls in other scopes.
            if (b->kind == NodeKind::NameRef
                && (b->text == "override" || b->text == "final")
                && i > 0
                && peek(p, i, -1)
                && peek(p, i, -1)->kind == NodeKind::ParenGroup) {
                return {};
            }
            // Guard against ordering issue with multi-component
            // qualified names: `const std::vector<T>` needs
            // qualified-name to fold `std :: vector` first; the same
            // applies to deeper nests (`const ns::sub::V` — the
            // existing 2-component QualifiedName must extend by one
            // more `:: V` before we wrap it). Defer when:
            //   * `b` is a bare NameRef followed by `::`, OR
            //   * `b` is already a QualifiedName followed by `::`.
            // In both cases, the qualified-name rule will run again
            // and produce the full QualifiedName before we wrap it.
            if ((b->kind == NodeKind::NameRef
                  || b->kind == NodeKind::QualifiedName)
                && is_punct(peek(p, i, 2), PunctuatorId::ScopeResolution)) {
                return {};
            }
            // Same idea for `const X<T>` and `const N::X<T>`: defer
            // when a `<` follows a NameRef/QualifiedName so template-
            // id-typed can fold the `< args >` into a TemplateId.
            if ((b->kind == NodeKind::NameRef
                  || b->kind == NodeKind::QualifiedName)
                && is_punct(peek(p, i, 2), PunctuatorId::Less)) {
                return {};
            }
            auto rep = fresh(NodeKind::QualifiedType, *a, *b);
            rep->keyword_id = a->keyword_id;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // Suffix `T* const` / `T* volatile` — only meaningful when
        // the leading type is a `PointerType` (or `MemberPointerType`).
        // Allowing it on arbitrary types would conflict with `T const`
        // (suffix-const on a class type), which we keep deferred for
        // now to avoid ambiguity with the prefix path.
        if (is_cv_kw(b)
            && (a->kind == NodeKind::PointerType
                 || a->kind == NodeKind::MemberPointerType)) {
            auto rep = fresh(NodeKind::QualifiedType, *a, *b);
            rep->keyword_id = b->keyword_id;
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
