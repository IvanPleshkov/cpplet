#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// The trailing OperatorName of an out-of-line conversion-operator name
// `S::operator int` / `N::S::operator int` (the qualified-name rule
// keeps the components FLAT, so a namespace-qualified owner just adds
// a leading component), or null for any other qualified name.
const Node* qualified_conv_op_name(const Node& n) {
    if (n.kind != NodeKind::QualifiedName || n.children.size() < 2) return nullptr;
    const Node* m = n.children.back().get();
    if (!m || m->kind != NodeKind::OperatorName) return nullptr;
    return m;
}

// The same name inside a head `func-call` already fused with its empty
// parameter list: `CallExpr(QualifiedName(…, OperatorName), ArgList)`.
// The EMPTY ArgList is what tells a definition head from a genuine
// qualified call `S::operator int(x)`.
const Node* folded_conv_op_name(const Node& n) {
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2) return nullptr;
    const Node* callee = n.children[0].get();
    const Node* args = n.children[1].get();
    if (!callee || !args) return nullptr;
    if (args->kind != NodeKind::ArgList || !args->children.empty()) return nullptr;
    return qualified_conv_op_name(*callee);
}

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
//
// The OUT-OF-LINE definition `S::operator int() { … }` reaches the rule
// as one already-folded sibling instead: a conversion operator has no
// return type of its own, so nothing stops `func-call` (which runs far
// ahead of this rule) from reading `S::operator int` + `()` as a call,
// exactly as it does for the nullary out-of-line constructor `R::R()`
// (#548). Accept that `CallExpr(QualifiedName(…, OperatorName), empty
// ArgList)` head too and emit the same `FuncDef`, with the
// QualifiedName in the name slot — the shape `func-def` produces for
// an ordinary out-of-line member. A non-empty ArgList is a real call.
// A pointer / reference target (`S::operator int*() { … }`) keeps the
// `*` between the name and the `(`, so func-call never fuses it and the
// head arrives as a bare QualifiedName; that is the third accepted
// form, and it runs the same CB-196 wrapper loop as the in-class one.
class ConversionOpDeclRule : public Rule {
public:
    std::string_view name() const override { return "conversion-op-decl"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::OperatorName || k == NodeKind::CallExpr
            || k == NodeKind::QualifiedName;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ClassBody
            || k == NodeKind::Root
            || k == NodeKind::NamespaceBody;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!at_member_decl_start(p, i)) return {};
        const Node* head = peek(p, i);
        if (!head) return {};
        // Out-of-line definition: `func-call` already fused the head
        // and its empty parameter list into one CallExpr sibling.
        const bool folded = (head->kind == NodeKind::CallExpr);
        const bool out_of_line = (head->kind != NodeKind::OperatorName);
        if (out_of_line && p.kind == NodeKind::ClassBody) return {};
        const Node* op = folded          ? folded_conv_op_name(*head)
                       : out_of_line     ? qualified_conv_op_name(*head)
                                         : head;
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
        //   - cv-qualified target → the whole type node rides as the
        //     OperatorName's one child (#814), because a `QualifiedType`
        //     wrapper cannot be flattened into keyword_id / text.
        const Node* cv_target = conv_target_of_operator_name(*op);
        if (!builtin_form && !user_form && !cv_target) return {};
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
        while (!folded) {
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
        // The folded head already carries its (empty) parameter list;
        // `after_op` is its tail — the cv-qualifier or the body.
        const Node* pg = folded ? nullptr : p.children[after_op].get();
        if (!folded && !is_func_param_paren(pg)) return {};

        std::size_t after_pg = folded
            ? after_op
            : index_alive_offset(p, after_op, 1);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        // cv-qualifier-seq (`const` / `volatile`, either order) — #852.
        bool is_const = false;
        bool is_volatile = false;
        after_pg = absorb_cv_qualifier_seq(p, after_pg, &is_const,
                                           &is_volatile);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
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
        // Out-of-line, only the definition exists: a bare
        // `S::operator int();` is not a declaration of anything, and
        // claiming it would swallow a genuine qualified call statement.
        if (out_of_line && !is_def) return {};

        // Synthesise the implicit return-type: a `BuiltinType` for
        // builtin targets, or a `NameRef` for user-typed targets.
        NodePtr ret;
        if (cv_target) {
            // #814 — the cv-qualified target is already a complete type
            // subtree. COPY rather than move: the OperatorName goes on
            // to become the FuncDecl / FuncDef's name slot, and both
            // `scope_builder` (symbol key) and `lower_collect` (IR
            // handle) spell the name from that surviving child.
            ret = deep_copy(*cv_target);
        } else if (builtin_form) {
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
        rep->is_volatile_method = is_volatile;
        rep->is_noexcept = spec_noexcept;
        rep->children.push_back(std::move(ret));
        if (folded) {
            // Unfuse the call into (QualifiedName, empty ParamList) —
            // only now that the whole shape has matched (#501).
            NodePtr call = std::move(p.children[i]);
            rep->children.push_back(std::move(call->children[0]));
            rep->children.push_back(fresh(NodeKind::ParamList, *call, *call));
        } else if (pg->children.empty()) {
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(fresh(NodeKind::ParamList, *pg, *pg));
        } else {
            rep->children.push_back(std::move(p.children[i]));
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
