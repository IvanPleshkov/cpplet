#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[requires, (params)?, { ... }]` → `RequiresExpr`.
namespace requires_expr_logic {

struct Match { NodePtr node; std::size_t consumed; };

// `C<T>::C()` and `C<T>::operator int()`, declarators that are read as a call by now.
static bool names_constructor_or_conversion(const Node& call) {
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2 || !call.children[0] || !call.children[1]
        || !call.children[1]->children.empty()) return false;
    const Node& name = *call.children[0];
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2 || !name.children.back()) return false;
    const Node& last = *name.children.back();
    if (last.kind == NodeKind::OperatorName) return !last.children.empty();
    const Node* cls = name.children[name.children.size() - 2].get();
    if (cls && cls->kind == NodeKind::TemplateId && !cls->children.empty()) cls = cls->children[0].get();
    if (cls && cls->kind == NodeKind::QualifiedName && !cls->children.empty()) cls = cls->children.back().get();
    return last.kind == NodeKind::NameRef && cls && cls->kind == NodeKind::NameRef && cls->text == last.text;
}

// `[]<class T> requires (C<T>) { … }`, of which the template parameters are not folded yet.
static bool behind_template_parameters_of_lambda(Node& p, std::size_t i) {
    int depth = 0;
    for (long back = -1; const Node* const t = peek(p, i, back); --back) {
        if (is_punct(t, PunctuatorId::Greater)) ++depth;
        else if (is_punct(t, PunctuatorId::RightShift)) depth += 2;
        else if (is_punct(t, PunctuatorId::Less)) --depth;
        else if (depth == 0 || is_punct(t, PunctuatorId::Semicolon)) return false;
        if (depth > 0) continue;
        const Node* const head = peek(p, i, back - 1);
        return head && head->kind == NodeKind::BracketGroup;
    }
    return false;
}

// `{ a, b } -> C;`: the expression of a compound requirement has the comma operator
// ([expr.prim.req.compound]/1); no `;` ends it, which `comma-stmt` waits for.
static void fold_commas_of_requirements(Node& body) {
    for (auto& requirement : body.children) {
        if (!requirement || requirement->kind != NodeKind::Block) continue;
        auto& parts = requirement->children;
        const auto comma_at = [&](std::size_t j) { return is_punct(parts[j].get(), PunctuatorId::Comma); };
        bool whole = parts.size() >= 3 && parts.size() % 2 == 1;
        for (std::size_t j = 0; whole && j < parts.size(); ++j)
            whole = parts[j] && (j % 2 == 1 ? comma_at(j) : is_expr_kind(parts[j]->kind));
        if (!whole) continue;
        auto comma = fresh(NodeKind::CommaExpr, *parts.front(), *parts.back());
        for (std::size_t j = 0; j < parts.size(); j += 2) comma->children.push_back(std::move(parts[j]));
        parts.clear();
        parts.push_back(std::move(comma));
    }
}

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    if (!is_kw(k, KeywordId::Requires)) return std::nullopt;

    std::size_t cur = i + 1;
    const Node* maybe_pg = peek(p, cur);
    bool has_params = false;
    if (maybe_pg && (maybe_pg->kind == NodeKind::ParenGroup || maybe_pg->kind == NodeKind::ParenExpr)
        && behind_template_parameters_of_lambda(p, i)) return std::nullopt;
    // Discriminator vs trailing-requires-clause: when the signature's
    // parameter list sits to our LEFT, we're a clause on a function
    // declarator and the `{ body }` belongs to the function, not to
    // this requires-expr. The ParamList/ParenGroup is not always the
    // immediate neighbour — any declarator-tail piece may intervene
    // ([dcl.fct]: cv-/ref-qualifier, exception-spec, override/final,
    // `-> T`), and `void f() const requires (C) { body }` used to
    // slip past the one-step check, the rule then reading `(C)` as a
    // requirement-parameter-list and swallowing the function body as
    // the requirement body (#569).
    bool trailing_clause_context = false;
    {
        long back = -1;
        while (true) {
            const Node* b = peek(p, i, back);
            if (!b) break;
            if (b->kind == NodeKind::ParamList
                || b->kind == NodeKind::ParenGroup
                || names_constructor_or_conversion(*b)) {
                trailing_clause_context = true;
                break;
            }
            // #2901 — a ONE-parameter list spelled `Name&& p` /
            // `Name& p` / `Name* p` is still `ParenExpr(BinaryOp(&&|&|*,
            // Name, p))` here: `reference-type` / `pointer-type` cannot
            // tell it from an operator without a comma to its right,
            // and the declaration rules decode it only when they fold
            // the whole member — after this rule, which outranks them.
            // Right after a declarator-id it is that parameter list: no
            // expression puts a parenthesised operand between a name
            // and `requires`. Read as a noexcept argument instead, the
            // walk went on to the name and stopped, and
            // `int f(O&& a) requires (C) { … }` became a
            // requires-expression swallowing the function body.
            if (is_vexing_param_paren_expr(b)) {
                const Node* id = peek(p, i, back - 1);
                if (id
                    && (id->kind == NodeKind::NameRef
                         || id->kind == NodeKind::QualifiedName
                         || id->kind == NodeKind::OperatorName
                         || id->kind == NodeKind::TemplateId)) {
                    trailing_clause_context = true;
                    break;
                }
            }
            const bool tail_piece =
                is_kw(b, KeywordId::Const)
                || is_kw(b, KeywordId::Volatile)
                || is_kw(b, KeywordId::Noexcept)
                // `noexcept(e)` the noexcept-operator rule folded
                // before the declarator rules claimed it as an
                // exception specification (#2901).
                || b->kind == NodeKind::NoexceptExpr
                || is_punct(b, PunctuatorId::Amp)
                || is_punct(b, PunctuatorId::LogicalAnd)
                || is_punct(b, PunctuatorId::Arrow)
                || (b->kind == NodeKind::NameRef
                     && (b->text == "override" || b->text == "final"))
                // noexcept(expr)'s argument, when already folded.
                || b->kind == NodeKind::ParenExpr
                // trailing-return type between `->` and `requires`.
                || is_type_kind(b->kind);
            if (!tail_piece) break;
            --back;
        }
    }
    // In trailing-clause context a parenthesised group holding ONE
    // already-reduced expression is the clause's `(constraint)`, not
    // a requirement-parameter-list — refuse it so the declarator
    // rules fold the clause. A real parameter list (`requires (T v)
    // { ... }` in the same trailing position) has declarator-shaped
    // contents, never a single folded expression.
    const auto paren_is_single_expr = [](const Node* g) {
        if (!g || g->kind != NodeKind::ParenGroup) return false;
        const Node* only = nullptr;
        for (const auto& c : g->children) {
            if (!c) continue;
            if (only) return false;
            only = c.get();
        }
        return only && is_expr_kind(only->kind);
    };
    if (maybe_pg
        && ((maybe_pg->kind == NodeKind::ParenGroup
              && !(trailing_clause_context
                    && paren_is_single_expr(maybe_pg)))
             || (maybe_pg->kind == NodeKind::ParenExpr
                  && !trailing_clause_context))) {
        has_params = true;
        ++cur;
    }
    const Node* body = peek(p, cur);
    if (!body || body->kind != NodeKind::Block) return std::nullopt;

    auto rep = fresh(NodeKind::RequiresExpr, *k, *body);
    if (has_params) {
        NodePtr& params = p.children[index_alive_offset(p, i, 1)];
        params->is_pack = false;
        // A SINGLE parameter whose type is a bare name, `requires(A* p)`
        // / `requires(T& t)` / `requires(T&& t)`, reaches us as
        // `Paren{BinaryOp(*|&|&&, A, p)}`: `pointer-type` and
        // `reference-type` cannot tell `A * p` from a multiplication
        // without a comma to their right, so `binary-op` folds the
        // group first. Past this point the parens are proven to be a
        // requirement-parameter-list ([expr.prim.req.general]/1 — the
        // `requires (` of a requires-expression opens a
        // parameter-declaration-clause, never an expression), so
        // decode it into the `ParenGroup(ParamList(ParamDecl…))` every
        // other parameter list has — the same decode the lambda
        // declarator (#723), `func-param-rescue` (#713) and
        // `catch-clause` perform on this silhouette. Left as an
        // expression, the parameter had no type and every requirement
        // on it stayed undecided (wave d08).
        const Node* only = nullptr;
        std::size_t alive = 0;
        for (const auto& c : params->children)
            if (c) { ++alive; only = c.get(); }
        if (alive == 1 && is_vexing_param_binop(only)) {
            auto pg = fresh(NodeKind::ParenGroup, *params, *params);
            pg->children.push_back(make_vexing_param_list(*only));
            params = std::move(pg);
        }
        rep->children.push_back(std::move(params));
    }
    fold_commas_of_requirements(*p.children[cur]);
    rep->children.push_back(std::move(p.children[cur]));
    return Match{std::move(rep), cur + 1 - i};
}

}  // namespace requires_expr_logic

namespace {

class RequiresExprRule : public Rule {
public:
    std::string_view name() const override { return "requires-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Requires; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = requires_expr_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_requires_expr_rule() {
    return std::make_unique<RequiresExprRule>();
}
