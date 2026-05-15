#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Name, ParenGroup, [MemInitList], Block]` → CtorDef. Two flavours:
//   - inline in a `ClassBody`: Name is a plain NameRef (the class's
//     own name; semantics later validates).
//   - out-of-line at file/namespace scope: Name is a `QualifiedName`
//     like `Foo::Foo` — the path before the last `::` names the class.
class CtorDefRule : public Rule {
public:
    std::string_view name() const override { return "ctor-def"; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const bool in_class = (p.kind == NodeKind::ClassBody);
        const bool out_of_line = is_decl_scope_kind(p.kind);
        if (!in_class && !out_of_line) return {};
        if (in_class && !at_member_decl_start(p, i)) return {};
        const Node* n = peek(p, i);
        const Node* pg = peek(p, i + 1);
        if (!n) return {};
        if (in_class) {
            if (n->kind != NodeKind::NameRef) return {};
        } else {
            if (n->kind != NodeKind::QualifiedName) return {};
        }
        if (!is_func_param_paren(pg)) return {};

        std::size_t body_idx = i + 2;
        const Node* maybe_mil = peek(p, body_idx);
        if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) ++body_idx;
        const Node* b = peek(p, body_idx);
        // Function-try-block on a constructor is legal and special:
        // the `try` wraps the mem-init-list too. The TryStmt sits
        // in the body slot; the MemInitList (if any) still precedes
        // it.
        if (!b || (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt)) return {};

        auto rep = fresh(NodeKind::CtorDef, *n, *b);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(take_param_list_from(*p.children[i + 1]));
        if (body_idx == i + 3) {
            rep->children.push_back(std::move(p.children[i + 2]));  // MemInitList
        }
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ctor_def_rule() { return std::make_unique<CtorDefRule>(); }
