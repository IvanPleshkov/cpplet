#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// C++17 class-template argument deduction guide:
//
//   template<class T, class U> Tmpl(T, U) -> Tmpl<T, U>;
//
// Parses as the following 4-sibling raw shape after the inner rules
// have run:
//
//   TemplateParamList(<T, U>)
//   CallExpr(NameRef Tmpl, ArgList(NameRef T, NameRef U))
//   TokenPunct(->)
//   ExprStmt(TemplateId(NameRef Tmpl, TemplateArgList(T, U)))
//
// The semicolon was consumed by `expr-stmt` wrapping the trailing
// TemplateId, so we don't see a separate punctuator at the tail.
//
// Folds into a `DeductionGuide` node:
//
//   DeductionGuide
//     TemplateParamList   // explicit template params
//     ArgList             // guide parameter types (NameRef T, NameRef U)
//     TemplateId          // result type spelled `Tmpl<T, U>`
//
// `apply_ctad` (semantics) walks the enclosing class template's
// guide list and matches against the user-call's args. The implicit
// "aggregate deduction candidate" generated for aggregate templates
// still lives in `apply_ctad`'s hardcoded single-array-field path —
// guides only add the explicit user-written form.
class DeductionGuideRule : public Rule {
public:
    std::string_view name() const override { return "deduction-guide"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TemplateParamList;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root || k == NodeKind::NamespaceBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* tpl = peek(p, i);
        if (!tpl || tpl->kind != NodeKind::TemplateParamList) return {};
        const Node* call = peek(p, i, 1);
        if (!call || call->kind != NodeKind::CallExpr
            || call->children.size() != 2) return {};
        const Node* callee = call->children[0].get();
        const Node* args = call->children[1].get();
        if (!callee || callee->kind != NodeKind::NameRef) return {};
        if (!args || args->kind != NodeKind::ArgList) return {};
        const Node* arrow = peek(p, i, 2);
        if (!is_punct(arrow, PunctuatorId::Arrow)) return {};
        const Node* tail = peek(p, i, 3);
        if (!tail) return {};
        // After `expr-stmt` wrapped the trailing `TemplateId;`, the
        // tail is `ExprStmt(TemplateId)`. Earlier in the rule sweep
        // it may still be a raw `TemplateId` followed by a `;`. Both
        // shapes are accepted.
        // Total sibling count to consume.
        // ExprStmt(TemplateId) shape: 4 slots (Tpl, Call, ->, ExprStmt).
        // Bare TemplateId + `;` shape: 5 slots.
        std::size_t consumed = 0;
        if (tail->kind == NodeKind::ExprStmt
            && tail->children.size() == 1
            && tail->children[0]
            && tail->children[0]->kind == NodeKind::TemplateId) {
            consumed = 4;
        } else if (tail->kind == NodeKind::TemplateId) {
            const Node* semi = peek(p, i, 4);
            if (!is_punct(semi, PunctuatorId::Semicolon)) return {};
            consumed = 5;
        } else {
            return {};
        }

        auto rep = fresh(NodeKind::DeductionGuide, *tpl, *tail);
        // Move TemplateParamList.
        rep->children.push_back(
            std::move(p.children[index_alive_offset(p, i, 0)]));
        // Move the CallExpr's ArgList — it becomes the guide's
        // parameter-type list (each child is a type-shape NameRef or
        // similar). The CallExpr's callee NameRef is implicit (it
        // must equal the result template-id's head, which we keep).
        Node& call_mut =
            *p.children[index_alive_offset(p, i, 1)];
        rep->children.push_back(std::move(call_mut.children[1]));
        // Move the result TemplateId. Tail's owning Node varies by
        // shape (ExprStmt wrapper or bare TemplateId).
        if (tail->kind == NodeKind::ExprStmt) {
            Node& es =
                *p.children[index_alive_offset(p, i, 3)];
            rep->children.push_back(std::move(es.children[0]));
        } else {
            rep->children.push_back(
                std::move(p.children[index_alive_offset(p, i, 3)]));
        }
        return {consumed, std::move(rep)};
    }
};

}  // namespace

RulePtr make_deduction_guide_rule() {
    return std::make_unique<DeductionGuideRule>();
}
