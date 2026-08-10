#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[Name, ParenGroup, [MemInitList], Block]` → CtorDef.
namespace ctor_def_logic {

struct Match { NodePtr node; std::size_t consumed; };

// The bare name a nested-name-specifier ends in: `R` for `R`, and `Arr`
// for `Arr<T>`.
std::string_view qualifier_name(const Node& q) {
    if (q.kind == NodeKind::NameRef) return q.text;
    if (q.kind == NodeKind::TemplateId && !q.children.empty()
        && q.children[0] && q.children[0]->kind == NodeKind::NameRef) {
        return q.children[0]->text;
    }
    return {};
}

// `R::R()` / `Arr<T>::Arr()` — an out-of-line constructor head with an
// EMPTY parameter list. Nothing distinguishes it from a call at parse
// time, and `func-call` fires first (the member-function form only
// escapes because its return type lets `func-def` claim the shape
// earlier), so ctor-def has to accept the already-folded
// `CallExpr(QualifiedName, ArgList)`. Requiring the qualifier and the
// member name to agree is what makes the silhouette a constructor and
// nothing else; a non-empty ArgList is a real call. #548.
bool is_folded_nullary_ctor_head(const Node& n) {
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2) return false;
    const Node* callee = n.children[0].get();
    const Node* args = n.children[1].get();
    if (!callee || !args) return false;
    if (args->kind != NodeKind::ArgList || !args->children.empty()) return false;
    if (callee->kind != NodeKind::QualifiedName || callee->children.size() != 2) {
        return false;
    }
    const Node* q = callee->children[0].get();
    const Node* m = callee->children[1].get();
    if (!q || !m || m->kind != NodeKind::NameRef) return false;
    const std::string_view qn = qualifier_name(*q);
    return !qn.empty() && qn == m->text;
}

std::optional<Match> try_match(Node& p, std::size_t i) {
    const bool in_class = (p.kind == NodeKind::ClassBody);
    if (in_class && !at_member_decl_start(p, i)) return std::nullopt;
    // A `,` immediately to our left means we're in the middle of a
    // mem-init-list (`: f1(...), f2(...), …`) — the previous ctor's
    // params broke during the fixpoint and left the trailing
    // mem-inits as loose siblings. `at_member_decl_start` returns
    // true here only because the punct doesn't match its explicit
    // reject set; defend the ctor-shape match against this case so
    // a mem-init `storage_(x)` doesn't get mis-claimed as a ctor
    // `storage_(x)`. CB-100 follow-on.
    if (in_class && i > 0) {
        const Node* prev = peek(p, i, -1);
        if (is_punct(prev, PunctuatorId::Comma)) return std::nullopt;
    }
    const Node* n = peek(p, i);
    const Node* pg = peek(p, i, 1);
    if (!n) return std::nullopt;
    // The head is one sibling (`R::R()` already folded to a CallExpr)
    // or two (`Name`, `ParenGroup`).
    bool folded = false;
    if (in_class) {
        if (n->kind != NodeKind::NameRef) return std::nullopt;
    } else {
        folded = is_folded_nullary_ctor_head(*n);
        if (!folded && n->kind != NodeKind::QualifiedName) return std::nullopt;
        // Out-of-line ctor has no return type; a leading type-shaped
        // sibling means this is an out-of-line MEMBER FUNCTION, not a
        // constructor. Defer so `func-def` claims the right shape.
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (before && is_type_kind(before->kind)) return std::nullopt;
        }
    }
    if (!folded && !is_func_param_paren(pg)) return std::nullopt;

    std::size_t body_idx = index_alive_offset(p, i, folded ? 1 : 2);
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    bool spec_noexcept = false;
    body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept);
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    std::size_t mil_idx = static_cast<std::size_t>(-1);
    const Node* maybe_mil = p.children[body_idx].get();
    if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) {
        mil_idx = body_idx;
        body_idx = index_alive_offset(p, body_idx, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    const Node* b = p.children[body_idx].get();
    // Function-try-block on a constructor is legal and special:
    // the `try` wraps the mem-init-list too.
    if (!b || (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt)) return std::nullopt;

    auto rep = fresh(NodeKind::CtorDef, *n, *b);
    rep->is_noexcept = spec_noexcept;
    if (folded) {
        // Unfuse the call back into (name, empty ParamList). Only now
        // that the whole shape has matched — a rule must not mutate
        // before it commits (#501).
        NodePtr call = std::move(p.children[i]);
        NodePtr empty_params = fresh(NodeKind::ParamList, *call, *call);
        rep->children.push_back(std::move(call->children[0]));
        rep->children.push_back(std::move(empty_params));
    } else {
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(
            take_param_list_from(*p.children[index_alive_offset(p, i, 1)]));
    }
    if (mil_idx != static_cast<std::size_t>(-1)) {
        rep->children.push_back(std::move(p.children[mil_idx]));
    }
    rep->children.push_back(std::move(p.children[body_idx]));
    return Match{std::move(rep), body_idx + 1 - i};
}

}  // namespace ctor_def_logic

namespace {

class CtorDefRule : public Rule {
public:
    std::string_view name() const override { return "ctor-def"; }
    bool accepts_first_kind(NodeKind k) const override {
        // CallExpr: `R::R()` where func-call folded the empty
        // parameter list into a call before ctor-def could see it.
        return k == NodeKind::NameRef || k == NodeKind::QualifiedName
            || k == NodeKind::CallExpr;
    }
    bool accepts_second_kind(NodeKind k) const override {
        // ParenExpr: `Cls(nullptr_t)` where paren-expr folded
        // `(nullptr_t)` before ctor-def could see the
        // (NameRef)-as-type shape. is_func_param_paren accepts.
        // Block / MemInitList / TryStmt / TokenKw (`noexcept`): the
        // folded `R::R()` head occupies only ONE sibling, so what sits
        // at position 1 is already the ctor's tail.
        return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr
            || k == NodeKind::Block || k == NodeKind::MemInitList
            || k == NodeKind::TryStmt || k == NodeKind::TokenKw;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ClassBody
            || k == NodeKind::Root
            || k == NodeKind::NamespaceBody;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = ctor_def_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_ctor_def_rule() { return std::make_unique<CtorDefRule>(); }
