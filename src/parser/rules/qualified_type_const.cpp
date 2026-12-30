#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"
#include "parser/rules/intrinsic_names.h"

using namespace rules;

namespace {

// The operand at `i` stands in a requires-clause, which a cv-qualifier does not go on with ([temp.pre]/1): in
// `requires K<T> const T& f(const T&);` the declaration starts at `const`.
bool is_operand_of_requires_clause(const Node& p, std::size_t i, long at = 0) {
    const Node* const before = peek(p, i, at - 1);
    return is_kw(before, KeywordId::Requires) || is_punct(before, PunctuatorId::LogicalAnd)
        || is_punct(before, PunctuatorId::LogicalOr);
}

// Two forms, applied to both `const` and `volatile` qualifiers:
//   `[Keyword(const|volatile), Type]` → `QualifiedType(kw, T)`
//      (prefix form).
//   `[Type T, Keyword(const|volatile)]` → `QualifiedType(kw, T)`
//      (suffix / "east const" form: `T const`, `T* const`, `T const&`).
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
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw || is_type_kind(k); }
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
            // The left-context guards below look at what precedes the
            // WHOLE cv-qualifier-seq `a` ends, not at `a`'s immediate
            // neighbour (#2806): a seq is one unit ([dcl.decl.general]/4,
            // [dcl.type.general]), so in `int *const volatile p` the
            // `volatile` stands where the `const` does — after a `*` —
            // and in `W<int> const volatile s` after a `>`. Testing the
            // neighbour alone saw a cv keyword, folded `volatile p` into
            // a type and dropped the declaration.
            long lk = -1;
            while (is_cv_kw(peek(p, i, lk))) --lk;
            const Node* left = peek(p, i, lk);
            // Guard against `T * const Name` shape: when the seq follows
            // a bare `*` punctuator, the `const` is trailing
            // pointer-qualifier (handled by pointer-type), not a
            // prefix qualifier of the following NameRef-as-Type.
            if (is_punct(left, PunctuatorId::Star)) {
                return {};
            }
            // East-cv guard: in `int const y` / `int volatile y` the
            // qualifier belongs to the type on its LEFT, not to the name
            // on its right. The prefix path would otherwise fold
            // `const y` into `QualifiedType(const, NameRef y)` — a type
            // where the declarator name should be — and the whole
            // declaration is dropped (#488/#520). Defer to the suffix
            // path below, which fires one position earlier on
            // `[int, const]`. A cv-qualifier can never legally follow a
            // complete type without qualifying it, so the deferral needs
            // no further context.
            if (left && is_type_kind(left->kind) && !is_operand_of_requires_clause(p, i, lk)) {
                return {};
            }
            // #3095 — the same type to our left, not folded yet:
            // `decltype(q) const d` waits for `decltype-expr` (it ranks
            // below us), and the cv-qualifier then applies to that type
            // ([dcl.type.general]/2) — never a prefix of the declarator
            // name `d`, which as `const d` lost the declaration.
            if (left && left->kind == NodeKind::ParenGroup
                && is_kw(peek(p, i, lk - 1), KeywordId::Decltype)) {
                return {};
            }
            // #1858 — the same deferral after a class-specifier: in
            // `struct D : B { … } const d{…};` the cv-qualifier-seq
            // continues the decl-specifier-seq the class-specifier
            // opened, and `d` is the declarator. Folded here,
            // `QualifiedType(const, d)` sat where class-decl looks for
            // the declarator name and the declaration was dropped (the
            // shapes the before-compose split cannot read — a base
            // clause — reach class-decl only after this pass).
            // #3118 — past any other decl-specifier keyword too: in
            // `struct E : B { … } static const es{…};` the `static`
            // continues the same decl-specifier-seq.
            long sk = lk;
            while (is_declarator_specifier_kw(peek(p, i, sk))
                   || is_kw(peek(p, i, sk), KeywordId::Typedef)) {
                --sk;
            }
            const Node* spec_left = peek(p, i, sk);
            if (spec_left && spec_left->kind == NodeKind::ClassBody) {
                return {};
            }
            // #3118 — and after an enum-specifier, whose body is a
            // `Block`: `enum E { A } const e1 = A;`. Only a Block that
            // an `enum` head opens — after a compound statement
            // (`if (c) { } const int x = 1;`) a cv-qualifier starts the
            // next declaration's decl-specifier-seq.
            if (spec_left && spec_left->kind == NodeKind::Block) {
                for (long k = sk - 1;; --k) {
                    const Node* h = peek(p, i, k);
                    if (!h) break;
                    if (is_kw(h, KeywordId::Enum)) return {};
                    if (h->kind == NodeKind::NameRef
                        || h->kind == NodeKind::QualifiedName
                        || h->kind == NodeKind::TemplateId
                        || h->kind == NodeKind::BuiltinType
                        || is_kw(h, KeywordId::Class)
                        || is_kw(h, KeywordId::Struct)
                        || is_punct(h, PunctuatorId::Colon)
                        || is_punct(h, PunctuatorId::ScopeResolution)) {
                        continue;
                    }
                    break;
                }
            }
            // Same guard, one fold earlier: a template-id head that
            // hasn't composed yet presents a bare `>` on the left, not
            // a type (#699). In `void f(S<int> const s)` the run is
            // still `S < int > const s` when this rule reaches
            // `const`, so the east-cv test above sees a punctuator and
            // the prefix path folds `const s` — declarator name as a
            // type, whole declaration dropped. The `&` / `*` spellings
            // escaped it only because their suffix punctuator isn't a
            // type either. Defer while a closing angle sits immediately
            // left; template-id-typed (or template-param-list, for
            // `template <class T> const T v = ...`) absorbs it and the
            // restart-zero composer loop re-runs us on the completed
            // `[TemplateId, const]`, where the suffix path fires. A
            // cv-qualifier can never legally follow a `>` in an
            // expression, so the deferral needs no further context.
            // #2164 — except a `>` that closes a template-HEAD the
            // skeleton could not fold (a default that still needs the
            // expression rules, `template<class T, int N = sizeof(T)>
            // const T& f(const T& t)`): no later fold turns it into a
            // type, and a cv-qualifier there is the prefix of the
            // declaration's type.
            if ((is_punct(left, PunctuatorId::Greater)
                 || is_punct(left, PunctuatorId::RightShift))
                && !angle::closes_template_head(
                       p, index_alive_offset(p, i, lk))) {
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
                && left
                && left->kind == NodeKind::ParenGroup) {
                return {};
            }
            // #2873 — `const __underlying_type(S)`: the NameRef is an
            // intrinsic's callee, not a type name. Wrapping it now
            // strands its call paren, which `func-type-template-arg`
            // then read as a function type's parameter list. Defer until
            // `func-call` / `underlying-type-intrinsic` have turned the
            // call into the type-shaped node this rule then qualifies.
            if (b->kind == NodeKind::NameRef
                && is_intrinsic_callee_name(b->text)) {
                const Node* call_paren = peek(p, i, 2);
                if (call_paren
                    && (call_paren->kind == NodeKind::ParenGroup
                        || call_paren->kind == NodeKind::ParenExpr)) {
                    return {};
                }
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
                  || b->kind == NodeKind::QualifiedName
                  || b->kind == NodeKind::TemplateId
                  || b->kind == NodeKind::DecltypeExpr)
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
        // Suffix ("east") qualifier, `const` and `volatile` alike, on
        // ANY type — the ubiquitous `int const&`, `T const*`,
        // `int const x` spellings (#488) and their `volatile`
        // counterparts (`int volatile x`, `const T* volatile`, #520).
        // The prefix path above defers whenever a type sits to the left
        // of a cv-qualifier, so the two branches partition the
        // `[Type, cv]` shape and neither can starve the other.
        if (is_cv_kw(b) && is_type_kind(a->kind)) {
            // A `const` can be the *method* cv-qualifier rather than a
            // type suffix — but that shape is `[ParamList/ParenGroup,
            // const]`, never `[Type, const]`, so no guard is needed
            // here. What DOES need excluding is a `FunctionType` built
            // by func-pointer-type: `R (*f)(A) const` is not valid C++,
            // and a member function's trailing const must stay a loose
            // sibling for func-def's trailer walk to find.
            if (a->kind == NodeKind::FunctionType || is_operand_of_requires_clause(p, i)) return {};
            // Mirror of the prefix path's qualified-name defer, on the
            // LEFT side (#598): in `N::T const&` the run is still
            // `N :: T const` when this rule reaches `T` — folding
            // `[T, const]` here strands `N ::` and drops the whole
            // declaration. Defer while a `::` sits immediately left of
            // the type head; qualified-name will absorb it (including
            // the deeper `ns::sub::V const` nest and the templated
            // `N::X<T> const` head, which both pass through this
            // intermediate shape) and the suffix fold then fires on the
            // completed QualifiedName.
            if (i > 0
                && is_punct(peek(p, i, -1), PunctuatorId::ScopeResolution)) {
                return {};
            }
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
