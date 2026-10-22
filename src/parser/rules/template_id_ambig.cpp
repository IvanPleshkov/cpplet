#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[NameRef|QualifiedName, <, NameRef|literal|&id-expression, >,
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
        const Node* gt = peek(p, i, 3);
        const Node* tail = peek(p, i, 4);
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
        // Single simple-expression arg — the multi-arg / unambig-
        // type cases are handled by `template-id-typed`. Accept a
        // bare NameRef (`f<a>(b)`) or a bare literal
        // (`g<5>(x)` — non-type template-arg shape). #670: the
        // literal set has to cover every NTTP-capable literal kind,
        // not just IntegerLit — `g<true>()` was left as a raw
        // `Name < BoolLit > ParenGroup` token run, which downstream
        // reads as a comparison chain and silently answers 0.
        if (!arg) return {};
        // #743 — a NEGATIVE (or parenthesised) literal is the same
        // non-type-argument shape: `f<-3>()` / `f<(-3)>()` were left
        // as a raw `Name < UnaryOp > ParenGroup` run and lowered to a
        // Placeholder, while the class-template spelling `B<-3>::v`
        // already folded. Peel `+`/`-`/`~`/`!` and one level of
        // parentheses down to the literal before judging the shape.
        auto literal_core = [](const Node* a) -> const Node* {
            for (int hops = 0; a && hops < 3; ++hops) {
                if (a->kind == NodeKind::UnaryOp
                    && a->children.size() == 1 && a->children[0]
                    && (a->punct_id == PunctuatorId::Minus
                        || a->punct_id == PunctuatorId::Plus
                        || a->punct_id == PunctuatorId::Tilde
                        || a->punct_id == PunctuatorId::LogicalNot)) {
                    a = a->children[0].get();
                    continue;
                }
                if (a->kind == NodeKind::ParenExpr
                    && a->children.size() == 1 && a->children[0]) {
                    a = a->children[0].get();
                    continue;
                }
                break;
            }
            return a;
        };
        // #2055 — an ADDRESS-OF an id-expression is the other non-type
        // argument shape: `np<&g>(0)` (a pointer NTTP), `nt<&M::im>(m)`
        // (a pointer-to-member NTTP — [temp.arg.nontype]/1 spells it
        // exactly `&` qualified-id), `f<&ns::g>()`, and the
        // parenthesised `f<(&x)>()`. Without this arm the run stayed a
        // raw `Name < UnaryOp > ParenGroup` and `binary-op` folded it as
        // `np < (&g > ((0) != 2))`. Both readings are kept, as for a
        // bare NameRef, so the resolver still answers by looking `np`
        // up: `a < &b > (c)` over a non-template `a` stays relational.
        // Only `&` over a bare NameRef / QualifiedName qualifies —
        // `f<&a + 1>` and friends are not id-expression shapes.
        auto is_address_of_id = [](const Node* a) {
            if (a && a->kind == NodeKind::ParenExpr
                && a->children.size() == 1 && a->children[0]) {
                a = a->children[0].get();
            }
            if (!a || a->kind != NodeKind::UnaryOp
                || a->punct_id != PunctuatorId::Amp
                || a->children.size() != 1 || !a->children[0]) return false;
            NodeKind k = a->children[0]->kind;
            return k == NodeKind::NameRef || k == NodeKind::QualifiedName;
        };
        const bool addr_arg = is_address_of_id(arg);
        const Node* core = arg->kind == NodeKind::NameRef ? arg
                         : addr_arg                       ? arg
                                                          : literal_core(arg);
        if (!core) return {};
        if (!addr_arg && core->kind != NodeKind::NameRef
            && core->kind != NodeKind::IntegerLit
            && core->kind != NodeKind::BoolLit
            && core->kind != NodeKind::CharLit
            && core->kind != NodeKind::FloatLit
            && core->kind != NodeKind::NullPtrLit) return {};
        // A NameRef only as the BARE argument (`f<a>(b)`): `f<-a>(b)`
        // is as likely a comparison chain, keep today's reading.
        if (core != arg && core->kind == NodeKind::NameRef) return {};
        if (!is_punct(gt, PunctuatorId::Greater)) return {};
        if (!tail) return {};
        if (tail->kind != NodeKind::ParenGroup
            && tail->kind != NodeKind::ParenExpr) return {};

        // Build TemplateId(name, ArgList(arg)).
        auto template_id = fresh(NodeKind::TemplateId, *nm, *gt);
        template_id->children.push_back(deep_copy(*nm));
        auto t_args = fresh(NodeKind::TemplateArgList, *arg, *arg);
        t_args->children.push_back(deep_copy(*arg));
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
            return {index_alive_offset(p, i, 4) + 1 - i, std::move(call)};
        }

        auto inner_cmp = fresh(NodeKind::BinaryOp, *nm, *arg);
        inner_cmp->punct_id = PunctuatorId::Less;
        inner_cmp->children.push_back(deep_copy(*nm));
        inner_cmp->children.push_back(deep_copy(*arg));

        auto rhs_paren = fresh(NodeKind::ParenExpr, *tail, *tail);
        rhs_paren->children.push_back(deep_copy(*single_expr_for_alt1));

        auto outer_cmp = fresh(NodeKind::BinaryOp, *nm, *tail);
        outer_cmp->punct_id = PunctuatorId::Greater;
        outer_cmp->children.push_back(std::move(inner_cmp));
        outer_cmp->children.push_back(std::move(rhs_paren));

        auto amb = fresh(NodeKind::Ambiguous, *nm, *tail);
        // #2055 — this node occupies the slot of the CALL reading (a
        // postfix-expression): a tighter operator to its left or right
        // binds to the whole node. The resolver re-associates the
        // relational reading when it wins (resolver.cpp walk).
        amb->ambig_rel_chain = true;
        amb->children.push_back(std::move(call));
        amb->children.push_back(std::move(outer_cmp));
        return {index_alive_offset(p, i, 4) + 1 - i, std::move(amb)};
    }
};

}  // namespace

RulePtr make_template_id_ambig_rule() {
    return std::make_unique<TemplateIdAmbigRule>();
}
