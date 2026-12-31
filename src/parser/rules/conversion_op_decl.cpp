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
// implicit return type from the OperatorName's one child (the
// conversion-type-id) and emits a standard `FuncDecl` so the
// scope-builder / overload pass treat it uniformly.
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
        // A conversion-function-id: the whole conversion-type-id rides
        // as the OperatorName's one child — builtin, named, cv-qualified,
        // template-id or qualified (#814 / #1217 / #1223 r2: ONE
        // encoding, so this rule no longer reads a flat `keyword_id` /
        // `text` form).
        const Node* cv_target = conv_target_of_operator_name(*op);
        if (!cv_target) return {};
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
        // `C::*` and the cv of a pointer are such layers as well.
        struct Wrap {
            enum { Ptr, LRef, RRef, Member, Const, Volatile } kind;
            const Node* of_class = nullptr;
        };
        std::vector<Wrap> wraps;
        while (!folded) {
            const Node* w = p.children[after_op].get();
            if (!w) break;
            std::size_t slots = 1;
            if (is_punct(w, PunctuatorId::Star)) {
                wraps.push_back({Wrap::Ptr});
            } else if (is_punct(w, PunctuatorId::Amp)) {
                wraps.push_back({Wrap::LRef});
            } else if (is_punct(w, PunctuatorId::LogicalAnd)) {
                wraps.push_back({Wrap::RRef});
            } else if (is_kw(w, KeywordId::Const) || is_kw(w, KeywordId::Volatile)) {
                wraps.push_back({w->keyword_id == KeywordId::Const ? Wrap::Const : Wrap::Volatile});
            } else if ((w->kind == NodeKind::NameRef || w->kind == NodeKind::QualifiedName
                        || w->kind == NodeKind::TemplateId)
                       && is_punct(peek(p, after_op, 1), PunctuatorId::ScopeResolution)
                       && is_punct(peek(p, after_op, 2), PunctuatorId::Star)) {
                wraps.push_back({Wrap::Member, w});
                slots = 3;
            } else {
                break;
            }
            after_op = index_alive_offset(p, after_op, slots);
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
        // H5 r1 — ref-qualifier (`&` / `&&`, [dcl.decl]/4), after the
        // cv-qualifier-seq: recorded on the FuncDecl / FuncDef's
        // `punct_id`, the slot `func-def` stamps for an ordinary
        // member and `lower_collect` reads (CB-162). Before this the
        // rule refused the shape and `operator int() &&` stayed
        // unfolded tokens — no conversion function at all (#1894).
        PunctuatorId ref_qual{};
        if (const Node* rq = p.children[after_pg].get();
            rq && rq->kind == NodeKind::TokenPunct
            && (rq->punct_id == PunctuatorId::Amp
                || rq->punct_id == PunctuatorId::LogicalAnd)) {
            ref_qual = rq->punct_id;
            after_pg = index_alive_offset(p, after_pg, 1);
            if (after_pg == static_cast<std::size_t>(-1)) return {};
        }
        // Optional `noexcept` / `throw(...)` exception spec.
        bool spec_noexcept = false;
        NodePtr exception_condition;
        after_pg = absorb_exception_spec(p, after_pg, &spec_noexcept,
                                         &exception_condition);
        if (after_pg == static_cast<std::size_t>(-1)) return {};
        bool is_final = false, is_override = false;
        while (true) {
            const Node* t2 = p.children[after_pg].get();
            if (t2 && t2->kind == NodeKind::NameRef
                && (t2->text == "override" || t2->text == "final")) {
                (t2->text == "final" ? is_final : is_override) = true;
                after_pg = index_alive_offset(p, after_pg, 1);
                if (after_pg == static_cast<std::size_t>(-1)) return {};
                continue;
            }
            break;
        }
        // Trailing requires-clause — part of the declarator, so it
        // comes before the body, the `;` and a `= delete`
        // ([dcl.decl.general]/1, [class.mem.general]/1):
        // `operator int() const requires (C<T>) { … }`. The rule used
        // to stop at the `requires` keyword, the whole member stayed
        // raw tokens and the class had no such conversion function at
        // all (#2530). Same scan / take pair as func-def / func-decl.
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_last_idx = SIZE_MAX;
        if (is_kw(p.children[after_pg].get(), KeywordId::Requires)) {
            const std::size_t last = scan_requires_clause(p, after_pg);
            if (last == static_cast<std::size_t>(-1)) return {};
            req_kw_idx = after_pg;
            req_last_idx = last;
            after_pg = index_alive_offset(p, last, 1);
            if (after_pg == static_cast<std::size_t>(-1)) return {};
        }
        // Accept either a trailing `;` (decl-only — emit FuncDecl)
        // or a trailing `{ ... }` (definition — emit FuncDef). The
        // canonical std-side shape for `explicit operator bool()
        // const noexcept { return has_value_; }` ships as a
        // definition; the DECL-only path was insufficient.
        bool is_deleted = false;
        std::string_view deleted_reason;
        const Node* const after_assign = is_punct(p.children[after_pg].get(), PunctuatorId::Assign)
            ? peek(p, after_pg, 1) : nullptr;
        const bool is_pure_virtual = after_assign && after_assign->kind == NodeKind::IntegerLit
            && after_assign->int_value == 0;   // `virtual operator int() = 0;`
        if (is_pure_virtual) {
            after_pg = index_alive_offset(p, after_pg, 2);
            if (after_pg == SIZE_MAX) return {};
        } else if (is_kw(after_assign, KeywordId::Delete)) {
            is_deleted = true;
            after_pg = index_alive_offset(p, after_pg, 2);
            if (after_pg == SIZE_MAX) return {};
            const Node* reason = p.children[after_pg].get();
            if (reason && (reason->kind == NodeKind::ParenGroup
                           || reason->kind == NodeKind::ParenExpr)
                && reason->children.size() == 1 && reason->children[0]
                && reason->children[0]->kind == NodeKind::StringLit) {
                deleted_reason = reason->children[0]->text;
                after_pg = index_alive_offset(p, after_pg, 1);
                if (after_pg == SIZE_MAX) return {};
            }
        }
        const Node* term = p.children[after_pg].get();
        const bool is_def = (term && term->kind == NodeKind::Block);
        if (is_def ? is_pure_virtual : !is_punct(term, PunctuatorId::Semicolon)) return {};
        // Out-of-line, only the definition exists: a bare
        // `S::operator int();` is not a declaration of anything, and
        // claiming it would swallow a genuine qualified call statement.
        if (out_of_line && !is_def) return {};

        // Synthesise the implicit return type from the target. It is
        // already a complete type subtree; COPY rather than move: the
        // OperatorName goes on to become the FuncDecl / FuncDef's name
        // slot, and both `scope_builder` (symbol key) and
        // `lower_collect` (IR handle) spell the name from that
        // surviving child.
        NodePtr ret = deep_copy(*cv_target);
        // CB-196 — wrap the base return type with PointerType /
        // ReferenceType layers in declaration order (innermost
        // first). `operator T**()` → `PointerType(PointerType(T))`.
        for (const Wrap& w : wraps) {
            NodePtr wrapped;
            if (w.kind == Wrap::Ptr) {
                wrapped = fresh(NodeKind::PointerType, *op, *op);
            } else if (w.kind == Wrap::Member) {
                wrapped = fresh(NodeKind::MemberPointerType, *op, *w.of_class);
                wrapped->children.push_back(std::move(ret));
                wrapped->children.push_back(deep_copy(*w.of_class));
                ret = std::move(wrapped);
                continue;
            } else if (w.kind == Wrap::Const || w.kind == Wrap::Volatile) {
                wrapped = fresh(NodeKind::QualifiedType, *op, *op);
                wrapped->keyword_id = w.kind == Wrap::Const ? KeywordId::Const : KeywordId::Volatile;
            } else {
                wrapped = fresh(NodeKind::ReferenceType, *op, *op);
                wrapped->punct_id = (w.kind == Wrap::LRef)
                    ? PunctuatorId::Amp
                    : PunctuatorId::LogicalAnd;
            }
            wrapped->children.push_back(std::move(ret));
            ret = std::move(wrapped);
        }
        // #1223 — the declarator is part of the conversion-type-id
        // ([class.conv.fct]/1): `operator W&` and `operator W` are two
        // DIFFERENT conversion functions a class may declare side by
        // side. Before this the `*` / `&` / `&&` lived on the return
        // type only, so both spelled `operator W` and filed as ONE
        // overload set under one key. Re-ride the WHOLE target as the
        // OperatorName's one child — the #814 encoding, which every
        // name consumer already reads through `conv_target_of_operator_
        // name` + `spell_conversion_target`. The node lives in `p`
        // (inline, or the leaf of the out-of-line QualifiedName).
        if (!wraps.empty()) {
            Node* mop = const_cast<Node*>(op);
            mop->children.clear();
            mop->children.push_back(deep_copy(*ret));
        }

        const NodeKind out_kind = is_def
            ? NodeKind::FuncDef
            : NodeKind::FuncDecl;
        auto rep = fresh(out_kind, *op, *term);
        if (is_const) rep->keyword_id = KeywordId::Const;
        rep->punct_id = ref_qual;
        rep->is_volatile_method = is_volatile;
        rep->is_final = is_final;
        rep->is_override = is_override;
        rep->is_noexcept = spec_noexcept;
        rep->is_deleted = is_deleted;
        rep->is_pure_virtual = is_pure_virtual;
        rep->deleted_reason = deleted_reason;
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
        // Last, as func-def / func-decl place them.
        if (exception_condition) rep->children.push_back(std::move(exception_condition));
        if (req_kw_idx != SIZE_MAX) {
            rep->children.push_back(
                take_requires_clause(p, req_kw_idx, req_last_idx));
        }
        return {after_pg + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_conversion_op_decl_rule() {
    return std::make_unique<ConversionOpDeclRule>();
}
