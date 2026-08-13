#pragma once

#include "parser/ast.h"

#include <functional>
#include <string>

struct Declaration;

namespace canonical {

// CB-212: pre-spell hook. Applied to each TEMPLATE-ARG node (the
// elements of a TemplateId's TemplateArgList) just before that arg
// is spelled. If the hook returns a non-null replacement tree, the
// canonicaliser spells the REPLACEMENT instead of the original
// node. Lets the caller plug in alias-template reduction
// (`remove_cvref_t<vector<int>>` → `vector<int>`) without
// re-implementing the rest of the spelling logic — the same hook
// drives both the instantiator's registration path
// (`spell_canonical` in instantiate.cpp) and the IR-side lookup
// path (`Lowerer::spell_arg` in lower_type.cpp), so a single
// type-identity is preserved across the registry boundary.
//
// Returning the empty (default-constructed) function disables the
// hook — equivalent to the no-arg `spell` overload.
//
// Lifetime: the returned NodePtr is owned by the spelling pass
// (held in scratch storage) and freed when spelling returns. The
// hook MUST NOT mutate the input `n`.
using PreSpellHook = std::function<NodePtr(const Node& n)>;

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

// CB-212: same as `spell`, but applies `pre_arg` to each
// TemplateId arg before spelling. Used by callers that want
// alias-template reduction on the canonical key without
// forfeiting the per-shape logic (BuiltinType modifiers,
// FunctionType param spelling, etc.). When `pre_arg` is empty or
// returns null for a given node, the arg is spelled verbatim.
bool spell(const Node& n, std::string& out, const PreSpellHook& pre_arg);

// #657 — enclosing-CLASS qualification for a nested type. When `d`
// is declared directly inside a class (or a chain of classes),
// appends `Outer::[Inner::…]` — outermost first — and returns true.
// Namespaces are NOT part of this prefix (the #357 namespace
// decoration is a separate, deliberate mechanism). Shared by the
// engine's NameRef leg AND overload.cpp's hand-rolled
// `spell_tid_canonical` so both spell a nested class identically:
// without it, `Task::promise_type` and `Gen::promise_type` both
// spelled bare `promise_type` and collapsed to ONE
// `coroutine_handle<promise_type>` registry instance.
bool spell_owner_class_prefix(const ::Declaration& d, std::string& out);

}  // namespace canonical
