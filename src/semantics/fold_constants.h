#pragma once

#include "parser/ast.h"

namespace semantics {

// Attempt to fold an AST expression to a literal node — IntegerLit
// or BoolLit. Returns null when the expression isn't a fold-able
// constant (anything beyond literals + arithmetic / comparisons /
// logical / bitwise / unary on literal operands).
//
// Notes:
//   * Function calls aren't folded yet — that needs the IR backend
//     and a pipeline reorder. Pure-literal `template<int N>` args
//     are the common case and what this targets.
//   * The returned node carries the source location of `expr` so
//     diagnostics that name the folded position still point at the
//     original spelling.
NodePtr try_fold_constant(const Node& expr);

// Walks the AST and replaces each non-literal TemplateArgList entry
// with its folded literal form when foldable. Run BEFORE
// `instantiate_all` so the canonical-name builder sees
// `Buf<3+4>` as `Buf<7>` and the template machinery binds
// concrete-int values to NTTPs.
void fold_template_arg_constants(Node& root);

// Walks the AST and drops the dead branch of every `if constexpr`
// whose condition folds to a literal. The IfStmt (marked at parse
// time with `keyword_id == Constexpr`) is replaced in its parent's
// children list with the chosen branch — or an empty Block if the
// false branch has no `else`. Run AFTER instantiate_all so conds
// that depended on template params have been substituted.
//
// `if constexpr` whose condition doesn't fold is left as an
// ordinary IfStmt; lowering and the interpreter treat it like any
// runtime `if`.
void evaluate_if_constexpr(Node& root);

}  // namespace semantics
