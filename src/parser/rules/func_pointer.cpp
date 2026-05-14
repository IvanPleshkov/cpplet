#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// C-style function-pointer declarators and types:
//
//   `Type (*Name)(Params) [= Init] ;`         → VarDecl with type
//                                               PointerType(FunctionType(R, Params))
//   `Type (*)(Params)`  in a type-position    → PointerType(FunctionType)
//
// The declarator shape parses with the inner `(*p)` being lifted to
// `ParenExpr(UnaryOp(*, NameRef p))` and the trailing `(params)` as a
// ParenGroup of its own. The unnamed type shape parses as
// `ParenGroup{TokenPunct *}` for the `(*)` slot.
//
// Param lists inside the trailing `(...)` may already have folded into
// a `ParamList` (via param-list rule) or remain as a single bare
// `Type` / empty. We normalise to a `ParamList` child of the synth
// `FunctionType`.

NodePtr build_function_type(NodePtr return_type, Node& params_pg) {
    auto fnt = std::make_unique<Node>();
    fnt->kind = NodeKind::FunctionType;
    fnt->start_loc = return_type->start_loc;
    fnt->end_loc = params_pg.end_loc;
    fnt->children.push_back(std::move(return_type));
    fnt->children.push_back(take_param_list_from(params_pg));
    return fnt;
}

NodePtr wrap_in_pointer(NodePtr fn_type) {
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = fn_type->start_loc;
    ptr->end_loc = fn_type->end_loc;
    ptr->children.push_back(std::move(fn_type));
    return ptr;
}

// `Type (*Name)(Params) [= Init] ;` → VarDecl.
class FuncPointerDeclRule : public Rule {
public:
    std::string_view name() const override { return "func-pointer-decl"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!is_decl_scope_kind(p.kind)
            && p.kind != NodeKind::ClassBody
            && p.kind != NodeKind::Block) return {};
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i + 1);
        if (!declarator || declarator->kind != NodeKind::ParenExpr
            || declarator->children.size() != 1) return {};
        const Node& inner = *declarator->children[0];
        if (inner.kind != NodeKind::UnaryOp
            || inner.punct_id != PunctuatorId::Star
            || inner.children.size() != 1) return {};
        const Node& name_n = *inner.children[0];
        if (name_n.kind != NodeKind::NameRef) return {};
        const Node* params_pg = peek(p, i + 2);
        if (!params_pg || params_pg->kind != NodeKind::ParenGroup) return {};

        // Optional `= Init`. Then `;` (or `,` — multi-declarator decls
        // aren't supported in this minimal slice).
        std::size_t k = i + 3;
        std::size_t init_idx = SIZE_MAX;
        if (is_punct(peek(p, k), PunctuatorId::Assign)) {
            const Node* init = peek(p, k + 1);
            if (!init || !is_expr_kind(init->kind)) return {};
            init_idx = k + 1;
            k += 2;
        }
        if (!is_punct(peek(p, k), PunctuatorId::Semicolon)) return {};

        auto fn_type = build_function_type(std::move(p.children[i]),
                                             *p.children[i + 2]);
        auto ptr = wrap_in_pointer(std::move(fn_type));

        auto vd = fresh(NodeKind::VarDecl, *ptr, *peek(p, k));
        vd->children.push_back(std::move(ptr));
        // Extract the NameRef out of the ParenExpr-UnaryOp shape.
        auto name_owned = std::move(
            p.children[i + 1]->children[0]->children[0]);
        vd->children.push_back(std::move(name_owned));
        if (init_idx != SIZE_MAX) {
            vd->children.push_back(std::move(p.children[init_idx]));
        }
        return {k + 1 - i, std::move(vd)};
    }
};

// `Type (*)(Params)` — unnamed function-pointer type, used in casts,
// template args, and conversion-operator return slots. The `(*)` slot
// parses as a `ParenGroup` whose only child is the bare `*` punctuator.
class FuncPointerTypeRule : public Rule {
public:
    std::string_view name() const override { return "func-pointer-type"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* star_pg = peek(p, i + 1);
        if (!star_pg || star_pg->kind != NodeKind::ParenGroup) return {};
        if (star_pg->children.size() != 1) return {};
        if (!is_punct(star_pg->children[0].get(), PunctuatorId::Star)) return {};
        const Node* params_pg = peek(p, i + 2);
        if (!params_pg || params_pg->kind != NodeKind::ParenGroup) return {};

        auto fn_type = build_function_type(std::move(p.children[i]),
                                             *p.children[i + 2]);
        auto ptr = wrap_in_pointer(std::move(fn_type));
        return {3, std::move(ptr)};
    }
};

}  // namespace

RulePtr make_func_pointer_decl_rule() {
    return std::make_unique<FuncPointerDeclRule>();
}
RulePtr make_func_pointer_type_rule() {
    return std::make_unique<FuncPointerTypeRule>();
}
