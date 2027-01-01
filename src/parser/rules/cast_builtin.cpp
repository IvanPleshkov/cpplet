#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// The leaves a *decorated* type spec may end in once we already know
// the spec is decorated (see `is_decorated_named_type_spec`): builtin
// keywords plus the name shapes a class / typedef / alias can take.
bool is_type_spec_leaf(const Node& n) {
    switch (n.kind) {
        case NodeKind::BuiltinType:
        case NodeKind::DecltypeExpr:
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
            return true;
        default:
            return false;
    }
}

// A type spec whose OUTERMOST node is a cv qualifier or pointer / reference
// declarator, e.g. `N*`, `const N*`, `N**`, `N&`. Unlike a bare
// NameRef, such a shape has no expression reading at all — `(N*)` is
// never a parenthesised value — so a following operand makes it an
// unambiguous C-style cast even though a name sits inside it.
// `(MyClass)p` is deliberately NOT covered: that one is genuinely
// ambiguous and belongs to cast-named-primary-ambig.
//
// A cv qualifier also proves a type-id: `(const N)` and `(N* const)`
// cannot be parenthesised values, even when N still needs lookup.
bool is_decorated_named_type_spec(const Node& n) {
    const bool decorated = n.kind == NodeKind::PointerType
                        || n.kind == NodeKind::ReferenceType
                        || n.kind == NodeKind::MemberPointerType
                        || n.kind == NodeKind::QualifiedType;
    if (!decorated) {
        return false;
    }
    // Walk down through the declarator / cv layers; every node on the
    // way must itself be a type layer, and each leaf a type name.
    for (const auto& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::PointerType
            || c->kind == NodeKind::ReferenceType
            || c->kind == NodeKind::QualifiedType) {
            if (!is_decorated_named_type_spec(*c)) return false;
            continue;
        }
        // A pointer / reference to FUNCTION — `(int (*)(int))p`,
        // `(void (*)())0`, `(R (*)(A...))p`. The FunctionType under the
        // declarator is built only by the function-declarator rules
        // (`func-pointer-type` & co.), never from an expression, so the
        // group is as unambiguous a type-id as `(N*)`; unclaimed, the
        // cast stayed `[ParenGroup{type}, operand]` and the statement
        // around it never folded.
        if (c->kind == NodeKind::FunctionType) continue;
        // Nor is the array under a declarator, `(P (*)[2])p`, `(P (&)[2])a`:
        // `P[2]` alone may be a subscript, and `(*)` / `(&)` is none.
        if (c->kind == NodeKind::ArrayType) continue;
        if (!is_type_spec_leaf(*c)) return false;
    }
    return true;
}


// `(int)W<(char)2>::v`, `(int)f<(char)2>()` — is the `<` at raw index `lt`
// the start of the argument list of a template-id that is not folded yet?
// Only when its closer is followed by `::` or by a call's parentheses, and
// no `&&` / `||` sits between them: `(int)a < b && c > (d)` compares.
bool opens_pending_template_id(const Node& p, std::size_t lt) {
    const angle::Match m = angle::match_forward(p, lt, angle::kFwdBinaryOpArgList);
    if (!m.matched) return false;
    for (std::size_t k = lt + 1; k < m.close_idx; ++k) {
        const Node* n = p.children[k].get();
        if (is_punct(n, PunctuatorId::LogicalAnd) || is_punct(n, PunctuatorId::LogicalOr))
            return false;
    }
    const Node* next = peek(p, m.close_idx, 1);
    return next && (is_punct(next, PunctuatorId::ScopeResolution)
                    || next->kind == NodeKind::ParenGroup);
}

// `f((int)(a, b))`: is `group`, behind the cast at `g`, `(a, b)` in the
// parentheses of a call or a condition? comma-expr leaves it alone there
// because of its left neighbour, which might be a callee.
bool is_comma_operand_of_cast(const Node& p, std::size_t g, const Node* group) {
    if (!group || group->kind != NodeKind::ParenGroup || group->children.size() != 1
        || p.kind != NodeKind::ParenGroup || !angle::in_expression_paren(p)
        || !paren_group_may_start_cast(p, g)) return false;
    const Node* args = group->children[0].get();
    if (!args || args->kind != NodeKind::ArgList || args->children.size() < 2) return false;
    for (const auto& a : args->children)
        if (!a || !is_expr_kind(a->kind)) return false;
    return true;
}

// `[ParenGroup{single BuiltinType-only type spec}, Expr]`
//   → `CastExpr(Type, Expr)`.
// Unambiguous: a built-in-only type spec like `int`, `void*`,
// `const char*` can't also be a value. Also accepts the
// pointer/reference-decorated named form (`(N*)`, `(const N*)`,
// `(N&)`), which is equally unambiguous — see #722.
class CastBuiltinRule : public Rule {
public:
    std::string_view name() const override { return "cast-builtin"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* rhs = peek(p, i, 1);
        if (!lhs || lhs->kind != NodeKind::ParenGroup) return {};
        if (lhs->children.size() != 1) return {};
        if (!lhs->children[0]) return {};
        const bool pure_builtin = is_pure_builtin_type_spec(*lhs->children[0]);
        if (!pure_builtin
            && !is_decorated_named_type_spec(*lhs->children[0])) {
            return {};
        }
        // The named-leaf form needs the extra left-context gate; the
        // pure-builtin form is safe anywhere and keeps its historical
        // (unguarded) reach.
        if (!pure_builtin && i > 0 && !paren_group_may_start_cast(p, i)) return {};
        // The parameters of `int (*p)(int) noexcept(false);` and of `int i, (*p)(int)(f);`.
        const Node* const before = peek(p, i, -1);
        const Node* const type = peek(p, i, -2);
        if (pure_builtin && before && before->kind == NodeKind::ParenExpr
            && ((type && is_type_kind(type->kind))
                || comma_continues_declaration(p, index_alive_offset(p, i, -1)))) return {};
        // `auto` is never a valid cast destination — leaves room for
        // `decltype(auto)` to form via decltype-expr instead of being
        // mis-claimed as a `(auto) operand` cast.
        if (lhs->children[0]->kind == NodeKind::BuiltinType
            && lhs->children[0]->keyword_id == KeywordId::Auto) return {};
        const bool comma = is_comma_operand_of_cast(p, i, rhs);
        if (!comma && (!rhs || !is_expr_kind(rhs->kind))) return {};
        // `sizeof (T) <op> ...` / `alignof (T) <op> ...` — the
        // ParenGroup belongs to the sizeof/alignof operand, not a
        // C-style cast. `alignas(T) ClassName` owns its parens too.
        // Defer so the owning rule claims `(T)` as
        // its argument first. Without this guard, `sizeof(int) + 1`
        // got eaten as `sizeof((int)+1)` (cast applied to `+1`),
        // which then failed in IR with "sizeof: type unresolved"
        // because the cast result isn't a recognised type.
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (is_kw(before, KeywordId::Sizeof)
                || is_kw(before, KeywordId::Alignof)
                || is_kw(before, KeywordId::Alignas)) {
                return {};
            }
        }
        // Postfix binds tighter than C-style cast — `(int)x.y()`
        // means `(int)(x.y())`, not `((int)x).y()`. When the slot
        // after `rhs` is a postfix operator (`.`, `->`, `(`, `[`,
        // `++`, `--`), defer so member-access / func-call /
        // subscript / postfix-inc/dec can fold rhs first; cast-
        // builtin will fire on the next pass with the postfix-chain
        // result in rhs.
        const Node* after = peek(p, i, 2);
        if (after && after->kind == NodeKind::TokenPunct) {
            switch (after->punct_id) {
                case PunctuatorId::Dot:
                case PunctuatorId::Arrow:
                case PunctuatorId::PlusPlus:
                case PunctuatorId::MinusMinus:
                    return {};
                case PunctuatorId::Less:
                    if (opens_list(after)
                        || opens_pending_template_id(p, index_alive_offset(p, i, 2)))
                        return {};
                    break;
                default:
                    break;
            }
        }
        // `rhs` followed by an already-formed ParenGroup /
        // ParenExpr / BracketGroup (call / subscript) — same
        // precedence rule. ParenExpr appears when an earlier pass
        // lifted the `(args)` ParenGroup into an expression before
        // cast-builtin re-scanned; without it `(int)inc(10)` slips
        // through on the second pass.
        if (after && (after->kind == NodeKind::ParenGroup
                       || after->kind == NodeKind::ParenExpr
                       || after->kind == NodeKind::BracketGroup)) {
            return {};
        }

        auto rep = fresh(NodeKind::CastExpr, *lhs, *rhs);
        rep->children.push_back(std::move(p.children[i]->children[0]));
        if (comma) {
            auto operand = fresh(NodeKind::ParenExpr, *rhs, *rhs);
            operand->children.push_back(fresh(NodeKind::CommaExpr, *rhs, *rhs));
            for (auto& a : p.children[index_alive_offset(p, i, 1)]->children[0]->children)
                operand->children[0]->children.push_back(std::move(a));
            rep->children.push_back(std::move(operand));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        }
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_cast_builtin_rule() { return std::make_unique<CastBuiltinRule>(); }
