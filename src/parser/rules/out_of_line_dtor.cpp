#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef|QualifiedName|TemplateId, ::, ~, NameRef, ParenGroup, Block]`
// at decl scope → OutOfLineDtorDef. Children = (Qualifier, NameRef, Block,
// [NoexceptSpec], [RequiresClause]).
//
// The `TemplateId` qualifier is the out-of-line destructor of a class
// TEMPLATE — `template <class T> C<T>::~C() { … }`. It reaches the same
// shape as the plain form, only with `C<T>` where the plain form has a
// bare `C`, and with a `TemplateParamList` sibling to its left that
// `template-decl` folds over the result afterwards.
//
// The `~` between the qualifier and the dtor name prevents the
// qualified-name rule from folding `Foo::~Foo` into a QualifiedName, and
// `func-def` won't match either because the head isn't a Type — it's a
// bare NameRef/QualifiedName followed by `::`, which is the
// out-of-line member shape.
class OutOfLineDtorDefRule : public Rule {
public:
    std::string_view name() const override { return "out-of-line-dtor-def"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody; }
    // `QualifiedName` is the namespace-qualified form `N::C::~C()`:
    // `apply` has always accepted it, but leaving it out of the
    // dispatch filter meant the driver never offered the rule that
    // start position, so the definition stayed unfolded at Root and
    // the destructor silently never ran.
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef || k == NodeKind::TemplateId
               || k == NodeKind::QualifiedName;
    }
    // The longest form that folds piece by piece: `A :: ~ A () noexcept (…)
    // requires a && b && c = default ;` ends at offset 15 (#1053, #3365).
    std::size_t lookforward() const override { return 16; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* q = peek(p, i);
        const Node* colon = peek(p, i, 1);
        const Node* tilde = peek(p, i, 2);
        const Node* n = peek(p, i, 3);
        const Node* pg = peek(p, i, 4);
        if (!q || (q->kind != NodeKind::NameRef
                   && q->kind != NodeKind::QualifiedName
                   && q->kind != NodeKind::TemplateId)) return {};
        if (!is_punct(colon, PunctuatorId::ScopeResolution)) return {};
        if (!is_punct(tilde, PunctuatorId::Tilde)) return {};
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_func_param_paren(pg)) return {};
        // Optional `noexcept` / `throw(...)` exception spec between
        // `)` and the body. Function-try-blocks are legal here too.
        std::size_t body_idx = index_alive_offset(p, i, 5);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        bool spec_noexcept = false;
        NodePtr exception_condition;
        body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept,
                                         &exception_condition);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        // The requires-clause of a prospective destructor, `C<T>::~C()
        // requires A<T> { … }` (#3365): the scan / take pair of dtor-def;
        // the clause is attached last.
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_last_idx = SIZE_MAX;
        if (is_kw(p.children[body_idx].get(), KeywordId::Requires)) {
            const std::size_t last = scan_requires_clause(p, body_idx);
            if (last == static_cast<std::size_t>(-1)) return {};
            req_kw_idx = body_idx;
            req_last_idx = last;
            body_idx = index_alive_offset(p, last, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return {};
        }
        const Node* b = p.children[body_idx].get();
        if (!b) return {};
        // #1053 — `A::~A() = default;` wears `= default ;` where every
        // other out-of-line destructor wears a Block. Fold it to the
        // same OutOfLineDtorDef with an EMPTY Block and the flag, so
        // the definition stops stranding as loose siblings at Root and
        // `collect_out_of_line_destructor` can bind it.
        std::size_t defaulted_semi = static_cast<std::size_t>(-1);
        if (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt) {
            defaulted_semi = match_defaulted_tail(p, body_idx);
            if (defaulted_semi == static_cast<std::size_t>(-1)) return {};
        }
        const bool is_defaulted =
            (defaulted_semi != static_cast<std::size_t>(-1));
        const Node& end_node =
            is_defaulted ? *p.children[defaulted_semi] : *b;

        auto rep = fresh(NodeKind::OutOfLineDtorDef, *q, end_node);
        rep->is_noexcept = spec_noexcept;
        rep->is_defaulted = is_defaulted;
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
        rep->children.push_back(is_defaulted
            ? fresh(NodeKind::Block, end_node, end_node)
            : std::move(p.children[body_idx]));
        // After the body: consumers read the body at children[2].
        if (exception_condition) rep->children.push_back(std::move(exception_condition));
        if (req_kw_idx != SIZE_MAX) {
            rep->children.push_back(
                take_requires_clause(p, req_kw_idx, req_last_idx));
        }
        return {(is_defaulted ? defaulted_semi : body_idx) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_out_of_line_dtor_rule() {
    return std::make_unique<OutOfLineDtorDefRule>();
}
