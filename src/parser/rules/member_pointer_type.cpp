#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, ClassName, ::, *]` → `MemberPointerType`. ClassName is a
// NameRef or QualifiedName naming the owning class. Trailing context
// must be a declarator slot — either a NameRef (regular member-pointer
// variable: `int Foo::* p;`) or `(` (function-typed member pointer:
// `int (Foo::*pfn)(int);` — the inner paren we never actually folded
// because the bare name appears right after; for the common `T C::*
// name;` form a Name follows directly).
//
// Must run before `pointer-type` so the `*` here is interpreted as
// part of the member-pointer declarator rather than the start of a
// standalone pointer type.
class MemberPointerTypeRule : public Rule {
public:
    std::string_view name() const override { return "member-pointer-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef || k == NodeKind::QualifiedName || k == NodeKind::TemplateId; }
    bool accepts_third_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_third_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::ScopeResolution; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* cls = peek(p, i, 1);
        const Node* sep = peek(p, i, 2);
        const Node* star = peek(p, i, 3);
        if (!t || !is_type_kind(t->kind)) return {};
        // `S::operator int C::*() { … }`: `conversion-op-decl` reads the layers.
        if (t->kind == NodeKind::QualifiedName && !t->children.empty() && t->children.back()
            && t->children.back()->kind == NodeKind::OperatorName) return {};
        if (!cls || (cls->kind != NodeKind::NameRef
                      && cls->kind != NodeKind::QualifiedName
                      && cls->kind != NodeKind::TemplateId)) return {};
        if (!is_punct(sep, PunctuatorId::ScopeResolution)) return {};
        if (!is_punct(star, PunctuatorId::Star)) return {};

        // Right-context guard: the next slot must be a NameRef (the
        // member-pointer's own variable name) or a ParenGroup (for
        // the function-pointer-member shape after the inner name has
        // been swallowed elsewhere). Type-only contexts — `using A
        // = int S::*;`, `using A = int S::*[3];`, parameter types
        // — have no declarator name; recognise the type-terminator
        // punctuators (`;`, `,`, `)`, `>`, `>>`, `...`, `=`, `&`, `&&`)
        // there.
        const Node* next = peek(p, i, 4);
        // Prefolding removes the closing ')' from sizeof(type-id),
        // alignof(type-id), and unnamed parameter groups (#2322).
        if (!next && p.kind != NodeKind::ParenGroup
            && p.kind != NodeKind::TemplateArgList) return {};
        const bool body_follows = next
            && (next->kind == NodeKind::Block || next->kind == NodeKind::TryStmt)
            && left_is_trailing_return_arrow(p, i);
        // `int C::* operator+(…)`, `int C::* S::f()`, `int C::* v<int> = …`.
        if (next && !body_follows && next->kind != NodeKind::NameRef
            && next->kind != NodeKind::OperatorName
            && next->kind != NodeKind::QualifiedName
            && next->kind != NodeKind::TemplateId
            && next->kind != NodeKind::ParenGroup
            && next->kind != NodeKind::BracketGroup   // `S<int C::*[3]>`
            && !is_kw(next, KeywordId::Const)
            && !is_kw(next, KeywordId::Volatile)) {
            if (next->kind != NodeKind::TokenPunct) return {};
            switch (next->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                case PunctuatorId::Greater:
                case PunctuatorId::RightShift:
                case PunctuatorId::Ellipsis:
                case PunctuatorId::Assign:
                case PunctuatorId::Star:
                case PunctuatorId::Amp:
                case PunctuatorId::LogicalAnd:
                    break;
                default:
                    return {};
            }
        }

        // Left-context guard mirrors pointer-type: refuse when the
        // preceding slot is an Expr (rare and ambiguous).
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && is_expr_kind(prev->kind)) return {};
        }

        auto rep = fresh(NodeKind::MemberPointerType, *t, *star);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 3) + 1 - i, std::move(rep), {}, {}};
    }
};

// The same for a type that the main fixpoint composes, `In<1 + 2> C::*`.
class LateMemberPointerTypeRule : public MemberPointerTypeRule {
public:
    std::string_view name() const override { return "late-member-pointer-type"; }
};

}  // namespace

RulePtr make_member_pointer_type_rule() {
    return std::make_unique<MemberPointerTypeRule>();
}

RulePtr make_late_member_pointer_type_rule() {
    return std::make_unique<LateMemberPointerTypeRule>();
}
