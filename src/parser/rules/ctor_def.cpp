#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[Name, ParenGroup, [MemInitList], Block]` → CtorDef.
namespace ctor_def_logic {

struct Match { NodePtr node; std::size_t consumed; };

// The bare name a nested-name-specifier ends in: `R` for `R`, and `Arr`
// for `Arr<T>`.
std::string_view qualifier_name(const Node& q) {
    if (q.kind == NodeKind::NameRef) return q.text;
    if (q.kind == NodeKind::TemplateId && !q.children.empty()
        && q.children[0] && q.children[0]->kind == NodeKind::NameRef) {
        return q.children[0]->text;
    }
    // `R<T>::In<U>` is a template-id over the path `R<T>::In` (#3227).
    if (q.kind == NodeKind::TemplateId && !q.children.empty()
        && q.children[0] && q.children[0]->kind == NodeKind::QualifiedName
        && !q.children[0]->children.empty()
        && q.children[0]->children.back()
        && q.children[0]->children.back()->kind == NodeKind::NameRef) {
        return q.children[0]->children.back()->text;
    }
    return {};
}

// `R::R` / `Arr<T>::Arr` / `N::R::R` — the callee half of an out-of-line
// ctor head: a nested-name-specifier whose trailing name repeats as the
// member. Requiring the qualifier and the member name to agree is what
// makes the silhouette a constructor and nothing else. #548.
//
// The QualifiedName is FLAT — `N::A::A` is one node with three NameRef
// children, not a nested pair — so the test reads the LAST TWO
// components. It used to require exactly two children, which silently
// excluded every out-of-line ctor of a class inside a namespace: the
// nullary `N::A::A() {}` stranded as loose siblings the same way #1007's
// `Vec<T>::Vec(Vec&&)` did. (`N::A::A(int)` was never affected — its
// parameter list survives as a real ParenGroup, so the non-folded branch
// below claims it, and that branch never had an arity limit.)
bool is_out_of_line_ctor_callee(const Node* callee) {
    if (!callee || callee->kind != NodeKind::QualifiedName
        || callee->children.size() < 2) return false;
    const std::size_t last = callee->children.size() - 1;
    const Node* q = callee->children[last - 1].get();
    const Node* m = callee->children[last].get();
    if (!q || !m || m->kind != NodeKind::NameRef) return false;
    const std::string_view qn = qualifier_name(*q);
    return !qn.empty() && qn == m->text;
}

// `R::R()` / `Arr<T>::Arr()` — an out-of-line constructor head with an
// EMPTY parameter list. Nothing distinguishes it from a call at parse
// time, and `func-call` fires first (the member-function form only
// escapes because its return type lets `func-def` claim the shape
// earlier), so ctor-def has to accept the already-folded
// `CallExpr(QualifiedName, ArgList)`; a non-empty ArgList is a real
// call — except for the one shape below. #548.
bool is_folded_nullary_ctor_head(const Node& n) {
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2) return false;
    const Node* args = n.children[1].get();
    if (!args) return false;
    if (args->kind != NodeKind::ArgList || !args->children.empty()) return false;
    return is_out_of_line_ctor_callee(n.children[0].get());
}

// #1007 — the SAME fold, one parameter later. An out-of-line ctor whose
// only parameter is spelled with a bare type name and a `&` / `&&` / `*`
// (`Vec<T>::Vec(Vec&& o)`, `A::A(A* p)`) hits the #713 vexing parse:
// nothing can tell `Vec && o` from a bitwise-AND without a comma, so
// `param-list` refuses the group, `func-call` claims the head, and the
// whole definition strands as `CallExpr + MemInitList + Block` — the
// class then has a MOVE CTOR WITH NO BODY and every copy-init of it
// degrades to a bitwise image. `func-param-rescue` cannot save it: it
// needs a surviving ParenExpr, and it only accepts the bodiless ctor
// silhouette inside a ClassBody. Recognise the folded form here instead,
// exactly as the nullary case above does, and hand the ArgList's single
// BinaryOp to the shared decoder. Returns that BinaryOp, or null.
const Node* folded_vexing_ctor_param(const Node& n) {
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2) return nullptr;
    if (!is_out_of_line_ctor_callee(n.children[0].get())) return nullptr;
    const Node* args = n.children[1].get();
    if (!args || args->kind != NodeKind::ArgList
        || args->children.size() != 1) return nullptr;
    const Node* inner = args->children[0].get();
    // `M::M(void (T)) {}` (#3221) reads as a call the same way, and so
    // does the unnamed parameter of `R<T>::In<U>::In(U) {}`.
    return is_vexing_param_binop(inner) || is_function_param_call(inner)
            || reads_as_unnamed_array(inner)
            || (inner && (inner->kind == NodeKind::NameRef
                          || inner->kind == NodeKind::QualifiedName
                          || inner->kind == NodeKind::TemplateId))
        ? inner : nullptr;
}

std::optional<Match> try_match(Node& p, std::size_t i) {
    const bool in_class = (p.kind == NodeKind::ClassBody);
    if (in_class && !at_member_decl_start(p, i)) return std::nullopt;
    // A `,` immediately to our left means we're in the middle of a
    // mem-init-list (`: f1(...), f2(...), …`) — the previous ctor's
    // params broke during the fixpoint and left the trailing
    // mem-inits as loose siblings. `at_member_decl_start` returns
    // true here only because the punct doesn't match its explicit
    // reject set; defend the ctor-shape match against this case so
    // a mem-init `storage_(x)` doesn't get mis-claimed as a ctor
    // `storage_(x)`. CB-100 follow-on.
    if (in_class && i > 0) {
        const Node* prev = peek(p, i, -1);
        if (is_punct(prev, PunctuatorId::Comma)) return std::nullopt;
    }
    const Node* n = peek(p, i);
    const Node* pg = peek(p, i, 1);
    if (!n) return std::nullopt;
    // The head is one sibling (`R::R()` already folded to a CallExpr)
    // or two (`Name`, `ParenGroup`).
    bool folded = false;
    const Node* vexing_param = nullptr;
    if (in_class) {
        if (n->kind != NodeKind::NameRef) return std::nullopt;
    } else {
        folded = is_folded_nullary_ctor_head(*n);
        if (!folded) {
            vexing_param = folded_vexing_ctor_param(*n);
            folded = (vexing_param != nullptr);
        }
        if (!folded && n->kind != NodeKind::QualifiedName) return std::nullopt;
        // Out-of-line ctor has no return type; a leading type-shaped
        // sibling means this is an out-of-line MEMBER FUNCTION, not a
        // constructor. Defer so `func-def` claims the right shape.
        // A type-kind sibling that ENDS a template head's
        // requires-clause (`template<class U> requires C<U> S::S(U)`)
        // is not a return type (#2010).
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (before && is_type_kind(before->kind)
                && !ends_requires_clause(p, index_alive_offset(p, i, -1))) {
                return std::nullopt;
            }
        }
    }
    if (!folded && !is_func_param_paren(pg)) return std::nullopt;

    std::size_t body_idx = index_alive_offset(p, i, folded ? 1 : 2);
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    bool spec_noexcept = false;
    NodePtr exception_condition;
    body_idx = absorb_exception_spec(p, body_idx, &spec_noexcept, &exception_condition);
    if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    // #2010 — a trailing requires-clause (`template<class U> S(U u)
    // requires C<U> : v(u) {}`), the same `expr ((&&||) expr)*` chain
    // func-def scans (#569). Keep the clause before the final body.
    // `template-decl` hoists it for a constructor template; otherwise
    // it remains the constraint of a class-template member (#2270).
    std::size_t req_kw_idx = static_cast<std::size_t>(-1);
    std::size_t req_last_idx = static_cast<std::size_t>(-1);
    if (is_kw(p.children[body_idx].get(), KeywordId::Requires)) {
        const std::size_t last = scan_requires_clause(p, body_idx);
        if (last == static_cast<std::size_t>(-1)) return std::nullopt;
        req_kw_idx = body_idx;
        req_last_idx = last;
        body_idx = index_alive_offset(p, last, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    std::size_t mil_idx = static_cast<std::size_t>(-1);
    const Node* maybe_mil = p.children[body_idx].get();
    if (maybe_mil && maybe_mil->kind == NodeKind::MemInitList) {
        mil_idx = body_idx;
        body_idx = index_alive_offset(p, body_idx, 1);
        if (body_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }
    const Node* b = p.children[body_idx].get();
    if (!b) return std::nullopt;
    // #1053 — an out-of-line explicitly-defaulted constructor
    // (`A::A() = default;`) wears `= default ;` where every other
    // out-of-line ctor wears a Block. Without this the whole
    // definition stranded as loose siblings at Root, so the class kept
    // the body-less ctor its in-class DECLARATION seeded and no member
    // constructor ever ran. Fold it to the same CtorDef the inline
    // form produces, flagged `is_defaulted` with an EMPTY Block, so
    // every consumer downstream (scope-builder, the out-of-line
    // collect) keeps seeing one shape; `collect_out_of_line_
    // constructor` reads the flag and routes it to the ONE memberwise
    // synthesis in `synthesize_implicit_constructors` instead of
    // lowering the empty block.
    std::size_t defaulted_semi = static_cast<std::size_t>(-1);
    if (b->kind != NodeKind::Block && b->kind != NodeKind::TryStmt) {
        // The in-class form is `ctor-decl`'s (it also handles
        // `= delete` and P2573's reason string); a mem-init-list and
        // `= default` are mutually exclusive.
        if (in_class || mil_idx != static_cast<std::size_t>(-1)) {
            return std::nullopt;
        }
        defaulted_semi = match_defaulted_tail(p, body_idx);
        if (defaulted_semi == static_cast<std::size_t>(-1)) {
            return std::nullopt;
        }
    }

    // Function-try-block on a constructor is legal and special:
    // the `try` wraps the mem-init-list too.
    const bool is_defaulted = (defaulted_semi != static_cast<std::size_t>(-1));
    const Node& end_node = is_defaulted ? *p.children[defaulted_semi] : *b;
    auto rep = fresh(NodeKind::CtorDef, *n, end_node);
    rep->is_noexcept = spec_noexcept;
    rep->is_defaulted = is_defaulted;
    if (folded) {
        // Unfuse the call back into (name, ParamList). Only now that the
        // whole shape has matched — a rule must not mutate before it
        // commits (#501). The parameter list is empty for `R::R()` and
        // the decoded single declarator for the #1007 vexing form.
        NodePtr call = std::move(p.children[i]);
        const bool array_param = reads_as_unnamed_array(vexing_param);
        NodePtr params = vexing_param && !array_param
                && vexing_param->kind == NodeKind::BinaryOp
            ? make_vexing_param_list(*vexing_param)
            : fresh(NodeKind::ParamList, *call, *call);
        if (array_param) {
            params->children.push_back(take_unnamed_array_param(std::move(call->children[1]->children[0])));
        } else if (vexing_param && vexing_param->kind == NodeKind::CallExpr) {
            params->children.push_back(make_function_param_decl(*vexing_param));
        } else if (vexing_param && vexing_param->kind != NodeKind::BinaryOp) {
            auto pd = fresh(NodeKind::ParamDecl, *vexing_param, *vexing_param);
            pd->children.push_back(std::move(call->children[1]->children[0]));
            params->children.push_back(std::move(pd));
        }
        rep->children.push_back(std::move(call->children[0]));
        rep->children.push_back(std::move(params));
    } else {
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(
            take_param_list_from(*p.children[index_alive_offset(p, i, 1)]));
    }
    if (exception_condition) rep->children.push_back(std::move(exception_condition));
    if (mil_idx != static_cast<std::size_t>(-1)) {
        rep->children.push_back(std::move(p.children[mil_idx]));
    }
    if (req_kw_idx != static_cast<std::size_t>(-1)) {
        rep->children.push_back(
            take_requires_clause(p, req_kw_idx, req_last_idx));
    }
    if (is_defaulted) {
        rep->children.push_back(fresh(NodeKind::Block, end_node, end_node));
    } else {
        rep->children.push_back(std::move(p.children[body_idx]));
    }
    const std::size_t last_idx = is_defaulted ? defaulted_semi : body_idx;
    return Match{std::move(rep), last_idx + 1 - i};
}

}  // namespace ctor_def_logic

namespace {

class CtorDefRule : public Rule {
public:
    std::string_view name() const override { return "ctor-def"; }
    bool accepts_first_kind(NodeKind k) const override {
        // CallExpr: `R::R()` where func-call folded the empty
        // parameter list into a call before ctor-def could see it.
        return k == NodeKind::NameRef || k == NodeKind::QualifiedName
            || k == NodeKind::CallExpr;
    }
    bool accepts_second_kind(NodeKind k) const override {
        // ParenExpr: `Cls(nullptr_t)` where paren-expr folded
        // `(nullptr_t)` before ctor-def could see the
        // (NameRef)-as-type shape. is_func_param_paren accepts.
        // Block / MemInitList / TryStmt / TokenKw (`noexcept`): the
        // folded `R::R()` head occupies only ONE sibling, so what sits
        // at position 1 is already the ctor's tail.
        // TokenPunct (`=`): the folded `R::R() = default;` head also
        // occupies one sibling, and what follows it is the `= default`
        // tail rather than a body. #1053.
        // NoexceptExpr: `R::R() noexcept(cond) {}` — the folded head
        // again, with the specification the noexcept-operator rule has
        // folded too (`absorb_exception_spec` reads its operand back as
        // the condition). #3205.
        return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr
            || k == NodeKind::NoexceptExpr
            || k == NodeKind::Block || k == NodeKind::MemInitList
            || k == NodeKind::TryStmt || k == NodeKind::TokenKw
            || k == NodeKind::TokenPunct;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::ClassBody
            || k == NodeKind::Root
            || k == NodeKind::NamespaceBody;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = ctor_def_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_ctor_def_rule() { return std::make_unique<CtorDefRule>(); }
