#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `new Type` / `new Type(args)` / `new Type[size]` / `new Type{init}` /
// `new Type` (bare). Produces NewExpr(Type[, ArgList|InitList]). The
// array-new form wraps the type in ArrayType(Type, size-expr).
//
// Placement-new (`new (place) Type ...`) is not modelled yet — the
// leading `(place)` ParenExpr in expression context would shadow
// var-decl detection, and the lowering would need a placement-arg
// slot. Roadmap.
class NewExprRule : public Rule {
public:
    std::string_view name() const override { return "new-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::New; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::New)) return {};
        const Node* ty = peek(p, i, 1);
        // `new T[N]` where T is a class-name folds the wrong way:
        // subscript-expr eats `T[N]` before new-expr sees it. Detect
        // that pattern and reinterpret the SubscriptExpr's halves as
        // (ArrayType(T, N)) — the same shape `new int[N]` produces
        // directly via the BracketGroup branch below.
        if (ty && ty->kind == NodeKind::SubscriptExpr
            && ty->children.size() == 2
            && is_type_kind(ty->children[0]->kind)) {
            auto& sub = p.children[index_alive_offset(p, i, 1)];
            auto arr = fresh(NodeKind::ArrayType, *sub, *sub);
            arr->children.push_back(std::move(sub->children[0]));
            arr->children.push_back(std::move(sub->children[1]));
            auto rep = fresh(NodeKind::NewExpr, *k, *sub);
            rep->children.push_back(std::move(arr));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // CB-68 — `new T(args)` inside a template body where `T` is
        // a dependent template-parameter folded into a `CallExpr(T,
        // ArgList(args))` before new-expr ran. Reinterpret that
        // shape as a NewExpr whose Type slot is the CallExpr's
        // head NameRef (a dependent type-name) and whose init slot
        // is the CallExpr's ArgList. Restricted to NameRef heads so
        // we don't accidentally lift `new f(x)` (where `f` is a
        // value-kind function callable) — only bare-name heads
        // dependent on a template param fit the type-shape we want.
        // Also accept `ExprStmt(CallExpr(T, …))` since `expr-stmt`
        // may have wrapped the call before new-expr scanned (e.g.
        // `return new T(value);` parsed as `return new` then an
        // ExprStmt holding the bare call).
        auto call_for_new = [](const Node* x) -> const Node* {
            if (!x) return nullptr;
            if (x->kind == NodeKind::CallExpr) return x;
            if (x->kind == NodeKind::ExprStmt
                && !x->children.empty()
                && x->children[0]
                && x->children[0]->kind == NodeKind::CallExpr) {
                return x->children[0].get();
            }
            return nullptr;
        };
        if (const Node* call_n = call_for_new(ty)) {
            if (call_n->children.size() == 2
                && call_n->children[0]
                && call_n->children[0]->kind == NodeKind::NameRef
                && call_n->children[1]
                && call_n->children[1]->kind == NodeKind::ArgList) {
                auto& slot = p.children[index_alive_offset(p, i, 1)];
                auto* call_inner = (slot->kind == NodeKind::ExprStmt)
                    ? slot->children[0].get()
                    : slot.get();
                auto type_n = std::move(call_inner->children[0]);
                auto args_n = std::move(call_inner->children[1]);
                auto rep = fresh(NodeKind::NewExpr, *k, *args_n);
                rep->children.push_back(std::move(type_n));
                rep->children.push_back(std::move(args_n));
                return {index_alive_offset(p, i, 1) + 1 - i,
                        std::move(rep)};
            }
        }
        if (!ty || !is_type_kind(ty->kind)) return {};

        const Node* third = peek(p, i, 2);
        // `new Type[N]` — array new.
        if (third && third->kind == NodeKind::BracketGroup
            && third->children.size() == 1
            && is_expr_kind(third->children[0]->kind)) {
            auto arr = fresh(NodeKind::ArrayType, *ty, *third);
            arr->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            arr->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]->children[0]));
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            rep->children.push_back(std::move(arr));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // `new Type(args)` — direct-init via call form.
        if (third && third->kind == NodeKind::ParenExpr) {
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // `new Type(arg1, arg2, ...)` — call form with multiple args.
        // The ParenGroup with multiple children hasn't folded into a
        // ParenExpr. Accept ParenGroup as the init-args slot.
        if (third && third->kind == NodeKind::ParenGroup) {
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // `new Type{init}` — brace-init. The trailing `{...}` may not
        // have become an InitList yet (init-list fires only when the
        // sibling context already implies an expression); accept both
        // InitList and Block as the init payload.
        if (third && (third->kind == NodeKind::InitList
                       || third->kind == NodeKind::Block)) {
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // Bare `new Type`. Only fire when the trailing slot is a clear
        // expression-terminator so we don't prematurely close out a
        // multi-token initializer (`new Type(args)`) before paren-expr
        // has lifted its operand.
        if (!third
            || is_punct(third, PunctuatorId::Semicolon)
            || is_punct(third, PunctuatorId::Comma)
            || is_punct(third, PunctuatorId::RightParen)) {
            auto rep = fresh(NodeKind::NewExpr, *k, *ty);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

// `delete expr` / `delete[] expr`. Sets `is_pack` (re-used as an
// array-form marker) when the bracketed form is used.
class DeleteExprRule : public Rule {
public:
    std::string_view name() const override { return "delete-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Delete; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Delete)) return {};
        const Node* second = peek(p, i, 1);
        if (!second) return {};

        // `delete[] expr` — second is a BracketGroup with no children.
        if (second->kind == NodeKind::BracketGroup
            && second->children.empty()) {
            const Node* e = peek(p, i, 2);
            if (!e || !is_expr_kind(e->kind)) return {};
            auto rep = fresh(NodeKind::DeleteExpr, *k, *e);
            rep->is_pack = true;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // `delete expr`.
        if (is_expr_kind(second->kind)) {
            auto rep = fresh(NodeKind::DeleteExpr, *k, *second);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_new_expr_rule() { return std::make_unique<NewExprRule>(); }
RulePtr make_delete_expr_rule() { return std::make_unique<DeleteExprRule>(); }
