#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `new Type` / `new Type(args)` / `new Type[size]` / `new Type{init}` /
// `new Type` (bare). Produces NewExpr(Type[, ArgList|InitList]). The
// array-new form wraps the type in ArrayType(Type, size-expr).
//
// Placement-new (`new (place) Type ...` / `::new (place) T(args)`).
// When the slot AFTER `new` is a ParenExpr / ParenGroup that itself
// is followed by a type-shaped node, treat the first slot as
// placement args and continue parsing the type / init from the
// position after. The resulting NewExpr carries `is_pack=true` to
// flag the placement form and the placement expression is stashed
// as `int_value`-tagged first child; the lower-side reads
// `int_value == 4` and skips allocator dispatch, running the ctor
// (or scalar assign) on the placement pointer directly. CB-128.
class NewExprRule : public Rule {
public:
    std::string_view name() const override { return "new-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::New; }
    // 5, not 4: the widest window is placement + array + braced init
    // (`new (p) T[N]{…}` — offsets 0..4 from the `new` pivot, #687).
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // `global-new-prefix` left the `::` on the keyword.
        const Node* kw = peek(p, i);
        const PunctuatorId global = kw ? kw->punct_id : PunctuatorId::Invalid;
        RuleResult r = parse(p, i);
        if (r.replacement) r.replacement->punct_id = global;
        return r;
    }

private:
    RuleResult parse(Node& p, std::size_t i) const {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::New)) return {};
        // `::new` — optional global-scope prefix on a new-expression.
        // The `::` arrives as a TokenPunct sibling AT INDEX i-1; if
        // present, we treat it as if it weren't there (placement-
        // new semantics are identical for `::new` and `new`). The
        // anchor stays on the `new` keyword so we don't perturb
        // first-kind dispatch by accepting TokenPunct too —
        // adding TokenPunct to the rule's first-kind set messed up
        // the driver's wholesale kw_mask narrowing on TokenPunct
        // positions and broke `_sentinel = new Node;` parsing
        // entirely (CB-128 follow-up).
        std::size_t base = 0;
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && prev->kind == NodeKind::TokenPunct
                && prev->punct_id == PunctuatorId::ScopeResolution) {
                // We can't consume the prior slot from this rule.
                // Bail; treat `::new` as an unsupported shape for
                // now. Most callers use the unqualified `new (p) T`
                // form anyway, and `allocator_traits::construct`
                // can be rewritten to dispatch through that.
                return {};
            }
        }
        const Node* ty = peek(p, i, base + 1);
        // Placement-new detection: `new (place_expr) Type [init]`
        // — the slot after `new` is a ParenExpr / ParenGroup
        // holding the placement pointer, AND the next slot is a
        // type-shape node. Distinguishing this from the ordinary
        // `new Type(init)` shape relies on the post-paren slot
        // being a type rather than an init. The placement
        // ParenGroup arrives with a single child (the placement
        // pointer expression); ParenExpr already wraps it after
        // paren-expr ran. Extract the inner expression and
        // re-enter the normal flow with `placement` set + an
        // adjusted base index.
        const Node* place_node = nullptr;
        // Slot index of Type relative to i. `base` accounts for an
        // optional leading `::`. `base_offset - base` is 1 (no
        // placement) or 2 (placement).
        std::size_t base_offset = base + 1;
        if (ty
            && (ty->kind == NodeKind::ParenExpr
                 || ty->kind == NodeKind::ParenGroup)) {
            const Node* maybe_type = peek(p, i, base + 2);
            if (maybe_type
                && (is_type_kind(maybe_type->kind)
                     // `::new (place) X(args)` where `X(args)` already
                     // folded to a CallExpr — handled by the CB-68
                     // branch below; accept the placement here.
                     || maybe_type->kind == NodeKind::CallExpr
                     || maybe_type->kind == NodeKind::ExprStmt)) {
                place_node = ty;
                ty = maybe_type;
                base_offset = base + 2;
            }
        }
        // Helper to attach placement marker + extract placement
        // pointer expression. Called right before returning the
        // synthesised NewExpr in each shape.
        auto attach_placement =
            [&](NodePtr& rep) {
                if (!place_node) return;
                rep->is_pack = true;
                rep->int_value = 4;  // placement marker (matches the
                                     // lower-side switch value)
                NodePtr& place_slot =
                    p.children[index_alive_offset(p, i, base + 1)];
                NodePtr inner;
                if (place_slot
                    && !place_slot->children.empty()
                    && place_slot->children[0]) {
                    inner = std::move(place_slot->children[0]);
                }
                if (!inner) {
                    inner = fresh(NodeKind::ParenExpr,
                                   place_slot ? *place_slot : *k,
                                   place_slot ? *place_slot : *k);
                }
                rep->children.insert(rep->children.begin(),
                                     std::move(inner));
            };
        // `new T[N]` where T is a class-name folds the wrong way:
        // subscript-expr eats `T[N]` before new-expr sees it. Detect
        // that pattern and reinterpret the SubscriptExpr's halves as
        // (ArrayType(T, N)) — the same shape `new int[N]` produces
        // directly via the BracketGroup branch below.
        if (ty && ty->kind == NodeKind::SubscriptExpr
            && ty->children.size() == 2
            && is_type_kind(ty->children[0]->kind)) {
            // SubscriptExpr-rewrite path is rare — keep it on the
            // simple `new T[N]` (no placement, no `::`) shape.
            if (base != 0 || place_node) return {};
            // A braced initializer sits one slot further on
            // (`new S[2]{{4},{5}}` — #687); same handling as the
            // BracketGroup branch below.
            const std::size_t init_off = base_offset + 1;
            const Node* init_n = peek(p, i, init_off);
            const bool has_init =
                init_n && (init_n->kind == NodeKind::InitList
                            || init_n->kind == NodeKind::Block
                            // Empty () value-initializes every element.
                            || (init_n->kind == NodeKind::ParenGroup
                                && init_n->children.empty())
                            || is_parenthesized_initializer(init_n));
            auto& sub = p.children[index_alive_offset(p, i, base_offset)];
            auto arr = fresh(NodeKind::ArrayType, *sub, *sub);
            arr->children.push_back(std::move(sub->children[0]));
            arr->children.push_back(std::move(sub->children[1]));
            auto rep = fresh(NodeKind::NewExpr, *k,
                             has_init ? *init_n : *sub);
            rep->children.push_back(std::move(arr));
            if (has_init) {
                NodePtr& init = p.children[index_alive_offset(p, i, init_off)];
                rep->children.push_back(is_parenthesized_initializer(init.get())
                                            ? list_from_parentheses(std::move(init)) : std::move(init));
            }
            return {index_alive_offset(p, i,
                                       has_init ? init_off : base_offset)
                        + 1 - i,
                    std::move(rep)};
        }
        // CB-68 — `new T(args)` inside a template body where `T` is
        // a dependent template-parameter folded into a `CallExpr(T,
        // ArgList(args))` before new-expr ran. Reinterpret that
        // shape as a NewExpr whose Type slot is the CallExpr's
        // head NameRef (a dependent type-name) and whose init slot
        // is the CallExpr's ArgList. Restricted to NameRef heads so
        // we don't accidentally lift `new f(x)` (where `f` is a
        // value-kind function callable) — only bare-name heads
        // dependent on a template param fit the type-shape we want.
        // Also accept `ExprStmt(CallExpr(T, …))` since `expr-stmt`
        // may have wrapped the call before new-expr scanned (e.g.
        // `return new T(value);` parsed as `return new` then an
        // ExprStmt holding the bare call).
        // CB-149: `new T<U>(v)` inside a template body where the
        // template-id parses as `Ambiguous(CallExpr(TemplateId,
        // ArgList), BinaryOp(<, …))` because `T<U>(v)` is also
        // grammatically a chain of `<` / `>` comparisons. The
        // `new` keyword commits to the CallExpr alternative; pick
        // that branch out of the Ambiguous wrapper. Same when an
        // `ExprStmt` wraps the Ambiguous on its way through the
        // Block-statement scan.
        auto pick_call_in_ambiguous = [](const Node* x) -> const Node* {
            if (!x || x->kind != NodeKind::Ambiguous) return nullptr;
            for (const auto& c : x->children) {
                if (c && c->kind == NodeKind::CallExpr) return c.get();
            }
            return nullptr;
        };
        auto call_for_new = [&](const Node* x) -> const Node* {
            if (!x) return nullptr;
            if (x->kind == NodeKind::CallExpr) return x;
            if (const Node* c = pick_call_in_ambiguous(x)) return c;
            if (x->kind == NodeKind::ExprStmt
                && !x->children.empty()
                && x->children[0]) {
                const Node* inner = x->children[0].get();
                if (inner->kind == NodeKind::CallExpr) return inner;
                if (const Node* c = pick_call_in_ambiguous(inner)) return c;
            }
            return nullptr;
        };
        if (const Node* call_n = call_for_new(ty)) {
            // Accept either a NameRef head (`new T(args)` with T a
            // bare name / dependent template param — CB-68 original
            // shape) or a TemplateId head (`new Wrap<int>(w)` with a
            // class-template specialisation — CB-137).
            // `new (T)(args)` — the parenthesised type-id of a name folds
            // as the callee `(T)` (#1826).
            const Node* head = call_n->children.size() == 2
                ? call_n->children[0].get() : nullptr;
            if (head && head->kind == NodeKind::ParenExpr
                && head->children.size() == 1) {
                head = head->children[0].get();
            }
            const bool head_is_type = head
                && (head->kind == NodeKind::NameRef
                     || head->kind == NodeKind::TemplateId
                     || head->kind == NodeKind::QualifiedName);
            if (head_is_type
                && call_n->children[1]
                && call_n->children[1]->kind == NodeKind::ArgList) {
                auto& slot = p.children[index_alive_offset(p, i, base_offset)];
                // Walk the same disambiguator chain as `call_for_new`
                // so we move children from the CallExpr we picked,
                // not from the wrapping Ambiguous / ExprStmt.
                auto pick_call_owner = [](Node* x) -> Node* {
                    if (!x) return nullptr;
                    if (x->kind == NodeKind::CallExpr) return x;
                    if (x->kind == NodeKind::Ambiguous) {
                        for (auto& c : x->children) {
                            if (c && c->kind == NodeKind::CallExpr)
                                return c.get();
                        }
                    }
                    return nullptr;
                };
                Node* call_inner = pick_call_owner(slot.get());
                if (!call_inner && slot->kind == NodeKind::ExprStmt
                    && !slot->children.empty() && slot->children[0]) {
                    call_inner = pick_call_owner(slot->children[0].get());
                }
                if (!call_inner) return {};
                auto type_n = std::move(call_inner->children[0]);
                if (type_n->kind == NodeKind::ParenExpr) {
                    NodePtr bare = std::move(type_n->children[0]);
                    type_n = std::move(bare);
                }
                auto args_n = std::move(call_inner->children[1]);
                auto rep = fresh(NodeKind::NewExpr, *k, *args_n);
                rep->children.push_back(std::move(type_n));
                rep->children.push_back(std::move(args_n));
                attach_placement(rep);
                return {index_alive_offset(p, i, base_offset) + 1 - i,
                        std::move(rep)};
            }
        }
        // `new (int)(3)` — the same over a builtin type folds as the cast
        // `(int)(3)`. A new-expression allocates a type, never the value
        // of a cast.
        if (ty && ty->kind == NodeKind::CastExpr && ty->children.size() == 2
            && ty->children[0] && is_type_kind(ty->children[0]->kind)
            && ty->children[1] && ty->children[1]->kind == NodeKind::ParenExpr) {
            const std::size_t at = index_alive_offset(p, i, base_offset);
            auto rep = fresh(NodeKind::NewExpr, *k, *ty);
            const bool elements = ty->children[0]->kind == NodeKind::ArrayType;   // `new (int[3])(4)`
            NodePtr init = std::move(p.children[at]->children[1]);
            rep->children.push_back(std::move(p.children[at]->children[0]));
            rep->children.push_back(elements ? list_from_parentheses(std::move(init)) : std::move(init));
            attach_placement(rep);
            return {at + 1 - i, std::move(rep)};
        }
        // A parenthesized type-id is the allocated type, not placement
        // arguments, when no following type supplied the placement form.
        const bool parenthesized_type = ty
            && (ty->kind == NodeKind::ParenGroup || ty->kind == NodeKind::ParenExpr)
            && ty->children.size() == 1 && ty->children[0]
            && is_type_kind(ty->children[0]->kind);
        if (parenthesized_type) ty = ty->children[0].get();
        if (!ty || !is_type_kind(ty->kind)) return {};
        auto take_new_type = [&]() -> NodePtr {
            auto& slot = p.children[index_alive_offset(p, i, base_offset)];
            return parenthesized_type ? std::move(slot->children[0]) : std::move(slot);
        };

        // `next_off` is the offset (relative to `i`) of the slot just
        // past the type. Placement-new shifts everything by one
        // because we consumed the leading `(place)` ParenExpr.
        const std::size_t next_off = base_offset + 1;
        const Node* third = peek(p, i, next_off);
        if (parenthesized_type && third && third->kind == NodeKind::BracketGroup) return {};
        // `new Type[N]` — array new, optionally followed by a braced
        // initializer (`new int[3]{7,8,9}` — #687). The `{...}` sits
        // in the slot right after the BracketGroup and, exactly like
        // the non-array `new Type{init}` branch below, may still be a
        // raw `Block` (init-list only fires once the sibling context
        // implies an expression). Consume it as the init payload;
        // leaving it behind stranded the whole declaration, because
        // the var-decl rule then saw `= NewExpr` followed by a Block
        // instead of `;`.
        // `new int[]{7, 8, 9}`: the list gives the bound ([expr.new]/8), `complete_array_bounds` writes it.
        const Node* const behind = third ? peek(p, i, next_off + 1) : nullptr;
        const bool bound_of_list = third && third->kind == NodeKind::BracketGroup && third->children.empty()
            && behind && (behind->kind == NodeKind::InitList || behind->kind == NodeKind::Block
                          || is_parenthesized_initializer(behind)
                          || (behind->kind == NodeKind::BracketGroup && behind->children.size() == 1));
        if (third && third->kind == NodeKind::BracketGroup
            && (bound_of_list || (third->children.size() == 1
                                  && is_expr_kind(third->children[0]->kind)))) {
            // #3103 — further constant bounds belong to the
            // new-declarator too ([expr.new]/1: `[expr] [const-expr]…`,
            // greedy): `new int[n][2]{{40, 0}, {2, 0}}`. Without an
            // initializer array-type folds `int[n][2]` before we run;
            // with one it cannot, and the `[2]` was left to
            // subscript-expr, stranding the initializer.
            std::size_t dims_end = next_off;
            for (;;) {
                const Node* d = peek(p, i, dims_end + 1);
                if (!d || d->kind != NodeKind::BracketGroup
                    || d->children.size() != 1
                    || !is_expr_kind(d->children[0]->kind)) break;
                ++dims_end;
            }
            const std::size_t init_off = dims_end + 1;
            const Node* init_n = peek(p, i, init_off);
            const bool has_init =
                init_n && (init_n->kind == NodeKind::InitList
                            || init_n->kind == NodeKind::Block
                            // Empty () value-initializes every element.
                            || (init_n->kind == NodeKind::ParenGroup
                                && init_n->children.empty())
                            || is_parenthesized_initializer(init_n));
            // `new int[2]({1, n})`: the list in parentheses is not read yet.
            if (init_n && init_n->kind == NodeKind::ParenGroup && !has_init) return {};
            // The element type: the base wrapped by the constant
            // bounds from the rightmost inward (`int[n][2]` is an
            // array of n `int[2]`, as array-type nests it).
            NodePtr elem = take_new_type();
            for (std::size_t off = dims_end; off > next_off; --off) {
                auto& bg = p.children[index_alive_offset(p, i, off)];
                auto wrap = fresh(NodeKind::ArrayType, *elem, *bg);
                wrap->children.push_back(std::move(elem));
                wrap->children.push_back(std::move(bg->children[0]));
                elem = std::move(wrap);
            }
            auto arr = fresh(NodeKind::ArrayType, *elem, *third);
            arr->children.push_back(std::move(elem));
            if (!bound_of_list)
                arr->children.push_back(std::move(p.children[index_alive_offset(p, i, next_off)]->children[0]));
            auto rep = fresh(NodeKind::NewExpr, *k,
                             has_init ? *init_n : *third);
            rep->children.push_back(std::move(arr));
            const std::size_t last_off = has_init ? init_off : dims_end;
            if (has_init) {
                NodePtr& init = p.children[index_alive_offset(p, i, init_off)];
                rep->children.push_back(is_parenthesized_initializer(init.get())
                                            ? list_from_parentheses(std::move(init)) : std::move(init));
            }
            attach_placement(rep);
            return {index_alive_offset(p, i, last_off) + 1 - i,
                    std::move(rep)};
        }
        // `new Type(args)` — direct-init via call form; of `new (int[3])(1, 2)` the elements.
        if (third && (third->kind == NodeKind::ParenExpr || (ty->kind == NodeKind::ArrayType && is_parenthesized_initializer(third)))) {
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            const bool elements = ty->kind == NodeKind::ArrayType;
            rep->children.push_back(take_new_type());
            NodePtr& init = p.children[index_alive_offset(p, i, next_off)];
            rep->children.push_back(elements ? list_from_parentheses(std::move(init)) : std::move(init));
            attach_placement(rep);
            return {index_alive_offset(p, i, next_off) + 1 - i,
                    std::move(rep)};
        }
        // `new Type(arg1, arg2, ...)` — call form with multiple args.
        // The ParenGroup with multiple children hasn't folded into a
        // ParenExpr. Accept ParenGroup as the init-args slot.
        if (third && third->kind == NodeKind::ParenGroup) {
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            rep->children.push_back(take_new_type());
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, next_off)]));
            attach_placement(rep);
            return {index_alive_offset(p, i, next_off) + 1 - i,
                    std::move(rep)};
        }
        // `new Type{init}` — brace-init. The trailing `{...}` may not
        // have become an InitList yet (init-list fires only when the
        // sibling context already implies an expression); accept both
        // InitList and Block as the init payload.
        if (third && (third->kind == NodeKind::InitList
                       || third->kind == NodeKind::Block)) {
            auto rep = fresh(NodeKind::NewExpr, *k, *third);
            rep->children.push_back(take_new_type());
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, next_off)]));
            attach_placement(rep);
            return {index_alive_offset(p, i, next_off) + 1 - i,
                    std::move(rep)};
        }
        // Bare `new Type`. Only fire when the trailing slot is a clear
        // expression-terminator so we don't prematurely close out a
        // multi-token initializer (`new Type(args)`) before paren-expr
        // has lifted its operand.
        //
        // A `:` terminates it too: a new-type-id never contains a lone
        // `:`, so `new T` followed by one is the complete middle operand
        // of a conditional (`c ? new D : nullptr`). Leaving it unfolded
        // stranded the `?` and the `new` for good, and for a class-name
        // type the `D : nullptr;` behind it folded as a LABEL statement,
        // taking the enclosing declaration with it (#2516).
        if (!third
            || is_punct(third, PunctuatorId::Semicolon)
            || is_punct(third, PunctuatorId::Comma)
            || is_punct(third, PunctuatorId::Colon)
            || is_punct(third, PunctuatorId::RightParen)) {
            auto rep = fresh(NodeKind::NewExpr, *k, *ty);
            rep->children.push_back(take_new_type());
            attach_placement(rep);
            return {index_alive_offset(p, i, base_offset) + 1 - i,
                    std::move(rep)};
        }
        return {};
    }
};

// `::new` global-scope prefix — collapse `::` + `new` into a bare
// `new` TokenKw so the normal `NewExprRule` handles the rest
// without needing to widen its first-kind set. Same idea as how
// `::name` prefixes go through qualified-name folding for ordinary
// names. Per the standard `::new` and `new` are semantically
// identical (both bypass class-member operator new and call ::new
// directly); the qualifier only changes lookup, which cpplet
// doesn't model at this layer. CB-128.
class GlobalNewPrefixRule : public Rule {
public:
    std::string_view name() const override { return "global-new-prefix"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::ScopeResolution;
    }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* dc = peek(p, i);
        if (!dc || dc->kind != NodeKind::TokenPunct
            || dc->punct_id != PunctuatorId::ScopeResolution) return {};
        const Node* nw = peek(p, i, 1);
        if (!is_kw(nw, KeywordId::New) && !is_kw(nw, KeywordId::Delete)) return {};
        auto rep = fresh(NodeKind::TokenKw, *dc, *nw);
        rep->keyword_id = nw->keyword_id;
        rep->punct_id = PunctuatorId::ScopeResolution;
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

// `delete expr` / `delete[] expr`. Sets `is_pack` (re-used as an
// array-form marker) when the bracketed form is used.
class DeleteExprRule : public Rule {
public:
    std::string_view name() const override { return "delete-expr"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Delete; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Delete)) return {};
        const Node* second = peek(p, i, 1);
        if (!second) return {};

        // C9 / P2573 — `= delete("reason")` form. When `delete` is
        // directly preceded by `=`, this is the deleted-function
        // syntax (with optional explanatory string), NOT a
        // `delete expr` expression. Defer so func-decl /
        // ctor-decl / dtor-decl can consume the `= delete (str)`
        // tail intact.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Assign)) {
            return {};
        }

        // `delete[] expr` — second is a BracketGroup with no children.
        if (second->kind == NodeKind::BracketGroup
            && second->children.empty()) {
            const Node* e = peek(p, i, 2);
            if (!e || !is_expr_kind(e->kind) || operand_goes_on(peek(p, i, 3))) return {};
            auto rep = fresh(NodeKind::DeleteExpr, *k, *e);
            rep->is_pack = true;
            rep->punct_id = k->punct_id;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        // `delete expr`.
        if (is_expr_kind(second->kind) && !operand_goes_on(peek(p, i, 2))) {
            auto rep = fresh(NodeKind::DeleteExpr, *k, *second);
            rep->punct_id = k->punct_id;
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_new_expr_rule() { return std::make_unique<NewExprRule>(); }
RulePtr make_global_new_prefix_rule() { return std::make_unique<GlobalNewPrefixRule>(); }
RulePtr make_delete_expr_rule() { return std::make_unique<DeleteExprRule>(); }
