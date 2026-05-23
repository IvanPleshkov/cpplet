#pragma once

#include "parser/ast.h"

#include <string>

namespace canonical {

// Spell a template-arg / type-shape node into its canonical string
// form for use as a template-instance identifier. Two semantically-
// equivalent type spellings produce identical output, so the
// instantiator's registration path and the lookup paths in
// `lookup.cpp` / `lower_type.cpp` agree on a single key per
// materialised instance.
//
// Returns true on a recognised shape. The unrecognised-shape policy
// is the caller's: instantiator-style call sites can append an
// `<expr>` placeholder; lookup-style call sites treat false as
// "no match in registry".
//
// NameRef peel rule: a NameRef bound to a `using` / `typedef`
// declaration whose target subtree is NON-DEPENDENT (no unbound
// template parameter NameRefs anywhere) is spelled using the
// target's canonical form, not the alias name. This collapses
//
//     using value_type = char;
//     basic_string<value_type>
//
// into `basic_string<char>` — without the peel the registry would
// gain a phantom `basic_string<value_type, …>` entry that nothing
// else can match, and `lower_type`'s on-demand materialiser would
// loop trying to back it with an ir::Class.
//
// Template-alias heads stay literal: a `template<class T> using
// decay_t = typename decay<T>::type;` alias has a dependent body
// (the `T` NameRef carries `is_dependent=true`), so the chase
// aborts and `decay_t<int>` continues to spell as `decay_t<int>`.
// The same protection applies to member aliases inside an
// unsubstituted class-template body (`using value_type = T`).
//
// Bounded depth-4 chase mirrors `lower_type`'s alias-chase loop.
bool spell(const Node& n, std::string& out);

}  // namespace canonical
