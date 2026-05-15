#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Expr <tail>` → CallExpr, where `tail` is one of three call shapes:
//   - empty `ParenGroup` (zero args)
//   - `ParenGroup{ArgList}` (≥2 args, already grouped by `arg-list`)
//   - `ParenExpr` (single arg, lifted by `paren-expr`)
// We normalise to `CallExpr(callee, ArgList)`. Two guards:
//   - parent is ClassBody → defer (declaration context, not call).
//   - preceding sibling is BuiltinType → defer to func-def/func-decl.
class FuncCallRule : public Rule {
public:
    std::string_view name() const override { return "func-call"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // Only fire in horizontal source-order containers. Without
        // this, after `binary-op` folds `(a) + (b)` into a BinaryOp,
        // func-call sees `[ParenExpr, ParenExpr]` inside the BinaryOp
        // and incorrectly produces a call.
        if (!is_sequence_kind(p.kind)) return {};
        const Node* callee = peek(p, i);
        const Node* tail = peek_alive_offset(p, i, 1);
        if (!callee || !is_expr_kind(callee->kind)) return {};
        // Look-behind: a type-shaped thing immediately to our left
        // means this isn't a call but a function declarator — defer
        // to func-def / func-decl. Covers ordinary `int f(...)`,
        // user-typed return `MyType f(...)`, pointer return
        // `int* f(...)`, reference `int& f(...)`, qualified
        // `const int* C::method(...)`, etc.
        if (i > 0 && is_type_kind(peek_alive_offset(p, i, -1)->kind)) return {};
        // A `~` immediately to our left means we're inside a dtor
        // shape (`~Name(...)` in-class, or `Class::~Name(...)` out-
        // of-line). Defer ONLY in contexts where a dtor declaration is
        // valid — ClassBody, decl scope (Root / NamespaceBody) — or
        // when prev-prev is `::` (out-of-line definition). In a Block
        // body, `~Name(...)` is `~(Name(...))` bitwise-not of a call.
        if (i > 0 && is_punct(peek_alive_offset(p, i, -1), PunctuatorId::Tilde)) {
            const bool dtor_ctx = (p.kind == NodeKind::ClassBody
                || is_decl_scope_kind(p.kind)
                || (i >= 2
                     && is_punct(peek_alive_offset(p, i, -2),
                                   PunctuatorId::ScopeResolution)));
            if (dtor_ctx) return {};
        }
        if (!tail) return {};

        bool is_call_tail = false;
        if (tail->kind == NodeKind::ParenExpr) {
            is_call_tail = true;
        } else if (tail->kind == NodeKind::ParenGroup) {
            if (tail->children.empty()) {
                is_call_tail = true;
            } else if (tail->children.size() == 1
                       && tail->children[0]->kind == NodeKind::ArgList) {
                is_call_tail = true;
            }
        }
        if (!is_call_tail) return {};

        auto rep = fresh(NodeKind::CallExpr, *callee, *tail);
        rep->children.push_back(std::move(p.children[i]));
        if (tail->kind == NodeKind::ParenExpr) {
            auto list = fresh(NodeKind::ArgList, *tail, *tail);
            list->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            rep->children.push_back(std::move(list));
        } else if (tail->children.empty()) {
            rep->children.push_back(fresh(NodeKind::ArgList, *tail, *tail));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        }
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_func_call_rule() { return std::make_unique<FuncCallRule>(); }
