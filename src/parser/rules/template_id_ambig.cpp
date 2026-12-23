#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef|QualifiedName, <, expression-arguments, >,
//   ParenGroup-or-ParenExpr]`
// → `Ambiguous { CallExpr(TemplateId, ArgList), BinaryOpChain }`.
//
// This is the genuinely ambiguous case: `f<a>(b)` could be a
// template call (if `f` names a template) or `((f < a) > (b))` (if
// `f` names a value). Both interpretations survive as fully-formed
// subtrees. The resolver picks one by looking up `f`.
//
// When the binary-op-chain interpretation isn't syntactically
// constructable (empty parens, multi-arg parens, ArgList shape),
// we collapse to the template-call interpretation directly — there's
// no real ambiguity.
class TemplateIdAmbigRule : public Rule {
public:
    std::string_view name() const override { return "template-id-ambig"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::NameRef || k == NodeKind::QualifiedName;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Less; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* nm = peek(p, i);
        const Node* lt = peek(p, i, 1);
        const Node* arg = peek(p, i, 2);
        std::vector<const Node*> args;
        int end_delta = 2;
        while (const Node* a = peek(p, i, end_delta)) {
            args.push_back(a);
            ++end_delta;
            if (!is_punct(peek(p, i, end_delta), PunctuatorId::Comma)) break;
            ++end_delta;
        }
        const Node* gt = peek(p, i, end_delta);
        const Node* tail = peek(p, i, end_delta + 1);
        if (!nm) return {};
        if (nm->kind != NodeKind::NameRef
            && nm->kind != NodeKind::QualifiedName) return {};
        if (!is_punct(lt, PunctuatorId::Less)) return {};
        // #1223 — right after `operator` the name is a CONVERSION-TYPE-
        // ID ([class.conv.fct]/1), never an expression: `operator
        // W<3>()` / `operator W<N>()` is the declarator of a conversion
        // function, and folding `W<3>()` into a call here left the
        // whole member as raw ClassBody tokens (no conversion function
        // at all; `W<3> r = s;` read the bitwise image of `s`). Decline
        // so `template-id-typed` folds the bare TemplateId and
        // `operator-name` claims it — the path a TYPE argument
        // (`operator W<int>()`, #1217) already takes.
        if (is_kw(peek_prev_alive(p, i), KeywordId::Operator)) return {};
        // A type argument proves the template reading in the typed rule.
        // Expression arguments (including comma-separated ones) need lookup.
        if (args.empty()) return {};
        for (const Node* a : args) {
            if (!is_expr_kind(a->kind)) return {};
        }
        if (!is_punct(gt, PunctuatorId::Greater)) return {};
        if (!tail) return {};
        if (tail->kind != NodeKind::ParenGroup
            && tail->kind != NodeKind::ParenExpr) return {};

        // Build TemplateId(name, ArgList(arg)).
        auto template_id = fresh(NodeKind::TemplateId, *nm, *gt);
        template_id->children.push_back(deep_copy(*nm));
        auto t_args = fresh(NodeKind::TemplateArgList, *arg, *arg);
        for (const Node* a : args) t_args->children.push_back(deep_copy(*a));
        template_id->children.push_back(std::move(t_args));

        // Build call's ArgList from the tail.
        auto call_args = fresh(NodeKind::ArgList, *tail, *tail);
        bool tail_is_single_expr = false;       // can we form alt 1?
        const Node* single_expr_for_alt1 = nullptr;
        if (tail->kind == NodeKind::ParenExpr) {
            call_args->children.push_back(deep_copy(*tail->children[0]));
            tail_is_single_expr = true;
            single_expr_for_alt1 = tail->children[0].get();
        } else {  // ParenGroup
            if (tail->children.empty()) {
                // `f<a>()` — empty args.
            } else if (tail->children.size() == 1
                       && tail->children[0]->kind == NodeKind::ArgList) {
                for (const auto& a : tail->children[0]->children) {
                    call_args->children.push_back(deep_copy(*a));
                }
            } else if (tail->children.size() == 1
                       && is_expr_kind(tail->children[0]->kind)) {
                call_args->children.push_back(deep_copy(*tail->children[0]));
                tail_is_single_expr = true;
                single_expr_for_alt1 = tail->children[0].get();
            } else {
                // Doesn't fit any expected shape — bail.
                return {};
            }
        }

        auto call = fresh(NodeKind::CallExpr, *nm, *tail);
        call->children.push_back(std::move(template_id));
        call->children.push_back(std::move(call_args));

        // Build alt 1: BinaryOp(>, BinaryOp(<, name, arg), tail-as-PE).
        // Only viable when tail wraps a single Expr — otherwise the
        // RHS of `>` has no valid form (empty parens, ArgList shape).
        // In those cases the only sensible parse is the template-
        // call interpretation; emit it directly (no Ambiguous).
        if (!tail_is_single_expr) {
            return {index_alive_offset(p, i, end_delta + 1) + 1 - i, std::move(call)};
        }

        auto inner_cmp = fresh(NodeKind::BinaryOp, *nm, *arg);
        inner_cmp->punct_id = PunctuatorId::Less;
        inner_cmp->children.push_back(deep_copy(*nm));
        inner_cmp->children.push_back(deep_copy(*arg));

        auto rhs_paren = fresh(NodeKind::ParenExpr, *tail, *tail);
        rhs_paren->children.push_back(deep_copy(*single_expr_for_alt1));

        auto outer_cmp = fresh(NodeKind::BinaryOp, *nm, *tail);
        outer_cmp->punct_id = PunctuatorId::Greater;
        if (args.size() == 1) {
            outer_cmp->children.push_back(std::move(inner_cmp));
        } else {
            outer_cmp->children.push_back(deep_copy(*args.back()));
        }
        outer_cmp->children.push_back(std::move(rhs_paren));

        NodePtr comparison = std::move(outer_cmp);
        // `i < 8 ? a : b > (c)`: the comparisons are inside the conditional,
        // the first in its condition, the second in its last operand.
        if (args.size() == 1 && arg->kind == NodeKind::TernaryExpr && arg->children.size() == 3) {
            NodePtr conditional = std::move(comparison->children[0]->children[1]);
            comparison->children[0]->children[1] = std::move(conditional->children[0]);
            conditional->children[0] = std::move(comparison->children[0]);
            Node* inner = conditional.get();
            while (inner->children[2]->kind == NodeKind::TernaryExpr && inner->children[2]->children.size() == 3)
                inner = inner->children[2].get();
            comparison->children[0] = std::move(inner->children[2]);
            inner->children[2] = std::move(comparison);
            comparison = std::move(conditional);
        }
        if (args.size() > 1) {
            auto comma = fresh(NodeKind::CommaExpr, *nm, *tail);
            comma->children.push_back(std::move(inner_cmp));
            for (std::size_t k = 1; k + 1 < args.size(); ++k)
                comma->children.push_back(deep_copy(*args[k]));
            comma->children.push_back(std::move(comparison));
            comparison = std::move(comma);
        }
        auto amb = fresh(NodeKind::Ambiguous, *nm, *tail);
        // #2055 — this node occupies the slot of the CALL reading (a
        // postfix-expression): a tighter operator to its left or right
        // binds to the whole node. The resolver re-associates the
        // relational reading when it wins (resolver.cpp walk).
        amb->ambig_rel_chain = true;
        amb->children.push_back(std::move(call));
        amb->children.push_back(std::move(comparison));
        return {index_alive_offset(p, i, end_delta + 1) + 1 - i, std::move(amb)};
    }
};

}  // namespace

RulePtr make_template_id_ambig_rule() {
    return std::make_unique<TemplateIdAmbigRule>();
}
