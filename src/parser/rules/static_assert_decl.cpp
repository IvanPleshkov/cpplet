#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `static_assert ( cond [ , msg ] ) ;` → StaticAssertDecl(cond[, msg]).
// Two shapes after paren-expr / arg-list have folded the operand(s):
//   `[static_assert, ParenExpr(cond), ;]`            — single arg
//   `[static_assert, ParenGroup{ArgList(cond,msg)}, ;]` — two args
//
// C14 / P2741 — the message slot accepts any expression, not just a
// StringLit. cpplet keeps the StringLit fast-path (compile-time text
// extracted directly off the AST) and lowers any other expression to
// IR; `evaluate_static_asserts` evaluates the IR via the backend and
// decodes the resulting `std::string`-shaped Value back to bytes.
class StaticAssertDeclRule : public Rule {
public:
    std::string_view name() const override { return "static-assert-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::StaticAssert; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            || k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::StaticAssert)) return {};
        const Node* arg = peek(p, i, 1);
        const Node* term = peek(p, i, 2);
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};
        if (!arg) return {};

        auto rep = fresh(NodeKind::StaticAssertDecl, *k, *term);
        if (arg->kind == NodeKind::ParenExpr
            && arg->children.size() == 1) {
            Node& inner = *arg->children[0];
            // Two-arg form: comma-expr folded ArgList → CommaExpr → ParenExpr.
            // C14 / P2741 — message expression need not be a StringLit.
            if (inner.kind == NodeKind::CommaExpr
                && inner.children.size() == 2
                && is_expr_kind(inner.children[0]->kind)
                && is_expr_kind(inner.children[1]->kind)) {
                rep->children.push_back(std::move(inner.children[0]));
                rep->children.push_back(std::move(inner.children[1]));
                return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
            }
            if (is_expr_kind(inner.kind)) {
                rep->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
                return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
            }
        }
        if (arg->kind == NodeKind::ParenGroup
            && arg->children.size() == 1
            && arg->children[0]->kind == NodeKind::ArgList) {
            auto& al = *arg->children[0];
            if (al.children.size() != 2) return {};
            if (!is_expr_kind(al.children[0]->kind)) return {};
            // C14 / P2741 — accept any expression as the message.
            if (!is_expr_kind(al.children[1]->kind)) return {};
            rep->children.push_back(std::move(al.children[0]));
            rep->children.push_back(std::move(al.children[1]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_static_assert_decl_rule() {
    return std::make_unique<StaticAssertDeclRule>();
}
