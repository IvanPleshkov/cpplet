#pragma once

// ============================================================
//  angle_roles — which `<` open template-argument lists, asked of the
//  names the translation unit declares
// ============================================================
//
// [temp.names]/3: a `<` after a name opens a template-argument list iff
// the name denotes a template. The parser has no lookup, but it has the
// whole token stream, and two facts follow from that alone:
//
//   * a name the stream declares, and never in a template-declaration,
//     denotes no template anywhere: every `<` after it compares;
//   * a name the stream declares in template-declarations only denotes a
//     template everywhere: every `<` after it opens a list.
//
// `T::k < 3` of a template parameter `T` compares wherever an expression stands:
// a template would be `T::template k<3>`.
//
// Behind `.` and `->` only members count, and the class of a dependent
// object may stand further down: `a.at < b.at` is decided only when no class
// of the whole file has another member `at`.
//
// A name declared both ways (`count` the algorithm and a local `count`) is
// the template where lookup can find no other declaration (a parameter of
// another function; a local variable for `ns::count`; a member of a class, from
// outside of all classes or for `std::count`), and it is the variable where one is declared in an
// enclosing block or parameter list of the same function, or in the class that
// function is defined in: nothing stands between it and the use. A name declared nowhere, and a name that stays
// undecided, keep the heuristics of angle_disambig.h.
//
// `mark_angle_roles` runs on the raw tokens, before any group is folded, and
// leaves the answer on them:
//
//   * a `<`, `>` or `>>` that is an operator gets a PunctuatorId of its own
//     (`LessOperator`, …), so that no matcher of template-argument lists
//     counts it. `spelled_punct` gives the operator back when a rule builds
//     an expression from it;
//   * a `<` that opens a list and the `>` / `>>` that closes one keep their
//     ids and carry `Node::is_pack` (`rules::opens_list`, `closes_list`).
//     Of a `>>` that is about its first half; `int_value` has the other;
//   * such a `<` carries `Node::names_value_template` when every template
//     of the name is a variable template, a function template or a concept:
//     `v<int>[1]` is an element, `A<int>[1]` may be an array type, and
//     `go(f<int>, f<int>)` is a call, no declarator. The TemplateId inherits it.

#include "parser/ast.h"

#include <vector>

namespace angle {

// `tokens` is the whole token stream, one leaf each.
void mark_angle_roles(const std::vector<NodePtr>& tokens);

}  // namespace angle
