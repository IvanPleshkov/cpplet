#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Type { e0, e1, … }` in expression position → `CallExpr(Type,
// InitList(e0, e1, …))`. The block rule has already wrapped the
// braces as a `Block`; this rule fires once the `Type` slot is a
// recognised type-shape node (TemplateId, NameRef, BuiltinType, …)
// and the trailing `Block` looks like a comma-separated expression
// list (or contains `DesignatedInit` entries for aggregate init).
//
// The result is `CallExpr(Type, InitList)` rather than a regular
// `CallExpr(Type, ArgList)` because lowering needs to distinguish:
// `T(args)` invokes a constructor / functional-cast, while `T{args}`
// uses brace-init semantics (aggregate / `initializer_list` ctor).
// The downstream `lower_call_expr` routes a `CallExpr` whose second
// child is an `InitList` through the class-construction path.
//
// Disambiguation against `T name {init}` (var-decl brace-init):
// that shape has a NameRef between the type and the block, so the
// previous sibling here would be a NameRef rather than the type.
// `init-list` handles the var-decl case independently.

// Is there the `=` of an initializer between the begin of the member and the place `i` in a
// class body?
bool follows_initializer_sign(const Node& p, std::size_t i) {
    while (i > 0) {
        const Node* const x = p.children[--i].get();
        if (!x) continue;
        if (is_punct(x, PunctuatorId::Assign)) {
            const Node* const before = peek_prev_alive(p, i);
            return before && !is_kw(before, KeywordId::Operator);
        }
        if (is_punct(x, PunctuatorId::Semicolon) || x->kind == NodeKind::Block
            || x->kind == NodeKind::ClassBody) return false;
    }
    return false;
}

// Does a statement begin at the place `i` of a function's block, behind another one that ends in
// no `;` of its own (`if (c) {…} Log{1} << x;`), or is it the substatement of `if (c)`,
// `while (c)`, `for (…)`, `else`, `do`, `case 1:`? The one ahead may be folded already or not.
bool begins_statement(const Node& p, std::size_t i) {
    const Node* const prev = peek(p, i, -1);
    if (!prev) return true;
    if (prev->kind != NodeKind::Block && is_stmt_kind(prev->kind)) return true;
    if (is_kw(prev, KeywordId::Else) || is_kw(prev, KeywordId::Do)) return true;
    const Node* const before = peek(p, i, -2);
    if (prev->kind == NodeKind::Block)   // a block that is a statement itself: no enumerators, no list
        return !before || is_punct(before, PunctuatorId::Semicolon)
            || (before->kind != NodeKind::Block && is_stmt_kind(before->kind));
    if (prev->kind != NodeKind::ParenGroup || !before) return false;
    if (is_kw(before, KeywordId::If) || is_kw(before, KeywordId::For)) return true;
    if (is_kw(before, KeywordId::Constexpr)) {
        const Node* const head = peek(p, i, -3);
        return head && is_kw(head, KeywordId::If);
    }
    return is_kw(before, KeywordId::While);   // that of `do … while (c)` has a `;` behind it
}

class BraceConstructExprRule : public Rule {
public:
    std::string_view name() const override { return "brace-construct-expr"; }
    bool accepts_first_kind(NodeKind k) const override {
        return is_type_kind(k);
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 1; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* type_node = peek(p, i);
        const Node* blk = peek(p, i, 1);
        if (!type_node || !is_type_kind(type_node->kind)) return {};
        if (!blk || blk->kind != NodeKind::Block) return {};

        // Fire in expression-position parents AND in declaration-
        // scope parents (`Root` / `NamespaceBody`) where a top-level
        // `constexpr auto x = Month{3} + 5;` puts the brace-init
        // after an `=`. The prev-sibling check below filters out
        // declaration shapes (`enum X { … }`, `struct X { … }`,
        // …) by requiring an explicit expression-introducer token.
        if (p.kind != NodeKind::ParenGroup
            && p.kind != NodeKind::BracketGroup
            && p.kind != NodeKind::ArgList
            && p.kind != NodeKind::Block
            && p.kind != NodeKind::Root
            && p.kind != NodeKind::NamespaceBody
            && p.kind != NodeKind::ClassBody) {
            return {};
        }
        // #1677 — a CLASS body holds expressions only inside a member's
        // initialiser (`static constexpr P p = P{40};`, a default member
        // initialiser `P q = P{1};`, `w = P{2}.v`). There the brace group
        // stayed a raw `Block`, `var-decl` never folded and the member
        // was dropped. Accept it only after a punctuator that is an
        // expression introducer — never after `;` / `{` (the start of a
        // member, where `Name {` cannot be an expression) and never via
        // `,` (a member-declarator separator, `P a{1}, b{2};`).
        const bool in_class_body = p.kind == NodeKind::ClassBody;
        if (in_class_body) {
            if (i == 0) return {};
            const Node* prev = peek(p, i, -1);
            // `bool v = (bool)P{};`: the pending cast below, in an initializer. Behind the
            // parameters of a function the brace opens its body.
            const bool cast = prev && prev->kind == NodeKind::ParenGroup && follows_initializer_sign(p, i);
            if (!prev || (prev->kind != NodeKind::TokenPunct && !cast)
                || prev->punct_id == PunctuatorId::Semicolon
                || prev->punct_id == PunctuatorId::LeftBrace
                || (prev->punct_id == PunctuatorId::Comma && !follows_comma_of_open_list(p, i)
                    && !comma_in_conditional_operand(
                           p, index_alive_offset(p, i, -1)))) {
                return {};
            }
            // A trailing requires-clause puts a constraint expression
            // right before a member function's BODY: `void f()
            // requires A<T> && B<T> { … }` — the `{` there is the body,
            // never a brace-init of `B<T>`. Stand down when a `requires`
            // sits between the previous member boundary and here.
            for (std::size_t k = i; k-- > 0;) {
                const Node* x = p.children[k].get();
                if (!x) continue;
                if (is_punct(x, PunctuatorId::Semicolon)
                    || x->kind == NodeKind::Block
                    || x->kind == NodeKind::ClassBody) {
                    break;
                }
                if (is_kw(x, KeywordId::Requires)) return {};
            }
        }

        // The previous sibling must put us in expression position.
        // For ParenGroup / BracketGroup / ArgList that's automatic
        // when the type sits at position 0, otherwise the previous
        // must be a `,` (arg separator). For Block (function body)
        // the type must follow `=` / `,` / `return` / `(` / `{` /
        // statement-terminating `;` — anything else (e.g. `enum`,
        // `class`, `struct`, `union` keywords) would mis-classify a
        // declaration as a brace-init prvalue.
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (!prev) return {};
            // At declaration scope (`Root` / `NamespaceBody`) a `,`
            // is a multi-declarator separator, not an arg separator.
            // `Type a {…}, b {…};` must let `multi-decl` fold the
            // second declarator instead of brace-construct-expr eating
            // `b {…}` as a prvalue. Inside a function `Block` the same
            // applies, BUT only when the block looks like a function
            // body — a brace-init block (`{m, Day{d}}` as the inner
            // operand of `MD{...}`) also has `Block` kind and would
            // otherwise be misclassified, killing inner brace-inits.
            // Discriminator: a function-body Block has at least one
            // `;` punctuator or a non-Block statement-kind child; a
            // brace-init Block is exclusively comma-separated Expr-
            // shape entries plus optional nested `Block` siblings for
            // recursive brace-init. (Block itself is a stmt-kind, so
            // we'd misclassify a brace-init that contains a nested
            // brace-init if we accepted Block as the signal.)
            bool block_is_function_body = false;
            if (p.kind == NodeKind::Block) {
                for (const auto& c : p.children) {
                    if (!c) continue;
                    if (is_punct(c.get(), PunctuatorId::Semicolon)) {
                        block_is_function_body = true;
                        break;
                    }
                    if (c->kind != NodeKind::Block
                        && is_stmt_kind(c->kind)) {
                        block_is_function_body = true;
                        break;
                    }
                }
            }
            const bool comma_is_decl_sep =
                (p.kind == NodeKind::Root
                 || p.kind == NodeKind::NamespaceBody
                 || p.kind == NodeKind::ClassBody
                 || block_is_function_body);
            bool ok_prev =
                is_punct(prev, PunctuatorId::Semicolon)
                || (prev->kind == NodeKind::TokenPunct && is_assign_punct(prev->punct_id))
                || (is_punct(prev, PunctuatorId::Comma)
                    && (!comma_is_decl_sep
                        || follows_comma_of_open_list(p, i)
                        || comma_in_conditional_operand(
                               p, index_alive_offset(p, i, -1))
                        // `f(1), W{2};` — an expression statement; also
                        // the list form of `T& r{x}, s{y};`, which the
                        // scope builder reads back as a declaration.
                        || (block_is_function_body
                            && comma_in_expression_statement(
                                   p, index_alive_offset(p, i, -1)))))
                || is_punct(prev, PunctuatorId::LeftBrace)
                || is_punct(prev, PunctuatorId::LeftParen)
                || is_kw(prev, KeywordId::Return)
                // `throw T{...}` — same expression-introducer role as
                // `return`. The throw-expr rule defers while the brace
                // group is still unfolded, so this is the only rule
                // that can build the operand. #568 stage C.
                || is_kw(prev, KeywordId::Throw)
                || is_kw(prev, KeywordId::Case)
                || is_kw(prev, KeywordId::Sizeof)   // of an expression: a type has parentheses
                // `co_await T{}`, `co_yield T{v}`, `co_return T{v};`
                // — each keyword is followed by an expression (a
                // unary-expression, an assignment-expression and an
                // expr-or-braced-init-list), never a declaration. The
                // co-await / co-yield rules fold the bare `T` as their
                // operand otherwise and strand the braces as a Block
                // (#775).
                || is_kw(prev, KeywordId::CoAwait)
                || is_kw(prev, KeywordId::CoYield)
                || is_kw(prev, KeywordId::CoReturn);
            // #3339 — a nested requirement `requires T{1}.g() == 2;`
            // ([expr.prim.req.nested]): a `requires` that begins a
            // requirement is followed by a constraint-expression. One
            // after a declarator is a trailing requires-clause, and the
            // brace after it opens the function's body.
            if (!ok_prev && p.kind == NodeKind::Block
                && is_kw(prev, KeywordId::Requires)) {
                const Node* before = peek(p, i, -2);
                ok_prev = !before || is_punct(before, PunctuatorId::Semicolon)
                    || (is_stmt_kind(before->kind) && before->kind != NodeKind::Block);
            }
            // #3104 — a PACK init-capture `[...xs{args}]`
            // ([expr.prim.lambda.capture]/1, `... identifier
            // initializer`): the prefix `...` opens a capture entry of a
            // bracket group, so `xs{args}` is its direct-initialiser,
            // which lambda-expr reads as it reads `[v{e}]` (#2805).
            // By-ref `[&...xs{e}]` stays out with lambda-expr's.
            if (!ok_prev && p.kind == NodeKind::BracketGroup
                && is_punct(prev, PunctuatorId::Ellipsis)) {
                const Node* entry = peek(p, i, -2);
                ok_prev = !entry || is_punct(entry, PunctuatorId::Comma);
            }
            // Also accept binary-op punctuators as expression-position
            // introducers. `a + T{x}` is valid; without this the
            // brace-init for the RHS doesn't fold and the surrounding
            // `binary-op` rule's defer-on-`{...}` guard ends up
            // stuck because RHS never becomes a non-type expr.
            // `*` introduces expression position only as a BINARY
            // multiply — `a * T{3}`. When the node BEFORE the `*` is a
            // type-shape node, the star is a pointer declarator and
            // `Type * name {}` is a declaration (`char* p{};`, #600);
            // firing here reads it as `char * (p{})` and the whole
            // declaration drops. Mirrors [stmt.ambig]'s declaration
            // preference: `x * T{3}` as a discarded expression
            // statement loses, the ubiquitous pointer-decl wins — but not
            // where no declaration begins: `V q = x * T{3};`.
            // `B<N - 1> const* p{&b};`, `int B<N - 1>::* m{&B<N - 1>::v};`: no expression has `const *` or `:: *` in it.
            if (!ok_prev && (is_punct(prev, PunctuatorId::Star) || is_punct(prev, PunctuatorId::Amp) || is_punct(prev, PunctuatorId::LogicalAnd))) {
                const Node* before = peek(p, i, -2);
                if (is_kw(before, KeywordId::Const) || is_kw(before, KeywordId::Volatile)
                    || is_punct(before, PunctuatorId::ScopeResolution)) return {};
            }
            // `B<N - 1>* p{&b};`, `B<N - 1>& r{b};`: a declarator as soon as the type is there.
            if (!ok_prev && type_node->kind == NodeKind::NameRef
                && (is_punct(prev, PunctuatorId::Star) || is_punct(prev, PunctuatorId::Amp) || is_punct(prev, PunctuatorId::LogicalAnd))
                && (operand_waits_for_list(p, i) || declared_with_late_template_id(p, i))) return {};
            if (!ok_prev && is_punct(prev, PunctuatorId::Star)) {
                const Node* before_star = peek(p, i, -2);
                if (before_star && is_type_kind(before_star->kind)
                    && !(type_node->is_global_qualified && !is_decl_scope_kind(p.kind))
                    && !(p.kind == NodeKind::Block && declared_as_variable_earlier(p, index_alive_offset(p, i, -2), *before_star))
                    && !multiplies_after_an_operand(p, index_alive_offset(p, i, -2))) {
                    return {};
                }
            }
            if (!ok_prev && prev->kind == NodeKind::TokenPunct) {
                switch (prev->punct_id) {
                    case PunctuatorId::Plus:
                    case PunctuatorId::Minus:
                    case PunctuatorId::Star:
                    case PunctuatorId::Slash:
                    case PunctuatorId::Percent:
                    case PunctuatorId::Amp:
                    case PunctuatorId::Pipe:
                    case PunctuatorId::Caret:
                    case PunctuatorId::LeftShift:
                    // `>>` (RightShift) excluded for the same reason
                    // as `>`: it doubles as the template-arg-list
                    // closer `Foo<A<int>>`. Accepting it here lets
                    // `bce` fire on `Foo<A<int>> v{init}` BEFORE the
                    // inner `A<int>` template-id-typed has folded,
                    // eating `v{init}` as `CallExpr(v, InitList)` and
                    // orphaning the outer template-id. The legitimate
                    // `x >> T{...}` shape is rare and the parser still
                    // folds it via binary-op on a later iteration.
                    case PunctuatorId::LogicalAnd:
                    case PunctuatorId::LogicalOr:
                    case PunctuatorId::LessOperator:
                    case PunctuatorId::GreaterOperator:
                    case PunctuatorId::RightShiftOperator:
                    case PunctuatorId::Less:
                    case PunctuatorId::LessEqual:
                    // `>=` and `<=>` ARE accepted (#763). They only
                    // LOOK like the `>` family: no site in
                    // angle_disambig ever counts them towards an angle
                    // span — decision tables A and B count `<`, `>`
                    // and `>>` and nothing else — so `Box<int>= …` is
                    // not a reading cpplet has, and there is no
                    // declaration these can continue. Exactly the call
                    // builtin-functional-cast already made for the
                    // `T(x)` spelling (#701, `is_binary_infix_punct`),
                    // which likewise keeps `<` / `>` out.
                    //
                    // The cost of leaving them out was not a missing
                    // brace-init but a DROPPED DECLARATION: with `{5}`
                    // stuck as a `Block`, `var-decl` never folds, so in
                    //     const bool fits32 =
                    //         … v >= std::int64_t{-2147483648} …;
                    // (deduce_*.cpp) `fits32` is not declared at all and
                    // its own initializer reports it as an undeclared
                    // identifier.
                    case PunctuatorId::GreaterEqual:
                    case PunctuatorId::Spaceship:
                    // `>` itself stays excluded: it genuinely doubles
                    // as the template-id closing `>`, and
                    // brace-construct-expr runs BEFORE
                    // `template-id-typed`. Accepting it here misreads
                    // `Box<int> b{99};` as `Box < int > (b{99})` —
                    // eating the variable name as a prvalue functor.
                    // Separating the two readings needs a backward
                    // angle walk (`angle::find_enclosing_angle`): see
                    // the #2865 arm below the switch.
                    case PunctuatorId::Equal:
                    case PunctuatorId::NotEqual:
                    // `?` is fine — only the ternary uses it as a
                    // separator. `:` is excluded because it doubles
                    // as the enum-underlying-type introducer
                    // (`enum class X : int { ... }`) which would
                    // otherwise be misread as a brace-init.
                    case PunctuatorId::Question:
                    // Unary `!` / `-` / `+` / `~` — `!T{}(args)`
                    // parses as `!((T{})(args))` per C++ precedence
                    // (postfix call binds tighter than unary). Without
                    // these introducers, `unary-prefix` fires first
                    // on `! T` and grabs the TemplateId, leaving the
                    // trailing `{}` / `(...)` chunks stranded.
                    case PunctuatorId::LogicalNot:
                    case PunctuatorId::Tilde:
                    case PunctuatorId::PlusPlus:
                    case PunctuatorId::MinusMinus:
                        ok_prev = true;
                        break;
                    default:
                        break;
                }
            }
            // #2865 — the backward angle walk the `>` note above asks
            // for, the one `builtin-functional-cast` makes for `T(x)`:
            // a `>` with no `<` partner to its left in the statement
            // closes no template-argument list (`Box<int> b{99}` finds
            // its `<`), so it is the relational operator and `a >
            // int{b}` / `a > S{b}` its operand.
            if (!ok_prev && is_punct(prev, PunctuatorId::Greater)
                && !angle::find_enclosing_angle(
                       p, index_alive_offset(p, i, -1),
                       angle::kBackFuncCallDeclarator).found) {
                ok_prev = true;
            }
            // The ternary else-branch — `cond ? T{a} : U{b}` — is an
            // expression position, but `:` is excluded above because it
            // also introduces enum-bases / labels / access-specifiers /
            // ctor-init-lists / base-clauses. Disambiguate by a matching
            // `?` to the left at this level (before any statement
            // boundary): only a ternary pairs `?` with `:`. Without this
            // `c ? P{1,2} : P{3,4}` parses the else as a bare `P` and
            // strands `{3,4}` as a Block.
            // #3056 — inside a paren group, the one other `:` is that
            // of a range-based `for` header, whose for-range-
            // initializer is an expr-or-braced-init-list
            // ([stmt.ranged]/1): `for (int x : V{1, 2, 3})` builds the
            // functional cast. None of the declaration colons above
            // can sit directly in a paren group.
            if (!ok_prev && is_punct(prev, PunctuatorId::Colon)
                && p.kind == NodeKind::ParenGroup) {
                ok_prev = true;
            }
            if (!ok_prev && is_punct(prev, PunctuatorId::Colon)) {
                for (std::size_t back = 2; ; ++back) {
                    const Node* x = peek(p, i, -static_cast<long>(back));
                    if (!x) break;
                    if (is_punct(x, PunctuatorId::Question)) {
                        ok_prev = true;
                        break;
                    }
                    if (is_punct(x, PunctuatorId::Semicolon)
                        || is_punct(x, PunctuatorId::LeftBrace)
                        || is_punct(x, PunctuatorId::Colon)) {
                        break;
                    }
                }
            }
            // A still-UNFOLDED `ParenGroup` holding a lone type spec
            // is a PENDING C-STYLE CAST prefix — `(void) L{}`,
            // `(int) I{5}`, `(B) D{}` — and puts what follows it in
            // expression position exactly as the `(` punctuator does.
            // Without this, `cast-builtin` / `cast-named-primary-ambig`
            // (both LOWER priority than this rule, but the only rules
            // that can consume the ParenGroup) fold `(void) L` into a
            // `CastExpr` with `L` as its operand, and the trailing
            // brace group is stranded as a raw `Block`: the statement
            // `(void)L{};` reached the lowerer as
            // `CastExpr(void, NameRef L)` + a loose `Block` + `;` and
            // Placeholdered ("unsupported statement kind: CastExpr"),
            // while `int y = (int)L{}.v;` lost the whole declaration.
            // The `(T)(x)` and `(T)f()` spellings never had the bug
            // because cast-builtin DEFERS on a following ParenGroup /
            // BracketGroup; a `Block` has no such reading to defer to
            // until this rule has turned it into the cast's operand.
            // Asks the SAME question the two cast rules ask through
            // the shared `paren_group_may_start_cast` (#832 / #669) —
            // a drift between the three strands one spelling of the
            // cast operand. Both halves are load-bearing: the lone
            // type-shape child rules out a call's argument list, and
            // the shared predicate rules out the keyword forms whose
            // parens their own keyword owns — `new (buf) int{}` is a
            // PLACEMENT NEW, not a cast of `int{}`, and folding it
            // here breaks `new_brace_init` / `placement_new`. #1316.
            if (!ok_prev && prev->kind == NodeKind::ParenGroup) {
                const Node* only = nullptr;
                std::size_t alive = 0;
                for (const auto& c : prev->children) {
                    if (!c) continue;
                    ++alive;
                    only = c.get();
                }
                if (alive == 1 && only && is_type_kind(only->kind)
                    && paren_group_may_start_cast(
                           p, index_alive_offset(p, i, -1))) {
                    ok_prev = true;
                }
            }
            if (!ok_prev && p.kind == NodeKind::Block) ok_prev = begins_statement(p, i);
            if (!ok_prev) return {};
        }

        // Validate the Block's children — comma-separated Expr-shape
        // nodes, with optional `DesignatedInit` for aggregate `.x =
        // value` forms. Nested Blocks count as valid aggregate
        // elements (later folded to InitList on a re-pass).
        for (const auto& c : blk->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            if (!c) continue;
            if (!is_expr_kind(c->kind)
                && c->kind != NodeKind::Block) return {};
        }

        // Build the InitList from the Block's children. The Type and
        // the Block may live at non-adjacent physical indices in the
        // parent — earlier rules can leave tombstone slots between
        // them — so use `index_alive_offset` and let `consumed` span
        // the full physical range so the driver erases every slot.
        const std::size_t type_idx = index_alive_offset(p, i, 0);
        const std::size_t blk_idx = index_alive_offset(p, i, 1);
        auto init_list = fresh(NodeKind::InitList, *blk, *blk);
        for (auto& c : p.children[blk_idx]->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            // #865 — reclassify nested raw `Block` elements HERE rather
            // than leaving them for `init-list` "on a re-pass" (what
            // the comment above used to promise). That re-pass cannot
            // happen: `init-list` decides an element is an init-list
            // slot from its PREVIOUS SIBLING, and the loop below drops
            // the commas, so inside the finished `InitList` a nested
            // Block has no `,` / `=` / `return` to its left any more.
            // In practice `init-list` folded the nested Blocks that
            // still had a comma to their left before this rule ran, so
            // only a LEADING one stayed raw — `U{{}, 2, 3}` and
            // `U{{1,2}, 3}` reached the lowerer with a `Block` element
            // and Placeholdered, while `U{1, {}, 3}` / `U{3, {1,2}}`
            // and the declaration spelling `U u{{1,2}, 3}` all worked.
            // Shared with `init-list` so the two spellings of one
            // braced-init cannot produce different trees.
            init_list->children.push_back(
                fold_brace_init_element(std::move(c)));
        }

        // Build the CallExpr wrapper.
        auto type_owned = std::move(p.children[type_idx]);
        auto rep = fresh(NodeKind::CallExpr, *type_owned, *blk);
        rep->children.push_back(std::move(type_owned));
        rep->children.push_back(std::move(init_list));
        return {blk_idx - type_idx + 1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_brace_construct_expr_rule() {
    return std::make_unique<BraceConstructExprRule>();
}
