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
std::vector<RulePtr> spike_rules() {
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

    rules.push_back(make_paren_group_rule());
    rules.push_back(make_bracket_group_rule());
    rules.push_back(make_block_rule());
    // `init-list` re-classifies an expression-position `{ … }` Block
    // as an InitList; must run after `block` (which forms the Block)
    // but before var-decl / return-stmt try to absorb it as an Expr.
    rules.push_back(make_init_list_rule());

    rules.push_back(make_qualified_type_const_rule());
    rules.push_back(make_pointer_type_rule());
    rules.push_back(make_reference_type_rule());
    // `array-type` runs before subscript-expr so `int arr[10];` folds
    // into an ArrayType declarator rather than a subscript expression.
    rules.push_back(make_array_type_rule());
    rules.push_back(make_qualified_name_rule());

    // Cast/grouping shape rules. `cast-unary-ambig` MUST precede
    // `paren-expr` and `unary-prefix`: otherwise one of them
    // unilaterally commits to a single interpretation of `(a) * b`,
    // and we never get to record the ambiguity.
    rules.push_back(make_cast_unary_ambig_rule());
    rules.push_back(make_cast_builtin_rule());
    rules.push_back(make_named_cast_rule());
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
    rules.push_back(make_unary_prefix_rule());
    rules.push_back(make_unary_logical_sign_rule());
    rules.push_back(make_postfix_inc_dec_rule());
    // `sizeof` consumes the keyword + a paren wrapper; runs after
    // paren-expr so the inner has already been lifted when it's an
    // expression.
    rules.push_back(make_sizeof_rule());
    // `decltype(expr)` produces a Type-shape node; same family as
    // sizeof-type and runs alongside it so trailing-return contexts
    // (`auto f() -> decltype(x)`) see a typed result.
    rules.push_back(make_decltype_expr_rule());

    rules.push_back(make_var_decl_rule());
    rules.push_back(make_binary_op_rule());
    // `ternary-expr` after `binary-op` so `a < b ? c : d` parses with
    // the comparison folded first into the ternary's condition slot.
    rules.push_back(make_ternary_expr_rule());

    rules.push_back(make_return_stmt_rule());
    rules.push_back(make_if_stmt_rule());
    rules.push_back(make_while_stmt_rule());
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
    rules.push_back(make_expr_stmt_rule());

    // `enum-decl` outranks `class-decl` because `enum class Name { … }`
    // would otherwise be eaten by class-decl on the `class Name` head.
    rules.push_back(make_enum_decl_rule());
    rules.push_back(make_base_spec_rule());
    rules.push_back(make_class_decl_rule());
    rules.push_back(make_access_spec_rule());
    rules.push_back(make_ctor_decl_rule());
    rules.push_back(make_ctor_def_rule());
    rules.push_back(make_dtor_decl_rule());
    rules.push_back(make_dtor_def_rule());
    rules.push_back(make_out_of_line_dtor_rule());
    rules.push_back(make_func_decl_rule());
    rules.push_back(make_func_def_rule());
    // `decl-modifier` runs after the decl rules so it sees a fully-
    // formed FuncDecl / FuncDef / VarDecl / ClassDecl etc. to wrap.
    rules.push_back(make_decl_modifier_rule());
    // `typedef-decl` consumes `[typedef, VarDecl]` after var-decl has
    // formed; `using-alias` matches `using Name = Type ;` directly.
    rules.push_back(make_typedef_decl_rule());
    rules.push_back(make_using_alias_rule());
    // `template-decl` wraps an already-formed ClassDecl / FuncDecl /
    // FuncDef. Sits next to the other top-level declaration rules so
    // the inner decl has been classified by the time we see it.
    rules.push_back(make_template_decl_rule());

    // `namespace-decl` runs at the same level as the other top-level
    // constructors. Its body's inner declarations form first (under
    // the body's still-`Block` kind for var-decl; once this rule
    // renames the body to `NamespaceBody`, func-def / class-decl /
    // namespace-decl can take their turn). The fixpoint driver re-runs
    // until everything settles.
    rules.push_back(make_namespace_decl_rule());

    return rules;
}
