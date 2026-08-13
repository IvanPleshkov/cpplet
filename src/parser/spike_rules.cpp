#include "parser/rule.h"
#include "parser/rules/all.h"

#include <utility>

// Priority order matters: with the priority-first driver, a higher-
// priority rule's match anywhere in the tree beats a lower-priority
// rule's match. Rationale per group:
//
//   1) Leaf rules and structural wrappers come first so later rules
//      see typed leaves and grouped contents to match against.
//   2) `pointer-type` / `reference-type` lift `Type *` / `Type &`
//      BEFORE the unary rule sees the same `*`/`&` and would mis-fire.
//   3) `member-access` outranks any binary op (`.`/`->` bind tightest).
//   4) Unary prefix runs after member-access (and before binary-op),
//      mirroring C++ operator precedence.
//   5) `var-decl` outranks `binary-op` because both touch `=`: we
//      want `int x = expr;` to stay a declaration with initializer,
//      not a BinaryOp(=) between a dangling Type and an Expr.
//   6) `mem-init-list` precedes `func-call`: an init-list entry shares
//      shape with a call and func-call would otherwise swallow it.
//   7) Statement rules (return/if/while/expr-stmt) come AFTER
//      expression rules so the contained Expr forms first.
//   8) Top-level constructors (`class-decl`, `func-def`, `namespace-
//      decl`) are last so they see fully-formed bodies.
// Build the full rule list including the skeleton-covered rules.
// `spike_rules()` (the public name) returns the FILTERED list that
// the main rule-engine fixpoint actually runs — see the wrapper
// below. This builder is the source of truth for which rules exist
// at all, and in what priority order.
namespace {
std::vector<RulePtr> all_rules() {
    std::vector<RulePtr> rules;
    rules.push_back(make_type_keyword_rule());
    rules.push_back(make_int_literal_rule());
    rules.push_back(make_float_literal_rule());
    rules.push_back(make_string_literal_rule());
    rules.push_back(make_char_literal_rule());
    rules.push_back(make_bool_literal_rule());
    rules.push_back(make_nullptr_literal_rule());
    rules.push_back(make_name_ref_rule());
    rules.push_back(make_operator_name_rule());
    rules.push_back(make_this_expr_rule());

    // paren-group / bracket-group / block all pre-folded — see
    // `prefold_groups` in parser.cpp. Removed from rule set: their
    // 73M combined inner_iters (≈79% of total) were redundant with
    // a one-pass O(N) sweep.
    //
    // Side-effect: downstream rules using raw `peek(p, i+k)` to walk
    // siblings (try-stmt, if-stmt, …) need to switch to alive-offset
    // `peek(p, i, +k)` — the old tombstone density that hid their
    // raw-peek bugs is gone.
    //
    // `func-pointer-param` fires very high priority.
    rules.push_back(make_func_pointer_param_rule());
    // Same slot-level contract as `func-pointer-param`: decode one
    // `T (&a)[N]` / `T (*a)[N]` parameter of a multi-parameter list
    // into a ParamDecl so `param-list` can fold the group (#616).
    rules.push_back(make_array_ref_param_rule());
    rules.push_back(make_attribute_list_rule());
    // `init-list` re-classifies an expression-position `{ … }` Block
    // as an InitList; must run after `block` (which forms the Block)
    // but before var-decl / return-stmt try to absorb it as an Expr.
    rules.push_back(make_init_list_rule());
    // `brace-construct-expr` recognises `Type { args }` in expression
    // position as a brace-init prvalue and folds it into
    // `CallExpr(Type, InitList)`. Runs after `init-list` so the
    // var-decl `T t {init}` shape (where init-list fires on the
    // intervening NameRef) is recognised first.
    rules.push_back(make_brace_construct_expr_rule());
    // `typename-prefix` strips a disambiguating `typename` keyword
    // when followed by a type-shape node in arg / template-arg
    // contexts. Lets `__is_convertible_to(A, typename T::nested)`
    // and similar shapes fold to a clean CallExpr.
    rules.push_back(make_typename_prefix_rule());
    // `designated-init` recognises `.name = expr` entries inside a
    // not-yet-classified Block (or an InitList). MUST run before
    // `binary-op` so the `=` between field-name and value isn't
    // folded into a BinaryOp.
    rules.push_back(make_designated_init_rule());

    // `constrained-auto` folds `Concept auto` into a single
    // ConstrainedAutoType. MUST precede the cv / pointer / reference
    // suffix rules: they all key on a type-shaped LEFT sibling, and
    // an unfolded `C auto const&` presents a bare NameRef there
    // (#539).
    rules.push_back(make_constrained_auto_rule());
    rules.push_back(make_qualified_type_const_rule());
    // `access-spec` MUST precede `pointer-type` (and the unary-prefix
    // cluster): a class-body member like `T* p;` sitting right after
    // `private :` would otherwise see the raw colon to the left,
    // pointer-type's "no operator-punct to the left" guard would
    // bail, and unary-prefix would then grab the `*` as a deref
    // before pointer-type ever runs again. Folding `private :` into
    // an AccessSpec first leaves a non-operator left-context for
    // pointer-type to see.
    rules.push_back(make_access_spec_rule());
    // `member-pointer-type` MUST precede `pointer-type`: it absorbs
    // the `Class :: *` chunk that pointer-type would otherwise see
    // (after qualified-name folds `Class::Member` away from us).
    rules.push_back(make_member_pointer_type_rule());
    rules.push_back(make_pointer_type_rule());
    rules.push_back(make_reference_type_rule());
    // `array-type` runs before subscript-expr so `int arr[10];` folds
    // into an ArrayType declarator rather than a subscript expression.
    rules.push_back(make_array_type_rule());
    rules.push_back(make_template_disambiguator_rule());
    rules.push_back(make_qualified_name_rule());
    // `fold-expr` recognises C++17 fold-expression shapes inside a
    // `ParenGroup`. Must run before `pack-expansion` (which would
    // otherwise fold the `...`-containing operand fragment) and
    // before `binary-op`/`paren-expr` for the same reason — those
    // would consume the `pattern op` portion as a regular binary
    // expression and the fold rule could no longer recognise the
    // shape.
    rules.push_back(make_fold_expr_rule());
    // `pack-expansion` folds `[Pattern, ...]` into `PackExpansion`.
    // Sits in the early-formation cluster so subsequent rules
    // (arg-list, template-arg-list, base-spec, ...) see expansions
    // as single children rather than raw `Pattern + Ellipsis` pairs.
    // `pack-index` (`pack...[N]`, C++26 P2662) runs BEFORE
    // `pack-expansion` so the trailing `[N]` window is seen and
    // claimed before pack-expansion converts `[pack, ...]` to a
    // `PackExpansion` node.
    rules.push_back(make_pack_index_rule());
    rules.push_back(make_pack_expansion_rule());

    // `sizeof` runs ahead of `cast-unary-ambig` so `sizeof(T) * 8`
    // claims the `(T)` as the sizeof operand instead of letting
    // `cast-unary-ambig` fold `(T) * 8` into a cast ambiguity (which
    // would leave sizeof with an unresolved cast-typed operand at
    // lower time). See [tests/std/limits/digits_via_template_param.in]
    // and CB-5 for the regression context.
    rules.push_back(make_sizeof_rule());
    // Cast/grouping shape rules. `cast-unary-ambig` MUST precede
    // `paren-expr` and `unary-prefix`: otherwise one of them
    // unilaterally commits to a single interpretation of `(a) * b`,
    // and we never get to record the ambiguity.
    rules.push_back(make_cast_unary_ambig_rule());
    rules.push_back(make_cast_builtin_rule());
    rules.push_back(make_builtin_functional_cast_rule());
    rules.push_back(make_named_cast_rule());
    // `cast-named-primary-ambig` handles a C-cast to a typedef-name
    // applied to a primary — `(size_t)5`, `(MyAlias)x`. Like
    // `cast-unary-ambig` it MUST precede `paren-expr` (which would
    // lift `(name)` into a ParenExpr and strand the operand) and
    // emits an `Ambiguous` the resolver collapses via name lookup.
    rules.push_back(make_cast_named_primary_ambig_rule());
    // C++26 reflection rules — must run BEFORE the template-id
    // rules so SpliceExpr is in place when `template-id-typed`
    // checks for valid heads. Without this ordering the parser
    // fires template-id-typed on raw `[: ^^X :] < args >`
    // tokens, fails (no NameRef / SpliceExpr head yet), and the
    // driver's restart logic doesn't re-wake it after deeply-
    // nested splicer formation. Reflection-expr first (produces
    // the ReflectionExpr that splice-expr consumes), then the
    // splicer variants.
    rules.push_back(make_reflection_expr_rule());
    rules.push_back(make_splice_expr_rule());
    rules.push_back(make_typename_splice_rule());
    rules.push_back(make_template_splice_rule());
    // Template-id rules MUST run before `binary-op`: otherwise
    // `vector < int` is folded into `BinaryOp(<, vector, int)` and
    // `vector<int>` becomes unrecoverable. The typed variant fires
    // when at least one syntactic hint makes the template
    // interpretation unambiguous (a BuiltinType / pointer / ref /
    // qualified / nested-TemplateId arg, multiple args, or a type-
    // position trailing context).
    rules.push_back(make_template_id_typed_rule());
    // `template-id-ambig` follows: handles `f<a>(b)` shape where
    // both template-call and comparison-chain are syntactically
    // valid. Produces `Ambiguous`; resolver picks via lookup.
    rules.push_back(make_template_id_ambig_rule());
    // `template-param-list` recognises `template < params >` early
    // so the `<` / `>` of the parameter list don't get swallowed by
    // `binary-op` when uses of the parameter names follow to the
    // right (e.g. `template <class T> T identity(T x)` has `T >`
    // that binary-op would greedily fold).
    rules.push_back(make_template_param_list_rule());
    rules.push_back(make_member_access_rule());
    // `subscript-expr` belongs in the postfix-operations cluster
    // alongside `member-access`: chains like `a[i].f(x)` need
    // subscript to form first so member-access can see the resulting
    // SubscriptExpr to its left. If subscript ran after func-call,
    // func-call would greedily eat `f(x)` and member-access could no
    // longer match `[SubscriptExpr, ., NameRef]`.
    rules.push_back(make_subscript_expr_rule());
    // `lambda-expr` fires after subscript-expr (so `arr[i]` keeps its
    // subscript interpretation) and before `func-call` / binary-op so
    // a lambda expression is a complete Expr by the time those rules
    // see it. Captures live in the leading BracketGroup; params in
    // the following ParenGroup; body is the trailing Block.
    rules.push_back(make_lambda_expr_rule());

    rules.push_back(make_param_list_rule());
    rules.push_back(make_arg_list_rule());

    // `paren-expr` lifts `( Expr )` to an Expr; must run before
    // `unary-prefix` and `binary-op` so they see a proper Expr in the
    // left-operand position.
    rules.push_back(make_paren_expr_rule());
    // `mem-init-list` must run BEFORE `func-call`: an init-list entry
    // `x_(x)` shares shape with a call, and once func-call swallows
    // `x_` into a `CallExpr` the init-list can no longer recover the
    // name/args split.
    rules.push_back(make_mem_init_list_rule());
    // `func-call` belongs in the postfix-operations cluster too — and
    // must run BEFORE the unary-prefix family. Otherwise `sz() - 1`
    // mis-parses: the empty `ParenGroup` after `sz` is not yet an
    // Expr, so unary-logical-sign's "no Expr to the left" check
    // doesn't block, and `-1` is folded into `UnaryOp(-, 1)` before
    // func-call ever sees `[sz, ParenGroup{}]`.
    rules.push_back(make_func_call_rule());
    // `comma-expr` reclassifies any `ParenGroup{ArgList}` that
    // `func-call` did not consume into a `CommaExpr`. Priority-first
    // ordering guarantees func-call has had its turn everywhere
    // before this rule fires.
    rules.push_back(make_comma_expr_rule());
    rules.push_back(make_unary_prefix_rule());
    rules.push_back(make_unary_logical_sign_rule());
    rules.push_back(make_postfix_inc_dec_rule());
    // `co_await <unary-operand>` — unary-precedence operator. Sits with
    // the unary cluster so `co_await x + 1` parses as `(co_await x) + 1`
    // per the standard.
    rules.push_back(make_co_await_rule());
    // `new Type[…]` / `delete expr` — both at unary precedence. Run
    // alongside the unary cluster. `::new` folds the leading
    // `::` away first so the main rule sees a bare `new` keyword.
    rules.push_back(make_global_new_prefix_rule());
    rules.push_back(make_new_expr_rule());
    rules.push_back(make_delete_expr_rule());
    // `sizeof` is registered at higher priority above (ahead of
    // `cast-unary-ambig`) so it can claim `sizeof(NameRef)` before a
    // trailing `*` / `&` gets pulled into a C-style cast ambiguity.
    // `^^operand` is registered at higher priority above (before
    // `template-id-typed`) so splicer formation reaches
    // `template-id-typed` before it scans.
    // `noexcept(expr)` / `typeid(expr-or-Type)` follow the same
    // keyword-+-paren-wrapper shape; cluster them with sizeof.
    rules.push_back(make_noexcept_expr_rule());
    rules.push_back(make_typeid_expr_rule());
    // `requires (params) { reqs }` — opaque Expr. Sits with `sizeof`
    // because it shares the "keyword + paren-shape (+ block)"
    // family. Must run before binary-op so the `requires` keyword
    // isn't left hanging in expression context.
    rules.push_back(make_requires_expr_rule());
    // `decltype(expr)` produces a Type-shape node; same family as
    // sizeof-type and runs alongside it so trailing-return contexts
    // (`auto f() -> decltype(x)`) see a typed result.
    rules.push_back(make_decltype_expr_rule());
    // `__underlying_type(E)` — type-position intrinsic that folds to
    // a BuiltinType. Same priority band as decltype.
    rules.push_back(make_underlying_type_rule());

    // `concept-decl` precedes binary-op so the `=` in
    // `concept Name = expr` isn't claimed as a BinaryOp(=) before
    // the concept rule can match. Lives in the same priority band as
    // var-decl, which also competes with binary-op for the `=`.
    rules.push_back(make_concept_decl_rule());
    // Function-pointer declarators (`Type (*p)(Params);`) and unnamed
    // function-pointer types (`Type (*)(Params)`) — fold before
    // var-decl / cast-builtin / paren-expr would otherwise grab the
    // `(*p)` / `(*)` chunks as expression shapes.
    rules.push_back(make_func_pointer_decl_rule());
    rules.push_back(make_func_pointer_type_rule());
    // `Type (Class::*Name)(Params) [= Init];` — member function pointer.
    // Sits in the same family; runs after func-pointer-decl so the
    // shapes don't collide.
    rules.push_back(make_member_func_pointer_decl_rule());
    rules.push_back(make_member_func_pointer_type_rule());
    // `Type (*Name)[N] [= Init];` and `Type (&Name)[N] [= Init];` —
    // pointer/reference to array. Same `(...)[...]` declarator family.
    rules.push_back(make_array_pointer_decl_rule());
    // Parameter form of the same declarator family —
    // `void f(int (&a)[N])` / `void g(int (*a)[N])` — fires inside a
    // ParenGroup and produces a `ParamDecl` instead of a `VarDecl`.
    rules.push_back(make_array_pointer_param_rule());
    // `R(args)` as a template argument — `std::function<R(args)>`.
    // Must fire BEFORE template-id-typed validates args.
    rules.push_back(make_func_type_template_arg_rule());
    // `multi-decl` splits `T a, b = 1, c;` into successive VarDecls by
    // peeling the leading declarator each pass. Runs BEFORE var-decl so
    // var-decl sees the residue (just a `T x [= init] ;` shape) after
    // each split.
    rules.push_back(make_multi_decl_rule());
    // Elaborated-type-specifier `(struct|class|union) Name` collapses
    // to just `Name` in type-position contexts. Must run BEFORE
    // `var-decl` so that `struct Foo a = …;` sees `Foo` as a single
    // type slot. Class definitions (`struct Foo { … };`) keep
    // priority via `class-decl` which runs even earlier in the rule
    // table.
    rules.push_back(make_elaborated_type_spec_rule());
    rules.push_back(make_var_decl_rule());
    // `structured-binding-decl` recognises `auto [a, b, …] = init ;`.
    // Must run after `var-decl` won't trip on `auto = init ;` shapes
    // (it won't — auto + bracket-group doesn't satisfy var-decl's
    // `Type Name` requirement), and before generic expression rules
    // consume the BracketGroup.
    rules.push_back(make_structured_binding_decl_rule());
    // `bit-field-decl` sits next to var-decl. It only fires in ClassBody
    // and on the `Type Name : WidthExpr ;` shape, so it does not compete
    // with var-decl's `Type Name ;` / `Type Name = Expr ;` heads.
    rules.push_back(make_bit_field_decl_rule());
    rules.push_back(make_binary_op_rule());
    // `ternary-expr` after `binary-op` so `a < b ? c : d` parses with
    // the comparison folded first into the ternary's condition slot.
    rules.push_back(make_ternary_expr_rule());
    // `ternary-reassoc` repairs the residue when that race goes the
    // other way and the ternary captured only the tail of its
    // condition (`X::v == 3 && q == 1 ? a : b`). Registered right
    // after ternary-expr: it consumes the mis-shaped BinaryOp the two
    // rules jointly produced, and its output can't re-trigger either.
    rules.push_back(make_ternary_reassoc_rule());
    // `throw <expr>` / bare `throw` — produces a ThrowExpr (Expr-shape).
    // Runs after binary-op / ternary so its operand has already folded;
    // before expr-stmt so the trailing `;` can wrap a ThrowExpr.
    rules.push_back(make_throw_expr_rule());
    // `co_yield <assignment-expression>` — loose precedence per
    // standard. Must run AFTER binary-op / ternary so `co_yield a + b`
    // parses as `co_yield (a + b)`, not `(co_yield a) + b`.
    rules.push_back(make_co_yield_rule());

    rules.push_back(make_return_stmt_rule());
    // `co_return [expr];` parallels return-stmt — same Block-context
    // shape with optional trailing Expr.
    rules.push_back(make_co_return_rule());
    rules.push_back(make_if_stmt_rule());
    rules.push_back(make_while_stmt_rule());
    // `template for (...)` must fire BEFORE the plain `for` rule
    // would consume the `for` keyword on its own.
    rules.push_back(make_template_for_stmt_rule());
    rules.push_back(make_for_stmt_rule());
    rules.push_back(make_do_stmt_rule());
    rules.push_back(make_switch_stmt_rule());
    // case/default fire inside the switch body's Block. They must
    // form before the body is consumed by switch-stmt, but since the
    // driver iterates post-order, the inner-block rules fire first
    // anyway.
    rules.push_back(make_case_label_rule());
    rules.push_back(make_default_label_rule());
    rules.push_back(make_break_stmt_rule());
    rules.push_back(make_continue_stmt_rule());
    rules.push_back(make_goto_stmt_rule());
    rules.push_back(make_label_stmt_rule());
    rules.push_back(make_asm_stmt_rule());
    // `empty-stmt` folds a leftover `;` in a Block. Registered after
    // every statement rule that swallows its own terminator so that in
    // a single pass those get first refusal on the semicolon (#574).
    rules.push_back(make_empty_stmt_rule());
    // `catch-clause` and `try-stmt` are statement-tier rules.
    // catch-clause must precede try-stmt so try-stmt sees fully-
    // formed CatchClause siblings to absorb. Both fire before
    // expr-stmt to keep the leading `try` / `catch` keywords from
    // dribbling into expression position.
    rules.push_back(make_catch_clause_rule());
    rules.push_back(make_try_stmt_rule());
    // `static-assert-decl` MUST run BEFORE `expr-stmt` so the
    // `static_assert(cond);` shape isn't pre-folded into
    // `TokenKw static_assert + ExprStmt(ParenExpr)` — the
    // static-assert rule expects the un-wrapped `ParenExpr ;`
    // operand and can't see through an ExprStmt wrapper.
    rules.push_back(make_static_assert_decl_rule());
    rules.push_back(make_contract_assert_stmt_rule());
    // `comma-stmt` must precede `expr-stmt`: otherwise expr-stmt
    // claims the last operand of `a = 1, b = 2;` on its own and
    // strands the rest of the comma chain in the Block.
    rules.push_back(make_comma_stmt_rule());
    rules.push_back(make_expr_stmt_rule());

    // `enum-decl` outranks `class-decl` because `enum class Name { … }`
    // would otherwise be eaten by class-decl on the `class Name` head.
    rules.push_back(make_enum_decl_rule());
    rules.push_back(make_base_spec_rule());
    rules.push_back(make_class_decl_rule());
    rules.push_back(make_ctor_decl_rule());
    rules.push_back(make_ctor_def_rule());
    rules.push_back(make_dtor_decl_rule());
    rules.push_back(make_dtor_def_rule());
    rules.push_back(make_out_of_line_dtor_rule());
    // `func-param-rescue` rewrites the "vexing parse" single-param
    // case `Type Name (X & Y)` from ParenExpr-of-BinaryOp into a
    // proper ParenGroup-of-ParamList, so func-decl / func-def see
    // it as a function-shape on the next iteration.
    rules.push_back(make_func_param_rescue_rule());
    // `conversion-op-decl` fires inside ClassBody on
    // `operator <Type> () [const]? ;` shapes that lack a leading
    // return-type slot. Runs before func-decl so the implicit
    // return type can be synthesised.
    rules.push_back(make_conversion_op_decl_rule());
    rules.push_back(make_func_decl_rule());
    rules.push_back(make_func_def_rule());
    // `decl-modifier` runs after the decl rules so it sees a fully-
    // formed FuncDecl / FuncDef / VarDecl / ClassDecl etc. to wrap.
    rules.push_back(make_decl_modifier_rule());
    // `alignas(N)` is a decl-prefix specifier — runs after the decl
    // forms so it can grab the trailing decl and discard the spec
    // (semantics doesn't track alignment yet).
    rules.push_back(make_alignas_spec_rule());
    // `typedef-decl` consumes `[typedef, VarDecl]` after var-decl has
    // formed; `using-alias` matches `using Name = Type ;` directly.
    rules.push_back(make_typedef_decl_rule());
    rules.push_back(make_using_alias_rule());
    // `using-directive` covers the no-`=` shapes: `using X;`,
    // `using namespace X;`, `using enum X;`. Runs after
    // using-alias so the alias path takes precedence when `=` is
    // present.
    rules.push_back(make_using_directive_rule());
    // `static_assert(cond[, msg]);` — registered earlier in the rule
    // table (right before `expr-stmt`) so it claims the
    // `static_assert(...);` shape before expr-stmt wraps the paren
    // into an ExprStmt.
    // `template-decl` wraps an already-formed ClassDecl / FuncDecl /
    // FuncDef. Sits next to the other top-level declaration rules so
    // the inner decl has been classified by the time we see it.
    rules.push_back(make_template_decl_rule());
    // `deduction-guide` recognises the C++17 explicit guide shape
    // (`template<...> Tmpl(params) -> Tmpl<...>;`). The leading
    // `TemplateParamList` already exists as a folded sibling at this
    // point (template-param-list rule ran earlier); the rule
    // consumes that + the CallExpr + `->` + result TemplateId/ExprStmt.
    // Must sit after `template-decl` so the regular `template<...>
    // class/function` shapes win when they apply.
    rules.push_back(make_deduction_guide_rule());

    // `namespace-decl` runs at the same level as the other top-level
    // constructors. Its body's inner declarations form first (under
    // the body's still-`Block` kind for var-decl; once this rule
    // renames the body to `NamespaceBody`, func-def / class-decl /
    // namespace-decl can take their turn). The fixpoint driver re-runs
    // until everything settles.
    rules.push_back(make_namespace_decl_rule());
    // `linkage-spec` recognises the braced `extern "C" { ... }` form —
    // same body-folding story as namespace-decl just above (#589).
    rules.push_back(make_linkage_spec_rule());

    return rules;
}
}  // namespace

// Main rule-engine fixpoint rule set: the full list minus rules the
// skeleton handles inline. Removing those rules from the dispatcher's
// loop is what gives the skeleton its measurable win — fewer rules
// at each position means fewer kind-mask checks and apply() calls.
//
// Currently excluded (skeleton handles fully):
//   - All 8 `is_leaf_conversion()` rules — name_ref, the 6 literals,
//     this_expr. Skeleton's compose_leaves_at_scope canonicalises
//     every TokenX leaf in every container.
//   - qualified-type-const, template-disambiguator, typename-prefix,
//     member-pointer-type. Composer rules whose skeleton coverage
//     passes the full test suite.
//   - elaborated-type-spec. The rule's only context the skeleton
//     can't reach is ParamList (built later by param_list rule);
//     no test exercises that case, and revisiting it would mean
//     adding a post-fixpoint pass just for one rule.
//
// Other composer rules (pointer-type, reference-type, array-type,
// qualified-name, template-id-typed) stay in the main fixpoint as
// well — skeleton fires them, but edge cases need the dispatcher's
// priority-first cross-rule interactions:
//
//   - pointer/ref/array-type: `T* arr[N]` shapes need ordering
//     that skeleton's local fixpoint doesn't reproduce.
//   - qualified-name: reflection splicers produce QualifiedName
//     components mid-pipeline; skeleton's local pass misses those.
//   - template-id-typed: `bool_constant<__is_void(T)>` needs
//     func_call (expression-only) to fire first; the dispatcher
//     interleaves them across passes.
//
// Structural decl rules (namespace_decl, class_decl, func_def, …)
// also stay in the main fixpoint. The skeleton dispatches via their
// extracted *_logic::try_match at decl-scope positions, but the
// dispatcher's whole-tree fixpoint catches re-fire cases after
// DeclModifierList wrapping etc.
std::vector<RulePtr> spike_rules() {
    auto all = all_rules();
    std::vector<RulePtr> kept;
    kept.reserve(all.size());
    for (auto& r : all) {
        if (r->is_leaf_conversion()) continue;
        const std::string_view n = r->name();
        if (n == "qualified-type-const") continue;
        if (n == "template-disambiguator") continue;
        if (n == "typename-prefix") continue;
        if (n == "member-pointer-type") continue;
        if (n == "pointer-type") continue;
        if (n == "reference-type") continue;
        // NOT excluded: the skeleton fires array-type before the main
        // fixpoint has folded a BracketGroup's contents, so a bound that
        // is not already a single leaf (`buf[2+2]`, `buf[sizeof(S)]`,
        // `buf[(4)]`) fails the rule's single-Expr content check there
        // and, with the rule filtered out, never gets a second chance —
        // the whole declaration stays unfolded. Keeping it in the main
        // fixpoint gives it that retry (matches the comment above).
        if (n == "operator-name") continue;
        if (n == "access-spec") continue;
        if (n == "elaborated-type-spec") continue;
        // Tried removing decl rules: var-decl / typedef-decl /
        // using-alias / using-directive / concept-decl /
        // static-assert-decl all accept Block as parent (can appear
        // inside function bodies). Skeleton's walk_decl_scope_impl
        // only handles Root / NamespaceBody / ClassBody decl scopes;
        // it doesn't dispatch decl rules inside Block. So main
        // fixpoint must keep these rules to handle block-scope decls.
        // Could extend skeleton to Block-scope decl dispatch as a
        // future improvement.
        // qualified-name + template-id-typed kept in main fixpoint:
        // - qualified-name: removal breaks reflection-splice semantic
        //   tests (template arg deduction needs the qname formed by
        //   the dispatcher's cross-pass interleaving).
        // - template-id-typed: needs to fire AFTER func_call produces
        //   CallExpr for cases like `bool_constant<__is_void(T)>`.
        //   func_call is expression-only and stays in main fixpoint.
        kept.push_back(std::move(r));
    }
    return kept;
}
