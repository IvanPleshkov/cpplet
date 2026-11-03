#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef|QualifiedName, ::, NameRef]` → `QualifiedName`. Builds
// left-to-right: `a::b::c` reduces in two passes, first folding `a::b`
// into a QualifiedName, then appending `c`. The output is syntactic
// only — whether the parts name namespaces, types, values, or members
// is decided by lookup later.
class QualifiedNameRule : public Rule {
public:
    std::string_view name() const override { return "qualified-name"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef
            || k == NodeKind::QualifiedName
            // `Tmpl<args>::member` — a template-id appearing as the
            // nested-name-specifier's left side. Common in variable-
            // template initializers (`is_class<T>::value`) and
            // dependent member access (`Container<U>::iterator`).
            || k == NodeKind::TemplateId
            || k == NodeKind::DecltypeExpr
            // C++26 reflection: `[: r :]::member` — splicer at the
            // head of a nested-name-specifier. `fold_splicer`
            // rewrites the inner SpliceExpr to a NameRef-of-entity
            // later, leaving the QualifiedName shape intact.
            || k == NodeKind::SpliceExpr;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::ScopeResolution; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* sep = peek(p, i, 1);
        const Node* rhs = peek(p, i, 2);
        if (!lhs) return {};
        if (lhs->kind != NodeKind::NameRef
            && lhs->kind != NodeKind::QualifiedName
            && lhs->kind != NodeKind::TemplateId
            && lhs->kind != NodeKind::DecltypeExpr
            && lhs->kind != NodeKind::SpliceExpr) return {};
        if (!is_punct(sep, PunctuatorId::ScopeResolution)) return {};
        // Standard `[lhs, ::, NameRef]` fold OR the multi-segment
        // shape `[lhs, ::, QualifiedName(...)]` /
        // `[lhs, ::, TemplateId(...)]` that arises when the right
        // tail already folded on its own — e.g.
        // `T::template rebind<U>::other` collapses bottom-up to
        // `T :: QualifiedName(TemplateId(rebind, U), NameRef other)`
        // after the template-disambiguator strips the `template`
        // keyword. Without this branch the outer `T :: …` couldn't
        // close and downstream uses (using-alias, typename-prefix)
        // failed to recognise a type slot.
        if (!rhs) return {};
        // `head :: f(args)` where func-call already folded the member
        // call before qualified-name could combine `head::f`. This
        // happens when `head` is a late-folding template-id with a
        // dependent arithmetic arg (`getter<I-1, T...>::get(t.tail)`,
        // `Sum<I-1>::f()`): the `f(args)` lands as a CallExpr while the
        // `::` is still stranded. Rebuild as
        // `CallExpr(QualifiedName(head…, f), args)` so the call carries
        // its qualification instead of resolving to an unqualified `f`.
        if (rhs->kind == NodeKind::CallExpr
            && rhs->children.size() == 2
            && rhs->children[0]
            && (rhs->children[0]->kind == NodeKind::NameRef
                || rhs->children[0]->kind == NodeKind::TemplateId)) {
            const std::size_t rhs_idx = index_alive_offset(p, i, 2);
            auto call_owned = std::move(p.children[rhs_idx]);
            auto qname = fresh(NodeKind::QualifiedName, *lhs, *call_owned);
            if (lhs->kind == NodeKind::QualifiedName) {
                for (auto& part : p.children[i]->children) {
                    qname->children.push_back(std::move(part));
                }
            } else {
                qname->children.push_back(std::move(p.children[i]));
            }
            qname->children.push_back(std::move(call_owned->children[0]));
            auto rep = fresh(NodeKind::CallExpr, *qname, *call_owned);
            rep->children.push_back(std::move(qname));
            rep->children.push_back(std::move(call_owned->children[1]));
            return {rhs_idx + 1 - i, std::move(rep)};
        }
        const bool rhs_is_name = rhs->kind == NodeKind::NameRef;
        const bool rhs_is_qname = rhs->kind == NodeKind::QualifiedName;
        const bool rhs_is_tid   = rhs->kind == NodeKind::TemplateId;
        // `C::operator+=` — the qualified name of an out-of-line
        // operator definition (`C& C::operator+=(int) { … }`) or of a
        // member using-declaration (`using Base::operator=;`). The
        // OperatorName folded on its own; without this branch the
        // `::` stays stranded and func-def never sees a name, so the
        // definition never splices onto its in-class declaration and
        // the operator runs bodyless. #552.
        const bool rhs_is_op    = rhs->kind == NodeKind::OperatorName;
        if (!rhs_is_name && !rhs_is_qname && !rhs_is_tid && !rhs_is_op) return {};

        auto rep = fresh(NodeKind::QualifiedName, *lhs, *rhs);
        if (lhs->kind == NodeKind::QualifiedName) {
            for (auto& part : p.children[i]->children) {
                rep->children.push_back(std::move(part));
            }
        } else {
            rep->children.push_back(std::move(p.children[i]));
        }
        if (rhs_is_qname) {
            for (auto& part :
                    p.children[index_alive_offset(p, i, 2)]->children) {
                rep->children.push_back(std::move(part));
            }
        } else {
            rep->children.push_back(
                std::move(p.children[index_alive_offset(p, i, 2)]));
        }
        // A member template-id has the same shape regardless of which
        // side finished first: TemplateId(QualifiedName(head, member),
        // args). In particular a late decltype head must not leave a
        // different tree from the ordinary X<T>::member<U> spelling.
        Node* last = rep->children.back().get();
        if (last && last->kind == NodeKind::TemplateId
            && last->children.size() == 2 && last->children[0]
            && last->children[0]->kind == NodeKind::NameRef) {
            NodePtr tid = std::move(rep->children.back());
            rep->children.back() = std::move(tid->children[0]);
            tid->start_loc = rep->start_loc;
            tid->children[0] = std::move(rep);
            rep = std::move(tid);
        }
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_qualified_name_rule() { return std::make_unique<QualifiedNameRule>(); }
