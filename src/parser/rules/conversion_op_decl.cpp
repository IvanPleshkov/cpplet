#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[OperatorName(<type>), ParenGroup-empty, [const]?, ;]` inside a
// ClassBody → conversion-operator declaration. Synthesises the
// implicit return type from the OperatorName's keyword_id +
// type_modifiers and emits a standard `FuncDecl` so the
// scope-builder / overload pass treat it uniformly.
//
// Only fires when the OperatorName names a BuiltinType keyword
// (Int / Bool / Char / Float / Double / Void / Auto). Conversion to
// user-typed targets (e.g. `operator MyClass()`) requires a NameRef
// argument and is out of scope here; the existing operator-name
// rule already accepts only TokenPunct / ParenGroup-empty /
// BracketGroup-empty / new / delete / BuiltinType, so a user-typed
// target wouldn't fold into OperatorName in the first place.
class ConversionOpDeclRule : public Rule {
public:
    std::string_view name() const override { return "conversion-op-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::OperatorName; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ClassBody
            || k == NodeKind::Root
            || k == NodeKind::NamespaceBody;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!at_member_decl_start(p, i)) return {};
        const Node* op = peek(p, i);
        if (!op || op->kind != NodeKind::OperatorName) return {};
        // Conversion-operator forms recognised here:
        //   - builtin target  → keyword_id is a primary type kw
        //   - user-typed target → text is the type's name
        const bool builtin_form =
            op->keyword_id != KeywordId::Invalid
            && op->keyword_id != KeywordId::New
            && op->keyword_id != KeywordId::Delete
            && op->punct_id == PunctuatorId::Invalid;
        const bool user_form =
            !op->text.empty()
            && op->punct_id == PunctuatorId::Invalid
            && op->keyword_id == KeywordId::Invalid;
        if (!builtin_form && !user_form) return {};
        // CB-196 — pointer / reference target. The operator-name
        // rule absorbs only the bare type-name (BuiltinType /
        // NameRef), so `operator T*()`, `operator T&()`,
        // `operator T&&()` parse as `[OperatorName(<type>), *, (),
        // …]` (or `&` / `&&`). Detect the wrapper punct between the
        // operator-name and the ParenGroup so we can synthesise the
        // proper return-type wrapper (PointerType / ReferenceType)
        // for the FuncDef / FuncDecl. Multiple stacked wrappers
        // (`operator T**()`) are accepted via a loop.
        std::size_t after_op = index_alive_offset(p, i, 1);
        if (after_op == static_cast<std::size_t>(-1)) return {};
        struct Wrap { enum { Ptr, LRef, RRef } kind; };
        std::vector<Wrap> wraps;
        while (true) {
            const Node* w = p.children[after_op].get();
            if (!w || w->kind != NodeKind::TokenPunct) break;
            if (w->punct_id == PunctuatorId::Star) {
                wraps.push_back({Wrap::Ptr});
            } else if (w->punct_id == PunctuatorId::Amp) {
                wraps.push_back({Wrap::LRef});
            } else if (w->punct_id == PunctuatorId::LogicalAnd) {
                wraps.push_back({Wrap::RRef});
            } else {
                break;
            }
            after_op = index_alive_offset(p, after_op, 1);
            if (after_op == static_cast<std::size_t>(-1)) return {};
        }
        const Node* pg = p.children[after_op].get();
        if (!is_func_param_paren(pg)) return {};

        std::size_t after_pg = index_alive_offset(p, after_op, 1);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        bool is_const = false;
        if (is_kw(p.children[after_pg].get(), KeywordId::Const)) {
            is_const = true;
            after_pg = index_alive_offset(p, after_pg, 1);
            if (after_pg == static_cast<std::size_t>(-1)) return {};
        }
        // Optional `noexcept` / `throw(...)` exception spec.
        bool spec_noexcept = false;
        after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        while (true) {
            const Node* t2 = p.children[after_pg].get();
            if (t2 && t2->kind == NodeKind::NameRef
                && (t2->text == "override" || t2->text == "final")) {
                after_pg = index_alive_offset(p, after_pg, 1);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
                continue;
            }
            break;
        }
        // Accept either a trailing `;` (decl-only — emit FuncDecl)
        // or a trailing `{ ... }` (definition — emit FuncDef). The
        // canonical std-side shape for `explicit operator bool()
        // const noexcept { return has_value_; }` ships as a
        // definition; the DECL-only path was insufficient.
        const Node* term = p.children[after_pg].get();
        const bool is_def = (term && term->kind == NodeKind::Block);
        if (!is_def && !is_punct(term, PunctuatorId::Semicolon)) return {};

        // Synthesise the implicit return-type: a `BuiltinType` for
        // builtin targets, or a `NameRef` for user-typed targets.
        NodePtr ret;
        if (builtin_form) {
            ret = fresh(NodeKind::BuiltinType, *op, *op);
            ret->keyword_id = op->keyword_id;
            ret->type_modifiers = op->type_modifiers;
        } else {
            ret = fresh(NodeKind::NameRef, *op, *op);
            ret->text = op->text;
        }
        // CB-196 — wrap the base return type with PointerType /
        // ReferenceType layers in declaration order (innermost
        // first). `operator T**()` → `PointerType(PointerType(T))`.
        for (const Wrap& w : wraps) {
            NodePtr wrapped;
            if (w.kind == Wrap::Ptr) {
                wrapped = fresh(NodeKind::PointerType, *op, *op);
            } else {
                wrapped = fresh(NodeKind::ReferenceType, *op, *op);
                wrapped->punct_id = (w.kind == Wrap::LRef)
                    ? PunctuatorId::Amp
                    : PunctuatorId::LogicalAnd;
            }
            wrapped->children.push_back(std::move(ret));
            ret = std::move(wrapped);
        }

        const NodeKind out_kind = is_def
            ? NodeKind::FuncDef
            : NodeKind::FuncDecl;
        auto rep = fresh(out_kind, *op, *term);
        if (is_const) rep->keyword_id = KeywordId::Const;
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(ret));
        rep->children.push_back(std::move(p.children[i]));
        if (pg->children.empty()) {
            rep->children.push_back(fresh(NodeKind::ParamList, *pg, *pg));
        } else {
            rep->children.push_back(std::move(p.children[after_op]->children[0]));
        }
        if (is_def) {
            rep->children.push_back(std::move(p.children[after_pg]));
        }
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_conversion_op_decl_rule() {
    return std::make_unique<ConversionOpDeclRule>();
}
