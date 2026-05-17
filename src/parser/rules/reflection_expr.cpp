#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `^^ operand` (C++26 reflection operator) → `ReflectionExpr(operand)`.
// Operand per [expr.reflect]:
//
//   ::                     — reflects the global namespace
//   namespace-name         — NameRef / QualifiedName naming a namespace
//   type-id                — any type-shape node (BuiltinType, NameRef
//                            naming a type, PointerType, TemplateId, …)
//   id-expression          — NameRef / QualifiedName naming a variable,
//                            function, member, template, enumerator
//
// At parse time we can't yet tell namespace-name / type-id / id-expr
// apart (they all flow through the same NameRef-or-QualifiedName /
// type-shape rules upstream). The reflection-operator rule accepts
// any single Expr-or-Type-kind operand; the `^^X` semantics pass
// resolves what `X` actually names against the symbol table.
//
// Special case: `^^::` — operand is the lone `::` scope-resolution
// punct, which by itself doesn't fold to any AST node. We catch
// that shape directly by detecting `[CatEars, ScopeResolution]`
// and synthesising a `NameRef("::")` operand.
class ReflectionExprRule : public Rule {
public:
    std::string_view name() const override { return "reflection-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::CatEars;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* op = peek(p, i);
        const Node* operand = peek(p, i, 1);
        const Node* after_operand = peek(p, i, 2);
        if (!is_punct(op, PunctuatorId::CatEars)) return {};
        if (!operand) return {};

        // Defer when the operand looks like the start of a
        // template-id (`^^Tmpl<args>`). `template-id-typed`
        // hasn't run yet on this raw `NameRef <` sequence, so
        // firing now would consume just the bare NameRef and
        // leave `<args>` orphaned. Waiting lets template-id-typed
        // form the TemplateId first; on the next pass we fire
        // with the full `^^TemplateId` operand.
        if (operand->kind == NodeKind::NameRef
            && is_punct(after_operand, PunctuatorId::Less)) {
            return {};
        }
        // Same shape for qualified names — `^^ns::Tmpl<args>`.
        if (operand->kind == NodeKind::QualifiedName
            && is_punct(after_operand, PunctuatorId::Less)) {
            return {};
        }

        // `^^::` — reflect the global namespace.
        if (is_punct(operand, PunctuatorId::ScopeResolution)) {
            auto nm = std::make_unique<Node>();
            nm->kind = NodeKind::NameRef;
            nm->start_loc = operand->start_loc;
            nm->end_loc = operand->end_loc;
            nm->text = "::";
            auto rep = fresh(NodeKind::ReflectionExpr, *op, *operand);
            rep->children.push_back(std::move(nm));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }

        // Any single type-shape or expr-shape operand. The most
        // common entries:
        //   - NameRef / QualifiedName  (id-expr or namespace/type name)
        //   - BuiltinType              (`^^int`)
        //   - PointerType / etc.       (`^^const Foo*`)
        //   - TemplateId               (`^^std::vector<int>`)
        if (!is_type_kind(operand->kind) && !is_expr_kind(operand->kind)) {
            return {};
        }

        auto rep = fresh(NodeKind::ReflectionExpr, *op, *operand);
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_reflection_expr_rule() {
    return std::make_unique<ReflectionExprRule>();
}
