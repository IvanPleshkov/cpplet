#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Expr ;` inside a Block → ExprStmt. Catches statement-form
// expressions like `f();` and `x = 1;`. Also accepts a leading
// `[[ … ]]` attribute as a stand-alone statement
// (`[[fallthrough]];`) — wrapped uniformly as ExprStmt(AttributeList)
// since we don't model attribute semantics today.
class ExprStmtRule : public Rule {
public:
    std::string_view name() const override { return "expr-stmt"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k) || k == NodeKind::AttributeList; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Semicolon; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Block || k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 3; }
    // Fires in a function-body Block (normal statement context) and
    // inside a ParenGroup (for-loop header's init/cond slots also end
    // with `;`).
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* e = peek(p, i);
        const Node* s = peek(p, i, 1);
        if (!e) return {};
        if (!is_expr_kind(e->kind)
            && e->kind != NodeKind::AttributeList) return {};
        if (!is_punct(s, PunctuatorId::Semicolon)) return {};
        if (is_punct(peek_prev_alive(p, i), PunctuatorId::ScopeResolution)) return {};
        // Don't claim a `NameRef ;` whose preceding live sibling is a
        // class-key keyword — that's a forward class declaration
        // (`struct Foo;` / `class Bar;` / `union U;` / `enum E;`)
        // that's about to fire through `class-decl` / `enum-decl`.
        // Without this guard, expr-stmt steals the `Name ;` and
        // leaves the class-key orphaned. Common in namespace bodies
        // before namespace-decl converts Block→NamespaceBody.
        if (e->kind == NodeKind::NameRef && i > 0) {
            for (std::size_t j = i; j-- > 0; ) {
                const Node* prev = p.children[j].get();
                if (!prev) continue;
                if (prev->kind == NodeKind::TokenKw
                    && (prev->keyword_id == KeywordId::Struct
                         || prev->keyword_id == KeywordId::Class
                         || prev->keyword_id == KeywordId::Union
                         || prev->keyword_id == KeywordId::Enum)) {
                    return {};
                }
                break;
            }
        }
        // Don't claim an `Expr ;` that is really the init-declarator of
        // a class-specifier still waiting to fold — `struct { int x; } s;`
        // as a block-scope declaration (#566). `class-decl` is registered
        // BELOW expr-stmt, so without this defer expr-stmt eats the
        // `s ;` first and strands the class-specifier with no declarator
        // for class-decl to hand its type name to. A genuine expression
        // statement can never directly follow a raw ClassBody — a `;`
        // always separates them — so the defer costs nothing elsewhere.
        if (i > 0) {
            for (std::size_t j = i; j-- > 0; ) {
                const Node* prev = p.children[j].get();
                if (!prev) continue;
                // #3118 — past decl-specifiers that continue the
                // specifier's decl-specifier-seq (`} const l1 = L1;`):
                // no expression statement follows a `const` / `static`.
                if (is_declarator_specifier_kw(prev)
                    || is_kw(prev, KeywordId::Typedef)) {
                    continue;
                }
                if (prev->kind == NodeKind::ClassBody) return {};
                // Same defer for an ENUM body (#584): its body is a
                // plain Block, so require the enum head to its left —
                // a bare Block (compound statement) must NOT defer.
                // Walk left past the optional head parts
                // (`: underlying-type`, the name, `class`/`struct`)
                // looking for the `enum` keyword, a bounded few hops.
                if (prev->kind == NodeKind::Block) {
                    int hops = 0;
                    for (std::size_t q = j; q-- > 0 && hops < 5; ) {
                        const Node* h = p.children[q].get();
                        if (!h) continue;
                        ++hops;
                        if (is_kw(h, KeywordId::Enum)) return {};
                        const bool head_part =
                            h->kind == NodeKind::NameRef
                            || is_type_kind(h->kind)
                            || is_punct(h, PunctuatorId::Colon)
                            || is_kw(h, KeywordId::Class)
                            || is_kw(h, KeywordId::Struct);
                        if (!head_part) break;
                    }
                }
                break;
            }
        }
        // Nor the initializer of the declarator in `S a, q{5}, r(6);` and
        // `S a(), r(6);`: the splitters reach `, r` when what is in front of it
        // is folded, and until then `(6)` stands behind a name that begins no
        // statement.
        if (e->kind == NodeKind::ParenExpr) {
            const Node* declared = peek(p, i, -1);
            if (declared && declared->kind == NodeKind::NameRef
                && is_punct(peek(p, i, -2), PunctuatorId::Comma)) return {};
        }
        // Nor the arguments of a call of the lambda whose body is in front of them.
        if (e->kind == NodeKind::ParenExpr && is_body_of_unfolded_lambda(p, index_alive_offset(p, i, -1)))
            return {};
        // Nor the last operand of a comma list one of whose items still
        // waits for its braces: `f(1), W{2}, h(3);` — brace-construct-expr
        // folds `W{2}` once the items before it are expressions, and
        // `comma-stmt` then takes the whole list.
        for (long off = -1; is_punct(peek(p, i, off), PunctuatorId::Comma); ) {
            const Node* item = peek(p, i, off - 1);
            if (!item) break;
            if (item->kind == NodeKind::Block) {
                const Node* head = peek(p, i, off - 2);
                if (head && is_expr_kind(head->kind)) return {};
                break;
            }
            if (!is_expr_kind(item->kind)) break;
            off -= 2;
        }
        // Nor the last declarator of a declaration whose type is a list
        // still to be folded: `B<1 | 2> a, b;`.
        if (follows_comma_after_raw_list(p, i)) return {};
        // Don't claim an `Expr ;` whose preceding live sibling is a
        // binary-op punctuator (`+`, `-`, `*`, …) or that of a member
        // access (`return f(), W{2}.m;`). The current Expr
        // is the right operand of a not-yet-folded binary-op chain;
        // stealing it as a standalone stmt strands the operator and
        // its left operand. `binary-op` folds left-to-right, so
        // until the chain bottoms out we have to let it finish.
        if (i > 0) {
            for (std::size_t j = i; j-- > 0; ) {
                const Node* prev = p.children[j].get();
                if (!prev) continue;
                if (prev->kind == NodeKind::TokenPunct) {
                    switch (prev->punct_id) {
                        case PunctuatorId::Plus:
                        case PunctuatorId::Minus:
                        case PunctuatorId::Star:
                        case PunctuatorId::Slash:
                        case PunctuatorId::Percent:
                        case PunctuatorId::Amp:
                        case PunctuatorId::Pipe:
                        case PunctuatorId::Caret:
                        case PunctuatorId::LeftShift:
                        case PunctuatorId::RightShift:
                        case PunctuatorId::LogicalAnd:
                        case PunctuatorId::LogicalOr:
                        case PunctuatorId::LessOperator:
                        case PunctuatorId::GreaterOperator:
                        case PunctuatorId::RightShiftOperator:
                        case PunctuatorId::Less:
                        case PunctuatorId::Greater:
                        case PunctuatorId::LessEqual:
                        case PunctuatorId::GreaterEqual:
                        case PunctuatorId::Equal:
                        case PunctuatorId::NotEqual:
                        case PunctuatorId::Assign:
                        case PunctuatorId::PlusAssign:
                        case PunctuatorId::MinusAssign:
                        case PunctuatorId::StarAssign:
                        case PunctuatorId::SlashAssign:
                        case PunctuatorId::PercentAssign:
                        case PunctuatorId::AmpAssign:
                        case PunctuatorId::PipeAssign:
                        case PunctuatorId::CaretAssign:
                        case PunctuatorId::LeftShiftAssign:
                        case PunctuatorId::RightShiftAssign:
                        case PunctuatorId::Dot:
                        case PunctuatorId::DotStar:
                        case PunctuatorId::ArrowStar:
                            return {};
                        // (`{ a < b } -> C;` is a requirement.)
                        case PunctuatorId::Arrow: {
                            const Node* object = peek_prev_alive(p, j);
                            if (object && is_expr_kind(object->kind)) return {};
                            break;
                        }
                        default:
                            break;
                    }
                }
                break;
            }
        }
        // Pending out-of-line static-member definition:
        // `Type Cls::name InitList ;` is a var-decl whose third slot
        // is an InitList. Inside a namespace body (still in Block
        // shape before namespace-decl converts it) expr-stmt would
        // otherwise grab the `InitList ;` first and leave the
        // var-decl rule with `Type Cls::name ExprStmt(InitList)` —
        // not a recognised shape. Defer when the preceding live
        // sibling is a QualifiedName preceded by a type-shape node.
        if (e->kind == NodeKind::InitList && i > 0) {
            const Node* prev = nullptr;
            for (std::size_t j = i; j-- > 0; ) {
                if (p.children[j]) { prev = p.children[j].get(); break; }
            }
            if (prev && prev->kind == NodeKind::QualifiedName) {
                // Walk one more live sibling back to confirm a type.
                for (std::size_t j = i; j-- > 0; ) {
                    if (!p.children[j] || p.children[j].get() == prev) continue;
                    if (is_type_kind(p.children[j]->kind)) return {};
                    break;
                }
            }
        }
        // Pending C-style cast: `(int)<Expr> ;` — the preceding live
        // sibling is a ParenGroup with a pure builtin-type spec, so
        // `cast-builtin` is still about to claim `<Expr>` as the
        // cast's operand. Without this defer, expr-stmt wraps the
        // operand in ExprStmt and the outer cast strands as a raw
        // ParenGroup. Common shape: chained C-casts like
        // `(int)(long long)x;` form the inner CastExpr first and
        // would race the outer cast against expr-stmt. CB-cmath#4.
        if (i > 0) {
            for (std::size_t j = i; j-- > 0; ) {
                const Node* prev = p.children[j].get();
                if (!prev) continue;
                if (prev->kind == NodeKind::ParenGroup
                    && prev->children.size() == 1
                    && prev->children[0]
                    && (prev->children[0]->kind == NodeKind::BuiltinType
                         || prev->children[0]->kind == NodeKind::PointerType
                         || prev->children[0]->kind == NodeKind::QualifiedType
                         || prev->children[0]->kind == NodeKind::ArrayType)) {
                    return {};
                }
                // #1282 — the same defer for a cast to a TYPEDEF NAME.
                // `(u64)(uint)x;` folds its inner cast first (through
                // `cast-named-primary-ambig`), and without this guard
                // expr-stmt claimed the result plus the `;`, leaving the
                // outer `(u64)` in front of an ExprStmt where an operand
                // should be — paren-expr then lifted it and the cast
                // reading was gone, taking the whole statement with it.
                // A name in parens is not self-evidently a cast type
                // (`while (c) x;` is the same shape), so the position is
                // checked too; the predicate lives with the rule that
                // owns the reading.
                if (cast_named_primary_group_in_cast_position(p, j)) {
                    return {};
                }
                break;
            }
        }
        // Don't claim a `ParenExpr ;` that is a loop/if HEAD's
        // condition followed by a null-statement body (#663). This is
        // the mirror of `empty-stmt`'s `body_position` leg (#654): that
        // rule outranks expr-stmt and normally folds the `;` first, but
        // it deliberately REFUSES while a live `do` keyword is still
        // waiting at this level, and a refusal lasts the whole pass.
        // Without this defer expr-stmt walks in behind the refusal and
        // eats the head's own condition, leaving the `while` / `if`
        // keyword orphaned for good. `Head ( c ) ;` is never an
        // expression statement under any reading — either empty-stmt or
        // do-stmt owns that `;` — so the defer costs nothing.
        // The look-behind itself is `condition_keyword_before`
        // (rule_helpers.h) — one table shared with cast-unary-ambig
        // and unary-prefix (#1017).
        if (e->kind == NodeKind::ParenExpr && i > 0
            && condition_keyword_before(p, i, -1)) {
            return {};
        }
        auto rep = fresh(NodeKind::ExprStmt, *e, *s);
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_expr_stmt_rule() { return std::make_unique<ExprStmtRule>(); }
