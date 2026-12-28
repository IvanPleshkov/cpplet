#pragma once

#include "parser/rule.h"

// Factory declarations for every rule. Each one lives in its own
// `src/parser/rules/<name>.cpp` and constructs an instance of a Rule-
// derived class defined in an anonymous namespace within that file.
// `spike_rules.cpp` is the only consumer; it assembles them into the
// priority-ordered list returned from `spike_rules()`.

RulePtr make_type_keyword_rule();
RulePtr make_int_literal_rule();
RulePtr make_float_literal_rule();
RulePtr make_string_literal_rule();
RulePtr make_char_literal_rule();
RulePtr make_bool_literal_rule();
RulePtr make_nullptr_literal_rule();
RulePtr make_name_ref_rule();
RulePtr make_operator_name_rule();
RulePtr make_this_expr_rule();

RulePtr make_paren_group_rule();
RulePtr make_bracket_group_rule();
RulePtr make_block_rule();

RulePtr make_constrained_auto_rule();
RulePtr make_qualified_type_const_rule();
RulePtr make_pointer_type_rule();
// #747/#748 — `pointer-type` again, in the MAIN fixpoint, fenced to a
// declarator-silhouette ParenGroup. See the comment on
// `ParamPointerTypeRule` (rules/pointer_type.cpp).
RulePtr make_late_pointer_type_rule();
RulePtr make_reference_type_rule();
RulePtr make_late_reference_type_rule();
RulePtr make_array_type_rule();
RulePtr make_init_list_rule();
RulePtr make_brace_construct_expr_rule();
RulePtr make_typename_prefix_rule();
RulePtr make_template_disambiguator_rule();
RulePtr make_qualified_name_rule();
RulePtr make_global_qualifier_rule();

RulePtr make_cast_unary_ambig_rule();
RulePtr make_cast_builtin_rule();
RulePtr make_builtin_functional_cast_rule();
RulePtr make_named_cast_rule();
RulePtr make_cast_named_primary_ambig_rule();
RulePtr make_template_id_typed_rule();
RulePtr make_template_id_ambig_rule();
RulePtr make_template_param_list_rule();
RulePtr make_template_decl_rule();
RulePtr make_deduction_guide_rule();
RulePtr make_template_for_stmt_rule();
RulePtr make_member_access_rule();
RulePtr make_paren_expr_rule();
RulePtr make_unary_prefix_rule();
RulePtr make_unary_logical_sign_rule();
RulePtr make_postfix_inc_dec_rule();
RulePtr make_subscript_expr_rule();
RulePtr make_lambda_expr_rule();
RulePtr make_grouped_declarator_rule();
RulePtr make_func_pointer_decl_rule();
RulePtr make_func_pointer_type_rule();
// Skeleton-composer twin: declines a parameter group `param-list` /
// `arg-list` have not collapsed yet, which `take_param_list_from`
// would read lossily. #1395.
RulePtr make_func_pointer_type_composer_rule();
RulePtr make_func_pointer_return_type_rule();
RulePtr make_func_pointer_param_rule();
RulePtr make_member_func_pointer_decl_rule();
RulePtr make_member_func_pointer_type_rule();
RulePtr make_member_func_pointer_type_composer_rule();
RulePtr make_member_func_pointer_param_rule();
RulePtr make_func_pointer_return_decl_rule();
RulePtr make_nested_func_pointer_decl_rule();
RulePtr make_array_pointer_decl_rule();
// #1694 — skeleton composer only (skeleton_compose.cpp): `T (&f(…))[N]`.
RulePtr make_array_return_declarator_rule();
RulePtr make_abstract_array_ptr_template_arg_rule();   // #1846, skeleton only
RulePtr make_array_pointer_param_rule();
RulePtr make_func_type_template_arg_rule();
// Strict variant for the skeleton composer — see func_pointer.cpp.
RulePtr make_func_type_template_arg_composer_rule();
RulePtr make_multi_decl_rule();
RulePtr make_paren_declarator_rule();  // #3132
RulePtr make_new_expr_rule();
RulePtr make_global_new_prefix_rule();
RulePtr make_delete_expr_rule();
RulePtr make_comma_expr_rule();
RulePtr make_comma_stmt_rule();
RulePtr make_static_assert_decl_rule();
RulePtr make_contract_assert_stmt_rule();
RulePtr make_sizeof_rule();
RulePtr make_sizeof_unary_rule();
RulePtr make_reflection_expr_rule();
RulePtr make_splice_expr_rule();
RulePtr make_typename_splice_rule();
RulePtr make_template_splice_rule();
RulePtr make_noexcept_expr_rule();
RulePtr make_noexcept_spec_condition_rule();
RulePtr make_typeid_expr_rule();
RulePtr make_decltype_expr_rule(bool pending_operand = false);
RulePtr make_underlying_type_rule();
RulePtr make_ternary_expr_rule();
RulePtr make_ternary_comma_rule();
RulePtr make_ternary_reassoc_rule();

RulePtr make_param_list_rule();
RulePtr make_arg_list_rule();

RulePtr make_var_decl_rule();
RulePtr make_bit_field_decl_rule();
RulePtr make_structured_binding_decl_rule();
RulePtr make_designated_init_rule();
RulePtr make_attribute_list_rule(bool gnu_only = false);
RulePtr make_member_pointer_type_rule();
RulePtr make_late_member_pointer_type_rule();
RulePtr make_mem_init_list_rule();
RulePtr make_func_call_rule();
RulePtr make_binary_op_rule();

RulePtr make_return_stmt_rule();
RulePtr make_if_stmt_rule();
RulePtr make_while_stmt_rule();
RulePtr make_for_stmt_rule();
RulePtr make_do_stmt_rule();
RulePtr make_switch_stmt_rule();
RulePtr make_case_label_rule();
RulePtr make_default_label_rule();
RulePtr make_break_stmt_rule();
RulePtr make_continue_stmt_rule();
RulePtr make_goto_stmt_rule();
RulePtr make_label_stmt_rule();
RulePtr make_asm_stmt_rule();
RulePtr make_empty_stmt_rule();
RulePtr make_expr_stmt_rule();

RulePtr make_base_spec_rule();
RulePtr make_class_decl_rule();
RulePtr make_access_spec_rule();
RulePtr make_ctor_decl_rule();
RulePtr make_ctor_def_rule();
RulePtr make_dtor_decl_rule();
RulePtr make_dtor_def_rule();
RulePtr make_out_of_line_dtor_rule();
RulePtr make_func_decl_rule();
RulePtr make_func_def_rule();
RulePtr make_func_param_rescue_rule();
RulePtr make_array_ref_param_rule();
RulePtr make_conversion_op_decl_rule();
RulePtr make_alignas_spec_rule();
RulePtr make_decl_modifier_rule();
RulePtr make_typedef_decl_rule();
RulePtr make_using_alias_rule();
RulePtr make_using_directive_rule();
RulePtr make_concept_decl_rule();
RulePtr make_requires_expr_rule();
RulePtr make_catch_clause_rule();
RulePtr make_try_stmt_rule();
RulePtr make_throw_expr_rule();
RulePtr make_pack_expansion_rule();
RulePtr make_pack_index_rule();
RulePtr make_fold_expr_rule();
RulePtr make_enum_decl_rule();
RulePtr make_elaborated_type_spec_rule();
RulePtr make_namespace_decl_rule();
RulePtr make_linkage_spec_rule();
RulePtr make_co_await_rule();
RulePtr make_co_yield_rule();
RulePtr make_co_return_rule();

// Cross-rule query, cast_named_primary_ambig.cpp → paren_expr.cpp (#916).
// True when the ParenGroup at `p.children[i]` is a `( Name )` cast prefix
// whose operand still has an unconsumed CALL tail — the exact window the
// rule's own CB-202 postfix guard defers on. `paren-expr` outranks
// `func-call` (it must: a single-argument call needs the ParenExpr
// paren-expr produces), so without asking here it would lift the group
// out from under the deferral and destroy the cast reading permanently.
// The rationale in full lives at the definition.
bool cast_named_primary_defers_to_pending_call(const Node& p, std::size_t i);

// Cross-rule query, cast_named_primary_ambig.cpp -> expr_stmt.cpp
// (#1282). True when `p.children[i]` is a `( Name )` ParenGroup sitting
// in a C-STYLE CAST position: whatever expression follows it is that
// cast's OPERAND and must not be claimed as a statement / operand by a
// lower-priority rule. The typedef-name twin of expr-stmt's own
// "pending C-style cast" guard, which only knew the keyword-spelled
// types (`(int)`, `(char*)`). The rationale in full lives at the
// definition.
bool cast_named_primary_group_in_cast_position(const Node& p,
                                               std::size_t i);

// paren_expr.cpp — is the block at `i` the body of a lambda still to be folded
// (`[&]<std::size_t... I>(seq<I...>) { … }(s);`, while `std::size_t ... I` is no parameter yet)?
bool is_body_of_unfolded_lambda(const Node& p, std::size_t i);

// Cross-rule query, cast_unary_ambig.cpp -> paren_expr.cpp (#1472).
// True when the ParenGroup at `p.children[i]` is a `( Name )` cast
// prefix followed by a PREFIX OPERATOR and its operand — `(T)-1`,
// `(T)+1`, `(T)~m`, `(T)!b`, `(T)++n`, `(T)--n`. `paren-expr` outranks
// every rule that can fold a prefix operator, and its lift is terminal,
// so without asking here the cast reading is destroyed permanently: the
// sign forms became a subtraction of an unresolved NAME (a run-time
// Placeholder trap), the other four never folded at all. The rationale
// in full lives at the definition.
bool cast_named_type_defers_to_pending_prefix_operand(const Node& p,
                                                      std::size_t i);

// Cross-rule query, cast_unary_ambig.cpp -> unary_logical_sign.cpp
// (#1472). True when the prefix `-` / `+` at `p.children[i]` belongs to
// a `( Name )` C-style cast still waiting to fold: `cast-unary-ambig`
// claims the operator and its operand TOGETHER, and folding the operand
// alone here would strand the BINARY reading's association
// (`(a)-1*2`). The rationale in full lives at the definition.
bool prefix_sign_defers_to_pending_named_cast(const Node& p,
                                              std::size_t i);

// Cross-rule query, func_param_rescue.cpp -> binary_op.cpp (#927).
// True when the ParenExpr at `p.children[i]` is a mis-folded single
// parameter paren (`(N& r)` read as `(N & r)`) sitting in a declarator
// position, and the `=` just past it is a PURE-SPECIFIER rather than an
// assignment. `binary-op` outranks `func-param-rescue`, so without
// asking here it commits `(N & r) = 0` as an expression and the whole
// `virtual void run(N& r) = 0;` declaration is lost — silently, with the
// method never entering its class. Keyed on the same shared
// `is_vexing_param_paren_expr` silhouette `var-decl` already defers on
// (#713), so whatever this declines, the rescue claims.
// The rationale in full lives at the definition.
bool pure_specifier_defers_to_param_rescue(const Node& p, std::size_t i);

// Per-parse state reset. class_decl.cpp names an unnamed class-specifier
// that carries a declarator (`struct { int x; } s;`) with a monotonic
// `__anon_class_N`; zeroing the sequence at the start of every parse keeps
// the spelling a pure function of the input. Called by
// `parse_tokens_spike` — the parser's single entry point.
void reset_anon_class_names();
// Same scheme for unnamed enum-specifiers with a declarator
// (`enum { RED } e;` → `__anon_enum_N`, rules/enum_decl.cpp, #584).
void reset_anon_enum_names();
// #1738 — the `--program` spelling of an unnamed class / enum: when the
// head keyword `kw` carries an identity (ParserOptions::
// anon_tag_identity, recorded by `parse_tokens_spike`), the name is
// `<prefix>h<identity>` — the hash of what the definition expands to,
// `_<k>` for the k-th repeat of one expansion in one TU — so equal
// expansions in two TUs name one type and different ones two. Empty
// when `kw` has none (every single-TU run); the caller keeps its
// per-parse counter.
std::string_view source_anon_tag_name(std::string_view prefix,
                                      const Node& kw);
