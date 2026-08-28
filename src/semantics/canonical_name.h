#pragma once

#include "parser/ast.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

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

// #1049 A — WHERE a node sits in the spelling, threaded by the
// recursion instead of passed as a defaulted bool by each leg.
// POSITION decides qualification, not the caller's identity:
//
//   Pos::Arg        a template ARGUMENT — takes the #657 enclosing-
//                   class prefix AND the #989 enclosing-namespace one.
//                   The same-name-different-namespace collision lives
//                   here, and this is the ONLY position that qualifies
//                   with a namespace.
//   Pos::Head       the head of a TemplateId — owner class yes,
//                   namespace NO: the registry buckets instances under
//                   the bare leaf name and
//                   `Lowerer::canonicalize_template_id` rebuilds that
//                   head by hand, so a namespace prefix here would
//                   split every key in two.
//   Pos::PathFirst  the FIRST component of a QualifiedName — owner
//                   class yes, namespace no.
//   Pos::PathRest   every later component — neither: the qualification
//                   is already spelled by the preceding components
//                   (`Task::promise_type` must not become
//                   `Task::Task::promise_type`).
//
// There is deliberately NO `Pos::Wrapper`. The design sketch
// (docs/design/consolidation/spellers.md) gave declarator wrappers
// (`* & const [] () C::*`) a position of their own that "forwards" the
// enclosing one; forwarding with no separate value is the stronger
// form of the same rule — a wrapper leg cannot even NAME a position
// that drops the qualification, which is exactly the #1040 / #1043 bug
// shape (the `QualifiedType` leg, then the alias-peel leg, silently
// reverting to the unqualified default). Wrappers are transparent:
// they pass their own `Pos` down unchanged, and so does the alias
// peel, so a peeled alias spells at the position its alias name
// occupied.
enum class Pos : std::uint8_t { Head, Arg, PathFirst, PathRest };

// #1049 A — the axes on which the spelling contracts legitimately
// differ, as DATA instead of as three hand-rolled copies of one
// recursion (this engine, overload.cpp's `spell_tid_canonical`,
// deduce.cpp's `spell_instance_key`). Callers pick a PRESET below and
// never assemble one field by field.
struct Contract {
    // Which `using` / `typedef` names disappear from the key.
    //   PeelAny             every non-dependent alias (the registry-key
    //                       contract — see the NameRef peel rule
    //                       documented on `spell` below).
    //   PeelNamespaceScope  only namespace/global-scope aliases; a
    //                       CLASS-scope alias keeps its literal name,
    //                       because a substituted instance's member
    //                       keys use the alias spelling (cb105 — the
    //                       a09d620 landmine; the scope-walk contract).
    //   PeelNone            none at all — the key must match the string
    //                       the registry filed, alias names included
    //                       (#405; deduce's contract).
    enum class Alias : std::uint8_t { PeelAny, PeelNamespaceScope, PeelNone };
    // What happens to defaulted template args. Only `AsWritten` — the
    // AST as `build_mapping` plus the CB-212 hook left it — is
    // implemented in the engine today; `Fill` / `Strip` still live in
    // the callers (overload.cpp's `_fill_defaults` /
    // `_arg_strip_filled`, lookup.cpp, ir/lower_type.cpp) and are
    // collapsed in here by step A4. Asking for one NOW makes `spell`
    // return false rather than silently spelling as-written.
    enum class Defaults : std::uint8_t { AsWritten, Fill, Strip };

    Alias    alias    = Alias::PeelAny;
    Defaults defaults = Defaults::AsWritten;
    bool qualify_owner_class = true;   // #657, gated by Pos
    bool qualify_namespace   = true;   // #989, gated by Pos
    const PreSpellHook* reduce = nullptr;   // CB-212, arg positions only
};

// The three contracts that exist for a reason. Only `registry_key()`
// is WIRED today — it is what the `spell(n, out[, hook])` overloads
// below expand to. The other two exist so that flipping overload.cpp
// (step A2) and deduce.cpp (step A3) onto this engine is a policy
// choice at the call site instead of a fourth copy of the recursion.
//
// NOT YET WIRED: `scope_walk_path()` — overload.cpp still runs its own
// `spell_tid_canonical`, and the cb105 gate here is a port of it, not
// yet the thing under test; `as_registered()` — deduce.cpp still runs
// its own `spell_instance_key`, and that contract's `Defaults::Strip`
// is not implemented in the engine (see `Contract::Defaults`), so the
// preset is deliberately unusable — `spell` returns false — until
// A3/A4 land.
Contract registry_key(const PreSpellHook* reduce = nullptr);
Contract scope_walk_path();
Contract as_registered();

// #1049 A — the ONE spelling entry point. `pos` is the position the
// node occupies in the CALLER's context; the recursion threads it from
// there (see `Pos`). The two overloads below are thin wrappers that
// say `registry_key()` and `Pos::Arg`, and are byte-identical to the
// engine as it stood before A1.
bool spell(const Node& n, const Contract& c, std::string& out,
           Pos pos = Pos::Arg);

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

// The peel DECISION behind the NameRef rule above, exposed so the
// second spelling contract (overload.cpp's hand-rolled
// `spell_tid_canonical`, which spells SCOPE-WALK PATH COMPONENTS)
// can consult the same predicate instead of re-deriving it. Walks
// `head` through its `using` / `typedef` chain (depth ≤ 4) and
// returns the first target that is NOT itself a NameRef; returns
// nullptr when `head` is not an alias, when the chain bottoms out in
// a bare name (an alias to a CLASS — `using SAlias = S;` keeps the
// alias spelling in BOTH contracts), or when the next target still
// carries an unbound template parameter.
//
// Callers decide what to do with the target; the engine spells it,
// while `spell_tid_canonical` additionally requires the alias to be
// namespace/global-scope and the target to be declarator-shaped
// (cb105 — see the LANDMINE comment there).
const Node* peel_alias_target(const Node& head);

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
//
// #989 — `with_namespace` additionally prepends the enclosing
// NAMESPACE chain (`driver::Token`), for callers that need a class's
// key to be unique across namespaces. OPT-IN, and off by default,
// because POSITION decides it, not the caller's identity: an ARG
// takes the prefix, a PATH COMPONENT never does — the head of a
// TemplateId (the registry buckets instances under the bare leaf
// name, and `Lowerer::canonicalize_template_id` rebuilds that head
// by hand) and every non-first component of a QualifiedName (which
// already spells its own path).
//
// All THREE spellers pass it on the same rule (round 2 of #989):
// canonical::spell, overload.cpp's `spell_tid_canonical` and
// deduce.cpp's `spell_instance_key`. They still differ on ALIASES —
// the #405 / cb105 contract, where a scope-walk key keeps a
// class-scope alias's bare name — but they may not differ here: the
// walk has to spell the same string the registry filed, and with
// only the engine qualifying, `namespace drv { std::vector<Tok> }`
// lost `allocator_traits<...>::construct` to the mismatch. See the
// comment on the namespace walk in canonical_name.cpp for the `std`
// exclusion (a scope limit, with the measured cost of lifting it).
bool spell_owner_class_prefix(const ::Declaration& d, std::string& out,
                              bool with_namespace = false);

// ---------------------------------------------------------------
// #1049 A5 — the ONE "bare head + `<` + args + `>`" frame.
//
// Five call sites hand-rolled this frame before A5 (lookup.cpp's
// alias-target instance probe and its defaults-completed retry,
// resolver.cpp's qualified-TemplateId path entry, overload.cpp's
// `callee_path` qualified-head leg and its CB-135/CB-140
// strip-filled outer key). They agreed on the SHAPE — spell the
// bare head leaf, `<`, args joined by `", "`, `>`, bail on the
// first arg that will not spell — and disagreed only on WHICH
// speller runs on the head and on each arg. One of those
// disagreements was an accident: `overload.cpp`'s qualified-head
// leg reached `spell_tid_canonical` through its DEFAULTED
// `allow_ns_prefix=false` while its own NameRef-head sibling two
// lines up spells args with the flag on — the latent #1040 shape.
//
// So the frame is deliberately CONTRACT-AGNOSTIC: it owns the
// punctuation, the separator, the iteration and the bail-out
// discipline, and takes the head and arg spellers as callables.
// Merging the registry-key and scope-walk contracts themselves is
// step A2, not this one; until then a site's contract is visible
// in the callable it passes instead of hidden in a default
// argument.
//
// A speller is a plain function pointer — every call site's speller
// is a free function or a CAPTURELESS lambda, so nothing is erased
// and nothing is allocated (the frame sits on the hot `walk_chain`
// lookup path). Should a future contract need captured state, this
// is where a `function_ref` would go.
using SpellRef = bool (*)(const Node& n, std::string& out);

// A head speller that appends the node's own text verbatim — what
// `resolver.cpp` and `overload.cpp`'s qualified-head legs do (they
// have already required the leaf to be a NameRef and deliberately
// do NOT re-spell it, so no alias peel or #657 prefix applies).
bool spell_head_verbatim(const Node& n, std::string& out);

// The bare head leaf of a TemplateId head: the last component when
// the head is a QualifiedName, the head itself otherwise. The
// registry buckets instances under the leaf name.
const Node& template_id_head_leaf(const Node& head);

// The frame itself. `args` may contain nulls; a null (or an arg the
// speller rejects) fails the frame AFTER the separator for that
// position has been appended, which is what every hand-rolled copy
// did. On failure `out` keeps the partial text — every call site
// either discards it or compares it, never probes with it (see the
// A7 note on overload.cpp's discarded bools).
bool spell_template_id(const Node& head_leaf,
                       const std::vector<const Node*>& args,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out);

// Convenience overload taking the TemplateId's TemplateArgList node
// (null = no args).
bool spell_template_id(const Node& head_leaf, const Node* arg_list,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out);

}  // namespace canonical
