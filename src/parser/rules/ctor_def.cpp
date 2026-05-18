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
    bool accepts_first_kind(NodeKind k) const override {
        // In-class: NameRef (the class's own name).
        // Out-of-line: QualifiedName (`Foo::Foo`).
        return k == NodeKind::NameRef || k == NodeKind::QualifiedName;
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ClassBody
            || k == NodeKind::Root
            || k == NodeKind::NamespaceBody;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const bool in_class = (p.kind == NodeKind::ClassBody);
        if (in_class && !at_member_decl_start(p, i)) return {};
        const Node* n = peek(p, i);
        const Node* pg = peek(p, i, 1);
        if (!n) return {};
        if (in_class) {
            if (n->kind != NodeKind::NameRef) return {};
        } else {
            if (n->kind != NodeKind::QualifiedName) return {};
            // Out-of-line ctor has no return type; a leading
            // type-shaped sibling means this is an out-of-line
            // MEMBER FUNCTION, not a constructor. Defer so
            // `func-def` claims the right shape.
            if (i > 0) {
                const Node* before = peek(p, i, -1);
                if (before && is_type_kind(before->kind)) {
                    return {};
                }
            }
        }
        if (!is_func_param_paren(pg)) return {};

        std::size_t body_idx = index_alive_offset(p, i, 2);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        // Optional `noexcept` / `throw(...)` exception spec sits
        // between `)` and the MemInitList / body.
        bool spec_noexcept = false;
        body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept);
        if (body_idx == static_cast<std::size_t>(-1)) return {};
        std::size_t mil_idx = static_cast<std::size_t>(-1);
        const Node* maybe_mil = p.children[body_idx].get();
        if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) {
            mil_idx = body_idx;
            body_idx = index_alive_offset(p, body_idx, 1);
            if (body_idx == static_cast<std::size_t>(-1)) return {};
        }
        const Node* b = p.children[body_idx].get();
        // Function-try-block on a constructor is legal and special:
        // the `try` wraps the mem-init-list too. The TryStmt sits
        // in the body slot; the MemInitList (if any) still precedes
        // it.
        if (!b || (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt)) return {};

        auto rep = fresh(NodeKind::CtorDef, *n, *b);
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(take_param_list_from(*p.children[index_alive_offset(p, i, 1)]));
        if (mil_idx != static_cast<std::size_t>(-1)) {
            rep->children.push_back(std::move(p.children[mil_idx]));
        }
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_ctor_def_rule() { return std::make_unique<CtorDefRule>(); }
