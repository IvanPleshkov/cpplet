#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// A type spec that is unambiguously a *type* — built only from
// BuiltinType / QualifiedType / PointerType / ArrayType. No NameRef
// anywhere, so it can't collide with the expression interpretation
// of `(name)(args)`. Used to keep cast-builtin's wide-paren-form
// safe: `(void*)v`, `(const char*)"x"`, `(int*)p` all qualify;
// `(MyClass*)p` does NOT (it still needs cast-unary-ambig / named
// cast handling).
bool is_pure_builtin_type_spec(const Node& n) {
    if (n.kind == NodeKind::BuiltinType) return true;
    if (n.kind == NodeKind::QualifiedType
        || n.kind == NodeKind::PointerType
        || n.kind == NodeKind::ArrayType) {
        for (const auto& c : n.children) {
            if (!c) continue;
            // Skip non-type children (array size IntegerLit etc.).
            if (c->kind == NodeKind::IntegerLit) continue;
            if (!is_pure_builtin_type_spec(*c)) return false;
        }
        return true;
    }
    return false;
}

// The leaves a *decorated* type spec may end in once we already know
// the spec is decorated (see `is_decorated_named_type_spec`): builtin
// keywords plus the name shapes a class / typedef / alias can take.
bool is_type_spec_leaf(const Node& n) {
    switch (n.kind) {
        case NodeKind::BuiltinType:
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
            return true;
        default:
            return false;
    }
}

// A type spec whose OUTERMOST node is a pointer / reference
// declarator, e.g. `N*`, `const N*`, `N**`, `N&`. Unlike a bare
// NameRef, such a shape has no expression reading at all — `(N*)` is
// never a parenthesised value — so a following operand makes it an
// unambiguous C-style cast even though a name sits inside it.
// `(MyClass)p` is deliberately NOT covered: that one is genuinely
// ambiguous and belongs to cast-named-primary-ambig.
//
// `at_root` enforces the outermost-must-be-decorated part: a cv layer
// (`QualifiedType`) is only accepted once we are already inside a
// pointer / reference, so `(const N)x` keeps going to the ambiguous
// rule.
bool is_decorated_named_type_spec(const Node& n, bool at_root) {
    const bool decorated = n.kind == NodeKind::PointerType
                        || n.kind == NodeKind::ReferenceType;
    if (!decorated && !(!at_root && n.kind == NodeKind::QualifiedType)) {
        return false;
    }
    // Walk down through the declarator / cv layers; every node on the
    // way must itself be a type layer, and each leaf a type name.
    for (const auto& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::PointerType
            || c->kind == NodeKind::ReferenceType
            || c->kind == NodeKind::QualifiedType) {
            if (!is_decorated_named_type_spec(*c, /*at_root=*/false)) return false;
            continue;
        }
        if (!is_type_spec_leaf(*c)) return false;
    }
    return true;
}

// Allowlist the token immediately before the ParenGroup, for the
// named-leaf form only. A pure-builtin `(int*)` can never be an
// argument list, but `(N*)` sits one lookup away from shapes like
// `sizeof(N*)` / `__is_pointer(N*)`, so only fire where a C-cast can
// actually start: at the head of an expression, or after an operator /
// separator / expression-introducing keyword. Mirrors
// cast-named-primary-ambig's guard of the same name.
bool before_allows_cast(const Node* before) {
    if (!before) return true;
    if (before->kind == NodeKind::TokenPunct) {
        switch (before->punct_id) {
            case PunctuatorId::RightParen:
            case PunctuatorId::RightBracket:
            case PunctuatorId::RightBrace:
            case PunctuatorId::Greater:
                return false;
            default:
                return true;
        }
    }
    if (before->kind == NodeKind::TokenKw) {
        switch (before->keyword_id) {
            case KeywordId::Return:
            case KeywordId::Throw:
            case KeywordId::Delete:
            case KeywordId::CoReturn:
            case KeywordId::CoYield:
            case KeywordId::CoAwait:
                return true;
            default:
                return false;
        }
    }
    // A still-UNFOLDED ParenGroup is never a callee, so it cannot be
    // taking this ParenGroup as its argument list; the shape it really
    // marks is an enclosing C-style cast — `(void*)(N*)q`. Same
    // reasoning (and the same defect) as the mirror guard in
    // cast-named-primary-ambig. #832 / #669 follow-on.
    if (before->kind == NodeKind::ParenGroup) return true;
    // A preceding folded node (NameRef, BuiltinType, …) → the
    // ParenGroup is its argument list / not a cast position.
    return false;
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
            && !is_decorated_named_type_spec(*lhs->children[0], /*at_root=*/true)) {
            return {};
        }
        // The named-leaf form needs the extra left-context gate; the
        // pure-builtin form is safe anywhere and keeps its historical
        // (unguarded) reach.
        if (!pure_builtin && i > 0 && !before_allows_cast(peek(p, i, -1))) return {};
        // `auto` is never a valid cast destination — leaves room for
        // `decltype(auto)` to form via decltype-expr instead of being
        // mis-claimed as a `(auto) operand` cast.
        if (lhs->children[0]->kind == NodeKind::BuiltinType
            && lhs->children[0]->keyword_id == KeywordId::Auto) return {};
        if (!rhs || !is_expr_kind(rhs->kind)) return {};
        // `sizeof (T) <op> ...` / `alignof (T) <op> ...` — the
        // ParenGroup belongs to the sizeof/alignof operand, not a
        // C-style cast. Defer so the sizeof rule claims `(T)` as
        // its argument first. Without this guard, `sizeof(int) + 1`
        // got eaten as `sizeof((int)+1)` (cast applied to `+1`),
        // which then failed in IR with "sizeof: type unresolved"
        // because the cast result isn't a recognised type.
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (is_kw(before, KeywordId::Sizeof)
                || is_kw(before, KeywordId::Alignof)) {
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
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_cast_builtin_rule() { return std::make_unique<CastBuiltinRule>(); }
