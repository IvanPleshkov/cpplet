#include "parser/ast.h"
#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

// template_decl.cpp — the parameters of a template-head between its `<`
// and `>`; null and `p` untouched when they do not parse.
namespace template_param_list_logic {
NodePtr try_match_params(Node& p, std::size_t lt_idx, std::size_t gt_idx,
                         const Node& start);
}

namespace {

// #2805 — an init-capture's initializer may be `= e`, `{e}` or `(e)`
// ([expr.prim.lambda.capture]/1). The two direct forms reach the
// capture list already folded as a call, `CallExpr(NameRef v,
// InitList(e))` / `CallExpr(NameRef q, ArgList(e))` — a capture list
// holds no expressions, so inside it that silhouette can only be an
// init-capture. Returns the captured name and sets `*init` to `e`;
// nullptr for any other shape. Exactly one element: `auto v{a, b}`,
// `auto v{}`, `auto v{{e}}` and `auto q(a, b)` deduce nothing, so those
// stay unfolded and loud. The element is handed on bare, the node an
// `= e` capture carries: the capture's type is deduced from it the same
// way for all three forms ([dcl.type.auto.deduct]/2).
const Node* direct_init_capture(const Node* x, const Node** init) {
    if (!x || x->kind != NodeKind::CallExpr || x->children.size() != 2)
        return nullptr;
    const Node* name = x->children[0].get();
    const Node* list = x->children[1].get();
    if (!name || name->kind != NodeKind::NameRef || !list) return nullptr;
    if (list->kind != NodeKind::InitList && list->kind != NodeKind::ArgList)
        return nullptr;
    if (list->children.size() != 1 || !list->children[0]) return nullptr;
    const Node* e = list->children[0].get();
    if (!is_expr_kind(e->kind) || e->kind == NodeKind::InitList
        || e->kind == NodeKind::PackExpansion) return nullptr;
    *init = e;
    return name;
}

// #723 — decode the "vexing parse" silhouette a lambda's SINGLE
// parameter collapses into when its type is a bare class name:
// `[&](N* p) {…}` reaches us as `ParenGroup{BinaryOp(*, N, p)}`
// because `binary-op` folds the group's contents before `lambda-expr`
// gets to claim it, and nothing marks a lambda's declarator parens as
// a param-list context (close_frame's `Type Name (` silhouette has no
// counterpart for `] (`). `take_param_list_from` has no arm for a
// BinaryOp child, so the parameter was dropped SILENTLY — the body's
// uses of the name then became undeclared, or (inside a template
// instantiation, where the undeclared-name validator doesn't reach)
// degraded into an unrelated overload-resolution failure.
//
// Same shape `func-param-rescue` decodes for `void f(N& p);` (#713),
// but here the lambda introducer has already proven the parens are a
// declarator, so no left-context gating is needed. Returns null when
// the group isn't that shape — the caller then falls back to
// `take_param_list_from`.
NodePtr decode_vexing_lambda_param(const Node& pg_node) {
    if (pg_node.kind != NodeKind::ParenGroup) return nullptr;
    if (pg_node.children.size() != 1 || !pg_node.children[0]) return nullptr;
    const Node& inner = *pg_node.children[0];
    if (inner.kind != NodeKind::BinaryOp) return nullptr;
    if (inner.punct_id != PunctuatorId::Amp
        && inner.punct_id != PunctuatorId::Star
        && inner.punct_id != PunctuatorId::LogicalAnd) return nullptr;
    if (inner.children.size() != 2
        || !inner.children[0] || !inner.children[1]) return nullptr;
    if (!is_type_kind(inner.children[0]->kind)) return nullptr;
    if (inner.children[1]->kind != NodeKind::NameRef) return nullptr;
    const Node& lhs = *inner.children[0];
    const Node& rhs = *inner.children[1];
    // `&&` stamps the rvalue-ref marker so deduction's forwarding-ref
    // special case still fires (mirrors func-param-rescue).
    auto wrap = fresh(inner.punct_id == PunctuatorId::Star
                          ? NodeKind::PointerType
                          : NodeKind::ReferenceType,
                      lhs, lhs);
    if (wrap->kind == NodeKind::ReferenceType) wrap->punct_id = inner.punct_id;
    wrap->children.push_back(deep_copy(lhs));
    auto pd = fresh(NodeKind::ParamDecl, lhs, rhs);
    pd->children.push_back(std::move(wrap));
    pd->children.push_back(deep_copy(rhs));
    auto pl = fresh(NodeKind::ParamList, pg_node, pg_node);
    pl->children.push_back(std::move(pd));
    return pl;
}

// `[](K[3], E) {…}`, `[](K, K[2], auto... x) {…}`: `param-list` leaves a list with an unnamed
// array of a named type alone, since such an entry reads as a subscript. Behind a
// lambda-introducer it is a parameter. False: there is one, and the list does not fold.
bool fold_list_with_unnamed_arrays(Node& group) {
    bool found = false;
    for (std::size_t k = 0; k < group.children.size(); ++k) {
        if (!group.children[k] || !is_array_slot(group, k)) continue;
        group.children[k] = take_unnamed_array_param(std::move(group.children[k]));
        found = true;
    }
    if (!found) return true;
    static const RulePtr param_list = make_param_list_rule();
    NodePtr list = param_list->apply(group, 0).replacement;
    if (!list) return false;
    group.children.clear();
    group.children.push_back(std::move(list));
    return true;
}

// `[captures] (params) [-> R] body` → LambdaExpr. Captures live in
// a `BracketGroup`; params in a `ParenGroup`; body is a Block (or a
// function-try-block via TryStmt, mirroring FuncDef). The trailing
// return type is optional.
//
// The rule fires anywhere a BracketGroup has not been claimed as a
// subscript — subscript-expr requires a leading operand, so an
// orphan BracketGroup followed by ParenGroup + Block is a lambda by
// the time we get here.
class LambdaExprRule : public Rule {
public:
    std::string_view name() const override { return "lambda-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::BracketGroup; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* bg = peek(p, i);
        if (!bg || bg->kind != NodeKind::BracketGroup) return {};
        // Lambda introducer can't follow an Expr — that would be a
        // subscript, already absorbed by subscript-expr. The `(c)` of
        // `if (c) [&]<int N>(…) { … }(a);` is no operand.
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (before && is_expr_kind(before->kind) && !opens_braceless_body(p, i, -1)) return {};
            // `auto [a, b]{e};` — a structured binding (#2554).
            if (is_binding_identifier_list(p, i)) return {};
            // …nor an array-new bound: `new int[n]{1,2,3}` (#687).
            // `[n]` reads exactly like a by-value capture list and
            // `{1,2,3}` like a body, so without this the whole
            // new-expression became a LambdaExpr and the enclosing
            // declaration was dropped. A lambda introducer never
            // follows `new Type`, so the two-slot left walk is safe.
            if (before && is_type_kind(before->kind)
                && is_kw(peek(p, i, -2), KeywordId::New)) {
                return {};
            }
            // #3103 — the same with the type still a raw
            // `decltype ( … )` (decltype-expr ranks below us) or with
            // cv-qualifiers on either side of it:
            // `new decltype(x)[n]{40, 2}`, `new const int[n]{1, 2}`.
            if (before) {
                auto is_cv = [](const Node* n) {
                    return is_kw(n, KeywordId::Const)
                        || is_kw(n, KeywordId::Volatile);
                };
                long k = -1;
                while (is_cv(peek(p, i, k))) --k;
                const Node* t = peek(p, i, k);
                bool type_here = t && is_type_kind(t->kind);
                if (!type_here && t
                    && (t->kind == NodeKind::ParenGroup
                        || t->kind == NodeKind::ParenExpr)
                    && is_kw(peek(p, i, k - 1), KeywordId::Decltype)) {
                    type_here = true;
                    --k;
                }
                if (type_here) {
                    --k;
                    while (is_cv(peek(p, i, k))) --k;
                    if (is_kw(peek(p, i, k), KeywordId::New)) return {};
                    // `new (p) int[]{1, 2}`: a placement stands between.
                    const Node* const place = peek(p, i, k);
                    if (place && (place->kind == NodeKind::ParenGroup || place->kind == NodeKind::ParenExpr)
                        && is_kw(peek(p, i, k - 1), KeywordId::New)) return {};
                }
            }
        }
        // The next live slot. A `-> T&` that has just folded leaves an empty
        // one behind it, and a lambda that waits for the next pass loses the
        // `(x)` of `return [](int& r) -> int& { … }(x);` to `expr-stmt`.
        const auto next = [&p](std::size_t at) {
            return at == SIZE_MAX ? at : index_alive_offset(p, at, 1);
        };
        // C++23 P2173 attributes between the introducer and the rest
        // of the lambda apply to the synth `operator()`. Same for
        // attributes after the param list / specifiers. We absorb and
        // discard them — semantics doesn't act on per-operator
        // attributes for our parse-only model.
        std::size_t after_intro = next(i);
        while (peek(p, after_intro)
               && peek(p, after_intro)->kind == NodeKind::AttributeList) {
            after_intro = next(after_intro);
        }
        // C++20 explicit template-parameter list on a lambda:
        //   `[…] <template-parameter-list> [requires-clause] (params) …`
        // ([expr.prim.lambda.general]/1). Only the bounds are found
        // here; the parameters are parsed by the SAME logic as a
        // `template < … >` head (template_param_list_logic, #766) once
        // the rest of the lambda has matched, because that parse moves
        // the parameter nodes out of `p`. It used to be a private copy
        // that knew `class|typename Name [= Type]` only, so a non-type
        // parameter, a pack, a constrained or an unnamed parameter left
        // the whole lambda unfolded.
        std::size_t after_tparams = after_intro;
        std::size_t tparams_lt = SIZE_MAX;
        std::size_t tparams_gt = SIZE_MAX;
        if (is_punct(peek(p, after_intro), PunctuatorId::Less)) {
            std::size_t j = after_intro + 1;
            int depth = 1;
            while (j < p.children.size()) {
                const Node* x = peek(p, j);
                if (is_punct(x, PunctuatorId::Less)) ++depth;
                else if (is_punct(x, PunctuatorId::Greater)) {
                    if (--depth == 0) break;
                }
                ++j;
            }
            if (j >= p.children.size() || depth != 0) return {};
            // Empty `<>` — nonsensical for a lambda, defer.
            if (index_alive_offset(p, after_intro, 1) == j) return {};
            tparams_lt = after_intro;
            tparams_gt = j;
            after_tparams = next(j);
        }
        // [expr.prim.lambda.general]/1 — a requires-clause may follow the
        // template-parameter-list: `[]<class U> requires (sizeof(U) == 4)
        // (U u) {…}`.
        std::size_t head_req_kw = SIZE_MAX;
        std::size_t head_req_last = SIZE_MAX;
        if (tparams_gt != SIZE_MAX
            && is_kw(peek(p, after_tparams), KeywordId::Requires)) {
            head_req_kw = after_tparams;
            head_req_last = scan_requires_clause(p, head_req_kw);
            if (head_req_last == SIZE_MAX) return {};
            after_tparams = index_alive_offset(p, head_req_last, 1);
            if (after_tparams == SIZE_MAX) return {};
        }
        // [expr.prim.lambda.general]/1: the parameter list may be left out, before
        // the body and before specifiers too: `[]{ … }`, `[] mutable { … }`,
        // `[] noexcept -> int { … }` stand for `[]() …`.
        const Node* pg = peek(p, after_tparams);
        const bool no_param_list = pg
            && (pg->kind == NodeKind::Block || pg->kind == NodeKind::TryStmt
                || pg->kind == NodeKind::NoexceptExpr || is_punct(pg, PunctuatorId::Arrow)
                || is_kw(pg, KeywordId::Mutable) || is_kw(pg, KeywordId::Constexpr)
                || is_kw(pg, KeywordId::Consteval) || is_kw(pg, KeywordId::Static)
                || is_kw(pg, KeywordId::Noexcept) || is_kw(pg, KeywordId::Throw));
        if (!pg || (pg->kind != NodeKind::ParenGroup
                     && !no_param_list)) return {};

        std::size_t body_idx = no_param_list
            ? after_tparams : next(after_tparams);
        bool is_static = false;
        bool spec_noexcept = false;
        NodePtr exception_condition;
        bool is_mutable = false;
        // Optional `mutable` / `static` / `constexpr` / `consteval`
        // specifiers between the param list and the (optional)
        // trailing return type. `static` is C++23 (P1169); it
        // promotes `operator()` to a static call operator and the
        // standard disallows captures alongside it, but we don't
        // enforce that. `mutable` controls the call operator's cv;
        // constexpr/consteval are absorbed here. Order is fluid; iterate.
        auto eat_specifier = [&]() -> bool {
            const Node* spec = peek(p, body_idx);
            if (is_kw(spec, KeywordId::Mutable)
                || is_kw(spec, KeywordId::Constexpr)
                || is_kw(spec, KeywordId::Consteval)) {
                if (is_kw(spec, KeywordId::Mutable)) is_mutable = true;
                body_idx = next(body_idx);
                return true;
            }
            if (is_kw(spec, KeywordId::Static)) {
                is_static = true;
                body_idx = next(body_idx);
                return true;
            }
            // C++23 P2173 — attributes after the param list apply to
            // operator(). Absorbed silently.
            if (spec && spec->kind == NodeKind::AttributeList) {
                body_idx = next(body_idx);
                return true;
            }
            return false;
        };
        while (eat_specifier()) {}
        // Optional exception specification — `noexcept`,
        // `noexcept(expr)` (as a pre-folded `NoexceptExpr` or as
        // keyword + paren), or legacy `throw(...)`. Same role on a
        // lambda as on a regular function. The `absorb_*` helper
        // also steps over a NoexceptExpr that the noexcept-operator
        // rule may have already folded ahead of us.
        {
            std::size_t adv = absorb_exception_spec(p, body_idx, &spec_noexcept,
                                                    &exception_condition);
            if (adv == static_cast<std::size_t>(-1)) return {};
            body_idx = adv;
        }
        // Specifiers may follow `noexcept` too (some orderings exist).
        while (eat_specifier()) {}
        // Optional trailing return type `-> Type`.
        std::size_t ret_idx = SIZE_MAX;
        if (is_punct(peek(p, body_idx), PunctuatorId::Arrow)) {
            ret_idx = next(body_idx);
            const Node* rt = peek(p, ret_idx);
            if (!rt || !is_type_kind(rt->kind)) return {};
            body_idx = next(ret_idx);
        }
        std::size_t req_kw = SIZE_MAX;
        std::size_t req_last = SIZE_MAX;
        if (is_kw(peek(p, body_idx), KeywordId::Requires)) {
            req_kw = body_idx;
            req_last = scan_requires_clause(p, req_kw);
            if (req_last == SIZE_MAX) return {};
            body_idx = index_alive_offset(p, req_last, 1);
            if (body_idx == SIZE_MAX) return {};
        }
        const Node* body = peek(p, body_idx);
        if (!body
            || (body->kind != NodeKind::Block
                && body->kind != NodeKind::TryStmt)) return {};
        if (!no_param_list && !fold_list_with_unnamed_arrays(*p.children[after_tparams])) return {};

        // Parse the BracketGroup as a capture-list.
        //
        // Entries:
        //   - `=`             → default by-value capture (only as sole entry).
        //   - `&`             → default by-ref capture (only as sole entry).
        //   - `this`          → this-capture (Capture with keyword_id=This).
        //   - `Name`          → by-value capture.
        //   - `&` `Name`      → by-ref capture (Capture::is_pack=true marker).
        //   - `Name` `=` Expr → init-capture by-value.
        //   - `&` Name `=` Expr → init-capture by-ref.
        // Multiple entries are comma-separated.
        auto capture_list = fresh(NodeKind::CaptureList, *bg, *bg);
        const auto& bg_children = bg->children;
        std::size_t k = 0;
        // Detect a leading default-capture marker. The sole-entry
        // shapes `[=]` and `[&]` are the simple cases; the mixed
        // forms `[=, …]` and `[&, …]` use the same first-position
        // marker with explicit captures trailing after a comma
        // ([expr.prim.lambda.capture]/3). For the bare-`&` case we
        // require a following `,` so we don't snag the leading `&`
        // of a by-ref capture `[&x]` (which we still parse as one
        // entry below).
        bool consumed_default = false;
        if (!bg_children.empty()) {
            const Node& first = *bg_children[0];
            if (is_punct(&first, PunctuatorId::Assign)) {
                capture_list->punct_id = PunctuatorId::Assign;
                k = 1;
                consumed_default = true;
            } else if (is_punct(&first, PunctuatorId::Amp)) {
                // Bare `&` as the first entry is the default-ref
                // marker iff it stands alone or is immediately
                // followed by a `,`. If the next token is a NameRef
                // or other expression-starter, the `&` is the
                // ref-capture prefix of an explicit entry (`[&x]` /
                // `[&x, &y]`) — leave it for the loop below.
                if (bg_children.size() == 1) {
                    capture_list->punct_id = PunctuatorId::Amp;
                    k = 1;
                    consumed_default = true;
                } else if (bg_children.size() >= 2
                           && is_punct(bg_children[1].get(),
                                        PunctuatorId::Comma)) {
                    capture_list->punct_id = PunctuatorId::Amp;
                    k = 1;
                    consumed_default = true;
                }
            }
        }
        // After consuming a leading `=` / `&` default marker the
        // next token (if any) must be a `,` separating the explicit
        // captures that follow. `expect_entry` flips to `false` so the
        // comma drives us into the loop's "now expect an entry"
        // branch instead of being rejected as a leading comma.
        bool expect_entry = consumed_default
            ? false
            : (k < bg_children.size());
        while (k < bg_children.size()) {
            const Node* x = bg_children[k].get();
            if (is_punct(x, PunctuatorId::Comma)) {
                if (expect_entry) return {};
                expect_entry = true;
                ++k;
                continue;
            }
            if (!expect_entry) return {};

            const std::size_t entry_start = k;
            bool by_ref = false;
            if (is_punct(x, PunctuatorId::Amp)) {
                by_ref = true;
                ++k;
                if (k >= bg_children.size()) return {};
                x = bg_children[k].get();
            }
            // C++20 P0780 init-capture pack, spelled with the ellipsis
            // BEFORE the name: `[...xs = e]`. Nothing folds a prefix
            // `...`, so it is still a loose TokenPunct here. Remember
            // it and re-attach it to the initialiser after the entry
            // is parsed, so this spelling and the trailing one
            // (`[xs = e...]`) hand downstream passes ONE
            // representation.
            //
            bool prefix_pack = false;
            if (is_punct(x, PunctuatorId::Ellipsis)) {
                prefix_pack = true;
                ++k;
                if (k >= bg_children.size()) return {};
                x = bg_children[k].get();
            }
            // `&xs...`: the unary-prefix rule took the expansion as its operand.
            if (!by_ref && !prefix_pack && x->kind == NodeKind::UnaryOp && x->punct_id == PunctuatorId::Amp
                && x->children.size() == 1 && x->children[0]->kind == NodeKind::PackExpansion) {
                by_ref = true;
                x = x->children[0].get();
            }
            auto cap = fresh(NodeKind::Capture,
                              *bg_children[entry_start],
                              *x);
            cap->is_pack = by_ref;
            // The initializer of `v = e`; a braced one is marked as it is in a declaration.
            const auto push_copy_init = [&](const Node& init) {
                cap->children.push_back(deep_copy(init));
                cap->is_init_assign = true;
                if (init.kind == NodeKind::InitList) cap->children.back()->punct_id = PunctuatorId::Assign;
            };
            // `v{e}` / `q(e)` and their by-ref `&r{e}` spelling (#2805).
            const Node* direct_init = nullptr;
            const Node* direct_name = direct_init_capture(x, &direct_init);
            const Node* ref_direct_init = nullptr;
            const Node* ref_direct_name = nullptr;
            if (x->kind == NodeKind::UnaryOp
                && x->punct_id == PunctuatorId::Amp
                && x->children.size() == 1) {
                ref_direct_name = direct_init_capture(x->children[0].get(),
                                                      &ref_direct_init);
            }
            if (is_kw(x, KeywordId::This)
                || x->kind == NodeKind::ThisExpr) {
                // The leaf `this-expr` rule may already have folded
                // the `this` keyword into a `ThisExpr` before lambda-
                // expr fires. Accept either form for the `[this]`
                // capture.
                cap->keyword_id = KeywordId::This;
                ++k;
            } else if (x->kind == NodeKind::UnaryOp
                       && x->punct_id == PunctuatorId::Star
                       && !x->children.empty()
                       && (x->children[0]->kind == NodeKind::ThisExpr
                            || is_kw(x->children[0].get(),
                                      KeywordId::This))) {
                // C++17 `[*this]` — by-value capture of the
                // enclosing object. The unary-prefix rule has
                // already folded `*` + `this` into a `UnaryOp(Star,
                // ThisExpr)`. We tag the Capture so downstream
                // passes can tell it apart from `[this]`: same
                // `keyword_id = This` but `is_pack = true` repurposes
                // the by-ref flag to mean "by-value object" here
                // (mirrors how `is_pack` overloads to "by-ref" on a
                // named capture — both shapes set `is_pack` only
                // for the non-default reading of the capture).
                cap->keyword_id = KeywordId::This;
                cap->is_pack = true;
                ++k;
            } else if (x->kind == NodeKind::PackExpansion
                       && !x->children.empty()
                       && x->children[0]->kind == NodeKind::NameRef) {
                // C++20 pack capture `[xs...]` / `[&xs...]`.
                // pack-expansion rule already folded `xs...` into a
                // `PackExpansion(NameRef xs)`. The Capture holds it
                // verbatim as `children[0]`. After substitution the
                // pack expands in-place inside the Capture (one
                // NameRef per pack element); `synthesize_pack_lambda`
                // in `instantiate_closures.cpp` then materialises a per-
                // instance closure class with the right field count.
                // We mark the Capture with `punct_id = Ellipsis` so
                // downstream passes can tell pack captures apart
                // from init captures (which also produce two-NameRef
                // Capture shapes after expansion of init exprs).
                cap->punct_id = PunctuatorId::Ellipsis;
                cap->children.push_back(deep_copy(*x));
                ++k;
            } else if (x->kind == NodeKind::NameRef) {
                cap->children.push_back(deep_copy(*x));
                ++k;
                if (k < bg_children.size()
                    && is_punct(bg_children[k].get(), PunctuatorId::Assign)) {
                    const Node* init = (k + 1 < bg_children.size())
                        ? bg_children[k + 1].get() : nullptr;
                    if (!init || !is_expr_kind(init->kind)) return {};
                    // C++20 init-capture pack: `[args = expr...]`.
                    // The init is a PackExpansion; mark the Capture
                    // so `synthesize_pack_capture_closures` knows to
                    // synthesise one field per pack element rather
                    // than treating it as an ordinary init-capture.
                    // We use BOTH markers: `punct_id = Ellipsis`
                    // matches the pack-capture form, AND
                    // `text = field-name` records the user-written
                    // pack name so downstream passes can build
                    // `<name>_0`, `<name>_1`, … fields and substitute
                    // body references via pack_mapping.
                    if (init->kind == NodeKind::PackExpansion) {
                        cap->punct_id = PunctuatorId::Ellipsis;
                        if (!cap->children.empty()
                            && cap->children[0]->kind == NodeKind::NameRef) {
                            cap->text = cap->children[0]->text;
                        }
                    }
                    push_copy_init(*init);
                    k += 2;
                }
            } else if (x->kind == NodeKind::BinaryOp
                       && x->punct_id == PunctuatorId::Assign
                       && x->children.size() == 2
                       && x->children[0]->kind == NodeKind::NameRef) {
                // Init-capture `a = expr` parsed by binary-op rule
                // before lambda-expr fires. Unpack it into name + init.
                cap->children.push_back(deep_copy(*x->children[0]));
                // C++20 init-capture pack: `[args = expr...]`.
                // Same handling as in the explicit-`=` branch above —
                // mark the Capture so downstream synthesis recognises
                // the pack-init shape. Stash the pack name on
                // `cap.text` so substitute knows which name to expand
                // in the operator() body.
                if (x->children[1]->kind == NodeKind::PackExpansion) {
                    cap->punct_id = PunctuatorId::Ellipsis;
                    cap->text = x->children[0]->text;
                }
                push_copy_init(*x->children[1]);
                ++k;
            } else if (x->kind == NodeKind::BinaryOp
                       && x->punct_id == PunctuatorId::Assign
                       && x->children.size() == 2
                       && x->children[0]->kind == NodeKind::UnaryOp
                       && x->children[0]->punct_id == PunctuatorId::Amp
                       && x->children[0]->children.size() == 1
                       && x->children[0]->children[0]->kind == NodeKind::NameRef) {
                // By-ref init-capture `&a = expr`. Parser folds the
                // `&` into a UnaryOp before lambda-expr fires; we
                // unfold both layers to mark this capture as by-ref
                // and record its name + init.
                cap->is_pack = true;   // by-ref marker
                cap->children.push_back(
                    deep_copy(*x->children[0]->children[0]));
                cap->children.push_back(deep_copy(*x->children[1]));
                ++k;
            } else if (direct_name) {
                // `v{e}` / `q(e)`, or by-ref `& r{e}` with a loose `&`
                // (`by_ref` already set) — #2805.
                cap->children.push_back(deep_copy(*direct_name));
                cap->children.push_back(deep_copy(*direct_init));
                ++k;
            } else if (ref_direct_name) {
                // By-ref `&r{e}` / `&r(e)`: unary-prefix folded the `&`
                // onto the call, as it does for `&a = e` — #2805.
                cap->is_pack = true;   // by-ref marker
                cap->children.push_back(deep_copy(*ref_direct_name));
                cap->children.push_back(deep_copy(*ref_direct_init));
                ++k;
            } else if (x->kind == NodeKind::UnaryOp
                       && x->punct_id == PunctuatorId::Amp
                       && x->children.size() == 1
                       && x->children[0]->kind == NodeKind::NameRef) {
                // Bare by-ref capture `&a` (no init). Parser folds
                // `&a` into a unary-and expression before lambda-expr
                // sees the shape — unwrap and mark by-ref.
                cap->is_pack = true;
                cap->children.push_back(deep_copy(*x->children[0]));
                ++k;
            } else {
                return {};
            }
            if (prefix_pack) {
                // Only an init-capture can carry a prefix `...`
                // ([expr.prim.lambda.capture]/1) — anything else is
                // ill-formed, so leave the introducer unfolded.
                if (cap->children.size() != 2
                    || cap->children[0]->kind != NodeKind::NameRef) return {};
                cap->punct_id = PunctuatorId::Ellipsis;
                cap->text = cap->children[0]->text;
                if (cap->children[1]->kind != NodeKind::PackExpansion) {
                    auto pe = fresh(NodeKind::PackExpansion,
                                     *cap->children[1], *cap->children[1]);
                    pe->children.push_back(std::move(cap->children[1]));
                    cap->children[1] = std::move(pe);
                }
            }
            capture_list->children.push_back(std::move(cap));
            expect_entry = false;
        }

        // The template-parameter-list, last of the checks: it moves its
        // parameters out of `p` on success only, and nothing below can
        // fail.
        NodePtr explicit_tparams;
        if (tparams_lt != SIZE_MAX) {
            explicit_tparams = template_param_list_logic::try_match_params(
                p, tparams_lt, tparams_gt, *peek(p, tparams_lt));
            if (!explicit_tparams) return {};
        }

        // Build ParamList from the inner ParenGroup. Empty params
        // (`[]() {}`) is legal — produce an empty ParamList. The
        // paren-less shape `[]{ body }` ([expr.prim.lambda]/3)
        // synthesises an empty ParamList here.
        NodePtr param_list;
        if (no_param_list) {
            param_list = fresh(NodeKind::ParamList, *body, *body);
        } else {
            Node& pg_node = *p.children[after_tparams];
            param_list = decode_vexing_lambda_param(pg_node);
            if (!param_list) param_list = take_param_list_from(pg_node);
        }

        auto rep = fresh(NodeKind::LambdaExpr, *bg, *body);
        rep->is_noexcept = spec_noexcept;
        // Preserve call-operator properties for `lower_lambdas`:
        // static (C++23 P1169), otherwise mutable (#2111).
        if (is_static) rep->keyword_id = KeywordId::Static;
        else if (is_mutable) rep->keyword_id = KeywordId::Mutable;
        rep->children.push_back(std::move(capture_list));
        // Explicit template-param list (C++20) sits between the
        // CaptureList and the ParamList when present. `lower_lambdas`
        // uses it to wrap the synth `operator()` in a `TemplateDecl`.
        if (explicit_tparams) {
            rep->children.push_back(std::move(explicit_tparams));
        }
        rep->children.push_back(std::move(param_list));
        if (ret_idx != SIZE_MAX) {
            rep->children.push_back(std::move(p.children[ret_idx]));
        }
        // One RequiresClause slot (`inspect_lambda`, lower_lambdas.cpp):
        // the template-head clause and the trailing one conjoin, head
        // first ([temp.constr.decl]/3).
        NodePtr head_clause;
        if (head_req_kw != SIZE_MAX) {
            head_clause = take_requires_clause(p, head_req_kw, head_req_last);
        }
        if (req_kw != SIZE_MAX) {
            NodePtr trailing = take_requires_clause(p, req_kw, req_last);
            if (head_clause) {
                auto both = fresh(NodeKind::BinaryOp, *head_clause, *trailing);
                both->punct_id = PunctuatorId::LogicalAnd;
                both->children.push_back(std::move(head_clause->children[0]));
                both->children.push_back(std::move(trailing->children[0]));
                head_clause->end_loc = trailing->end_loc;
                head_clause->children[0] = std::move(both);
            } else {
                head_clause = std::move(trailing);
            }
        }
        if (head_clause) rep->children.push_back(std::move(head_clause));
        // A middle slot, like the return type and the requires-clause:
        // the body stays last (`inspect_lambda`, lower_lambdas.cpp).
        if (exception_condition) rep->children.push_back(std::move(exception_condition));
        rep->children.push_back(std::move(p.children[body_idx]));
        return {body_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_lambda_expr_rule() {
    return std::make_unique<LambdaExprRule>();
}
