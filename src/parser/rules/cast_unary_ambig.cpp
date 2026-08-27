#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[ParenGroup{single NameRef}, * | &, Expr]` → `Ambiguous { cast,
// binop }`. The ambiguity is real: without name lookup we can't tell
// whether the NameRef inside the parens is a type (→ cast of a unary
// expression) or a value (→ a parenthesised left operand of a binary
// `*` / `&`). Both interpretations survive as fully-formed subtrees,
// each owning a deep-copy of the shared inputs.
//
// Priority: must fire BEFORE `paren-expr` (which would lift the
// ParenGroup{NameRef} into a ParenExpr and commit to the binop
// reading) and BEFORE `unary-prefix` (which would fold `* Expr` into
// a UnaryOp and commit to the cast reading).
class CastUnaryAmbigRule : public Rule {
public:
    std::string_view name() const override { return "cast-unary-ambig"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::Star || pid == PunctuatorId::Amp;
    }
    bool accepts_third_kind(NodeKind k) const override { return is_expr_kind(k); }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* op = peek(p, i, 1);
        const Node* rhs = peek(p, i, 2);
        if (!lhs || lhs->kind != NodeKind::ParenGroup) return {};
        if (lhs->children.size() != 1) return {};
        if (lhs->children[0]->kind != NodeKind::NameRef) return {};
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::Star
            && op->punct_id != PunctuatorId::Amp) return {};
        if (!rhs || !is_expr_kind(rhs->kind)) return {};
        // `name (args) * x` — the leading `(args)` is a call's arg
        // list, not a cast-of-unary parens. Defer so func-call folds
        // first; the resulting CallExpr then participates as the
        // left operand of a regular `BinaryOp *` chain. Surfaces in
        // `<cmath>`-style bodies via `(int)(f(n) * 100)` — without
        // this defer, the inner `(n) * 100` got eaten as an
        // Ambiguous {CastExpr | BinaryOp} chain and `f` stranded.
        //
        // The same holds for every other already-folded type shape to
        // our left, not just a bare NameRef: in `int(y) * 10` and
        // `W<int>(k) * 4` the parens are the argument list of a
        // functional cast / ctor call, so `(y)` is already spoken for.
        // Claiming it here stranded the type and left the whole
        // statement unfolded — the trailing-`*` half of #701, where a
        // cast whose LEFT context the functional-cast gate already
        // accepts still died on what followed it.
        // (The `decltype(a)(y) * 10` spelling is NOT covered: at the
        // time this rule runs the decltype is still `TokenKw` +
        // `ParenGroup`, so our look-behind sees a ParenGroup, not a
        // type. That is a rule-ordering gap of its own.)
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (before && is_type_kind(before->kind)) {
                return {};
            }
            // `if (p) *p = 1;` — the leading `(p)` is a control-flow
            // statement's CONDITION, not an operand, so nothing to its
            // right can be a cast/multiply partner of it. Claiming it
            // here left `TokenKw(if)` stranded next to an `Ambiguous`,
            // the if-statement rule never saw `if ( cond ) stmt`, and
            // the unfolded keyword lowered to a Placeholder that
            // trapped at run time (#1015; blocked the `scopes` rung,
            // #1014). Only the keywords whose parens introduce a
            // condition qualify: `return (a) * b` and `case (a) * b:`
            // ARE multiplies and must keep folding.
            //
            // Same walk-back as expr-stmt's twin guard (expr_stmt.cpp):
            // `if constexpr (p) *p = 1;` and an attribute-carrying
            // `[[likely]] if (p) …` put nodes between the keyword and
            // our ParenGroup.
            {
                long back = -1;
                const Node* h = before;
                while (h && (h->kind == NodeKind::AttributeList
                             || is_kw(h, KeywordId::Constexpr))) {
                    h = peek(p, i, --back);
                }
                if (h && h->kind == NodeKind::TokenKw) {
                    switch (h->keyword_id) {
                        case KeywordId::If:
                        case KeywordId::For:
                        case KeywordId::Switch:
                        case KeywordId::While:
                            return {};
                        default:
                            break;
                    }
                }
            }
            // `static_cast<T> (f) & x` — the leading `(f)` is the
            // named-cast's arg wrapper, not a cast-of-unary parens.
            // The trailing `>` (slot i-1) belongs to the named-cast's
            // bracket pair; deferring lets named-cast claim the
            // ParenGroup as its arg and the `& x` then participates
            // as the right operand of a regular `BinaryOp &` chain
            // (or `*`). CB-133.
            if (is_punct(before, PunctuatorId::Greater)) {
                // Walk back over a balanced `< … >` looking for a
                // named-cast keyword (`static_cast` / `dynamic_cast`
                // / `const_cast` / `reinterpret_cast`). Only those
                // four exist with this exact `kw < T > (arg)` shape.
                //
                // #660 — the walk MUST use the tombstone-skipping
                // 3-arg `peek`. A multi-word cast target folds N type
                // keywords into ONE `BuiltinType` and leaves N-1
                // tombstones behind until end-of-step compaction; with
                // raw-index peeks the walk hit a null, bailed, and the
                // guard silently stopped applying — so
                // `static_cast<unsigned long long>(sv) & m` ate the
                // named-cast's arg wrapper while the single-word
                // `static_cast<unsigned>(sv) & m` (no tombstones)
                // folded fine.
                std::size_t depth = 1;
                long back = 1;  // slot i-1 is the `>` already counted
                while (depth > 0) {
                    ++back;
                    const Node* tk = peek(p, i, -back);
                    if (!tk) break;
                    if (is_punct(tk, PunctuatorId::Greater)) {
                        ++depth;
                    } else if (is_punct(tk, PunctuatorId::Less)) {
                        --depth;
                    }
                }
                if (depth == 0) {
                    const Node* kw = peek(p, i, -(back + 1));
                    if (kw && kw->kind == NodeKind::TokenKw
                        && (kw->keyword_id == KeywordId::StaticCast
                            || kw->keyword_id == KeywordId::DynamicCast
                            || kw->keyword_id == KeywordId::ConstCast
                            || kw->keyword_id
                                == KeywordId::ReinterpretCast)) {
                        return {};
                    }
                }
            }
        }

        const Node& inner = *lhs->children[0];

        // Alt 1 — cast: CastExpr(NameRef, UnaryOp(op, Expr)).
        auto cast = fresh(NodeKind::CastExpr, *lhs, *rhs);
        cast->children.push_back(deep_copy(inner));
        auto unary = fresh(NodeKind::UnaryOp, *op, *rhs);
        unary->punct_id = op->punct_id;
        unary->children.push_back(deep_copy(*rhs));
        cast->children.push_back(std::move(unary));

        // Alt 2 — binary: BinaryOp(op, ParenExpr(NameRef), Expr).
        auto bin = fresh(NodeKind::BinaryOp, *lhs, *rhs);
        bin->punct_id = op->punct_id;
        auto paren = fresh(NodeKind::ParenExpr, *lhs, *lhs);
        paren->children.push_back(deep_copy(inner));
        bin->children.push_back(std::move(paren));
        bin->children.push_back(deep_copy(*rhs));

        auto rep = fresh(NodeKind::Ambiguous, *lhs, *rhs);
        rep->children.push_back(std::move(cast));
        rep->children.push_back(std::move(bin));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_cast_unary_ambig_rule() { return std::make_unique<CastUnaryAmbigRule>(); }
