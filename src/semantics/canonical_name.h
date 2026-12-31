#pragma once

#include "parser/ast.h"
#include "target/target.h"

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <vector>

struct Declaration;

namespace semantics { enum class NttpIdentity; }   // fold_constants.h

namespace canonical {

// CB-212: pre-spell hook. Applied to each TEMPLATE-ARG node (the
// elements of a TemplateId's TemplateArgList) just before that arg
// is spelled. If the hook returns a non-null replacement tree, the
// canonicaliser spells the REPLACEMENT instead of the original
// node. Lets the caller plug in alias-template reduction
// (`remove_cvref_t<vector<int>>` → `vector<int>`) without
// re-implementing the rest of the spelling logic — the same hook
// drives both the instantiator's registration path
// (`spell_canonical` in instantiate_keys.cpp) and the IR-side lookup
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
//   Pos::Head       the head of THE key's own TemplateId — owner class
//                   yes, namespace NO: the registry buckets instances
//                   under the bare leaf name and
//                   `Lowerer::canonicalize_template_id` rebuilds that
//                   head by hand, so a namespace prefix here would
//                   split every key in two. A TemplateId nested inside
//                   an ARG has a head too, but that head is a
//                   component of the enclosing key rather than the
//                   key's own head, so it spells at `Pos::PathFirst`
//                   — the same two qualification answers, and the one
//                   distinction `Contract::Path::LeafHead` (#405 /
//                   A3) needs: `Holder<std::vector<int>>` truncates
//                   its OWN head to `Holder` and keeps `std::vector`
//                   whole, which is the shape the registry filed.
//   Pos::ArgHead    the head of a TemplateId that IS an argument
//                   (#1346). Behaves like `Pos::PathFirst` on every
//                   axis but one: it takes the #989 enclosing-
//                   NAMESPACE prefix, and it takes it from the head's
//                   DECLARATION rather than from the path the argument
//                   happened to be written with. Without it the
//                   qualification of a class-template ARGUMENT is a
//                   property of the SPELLING: `Counter<A::Thing<int>>`
//                   kept `A::` while `Counter<Thing<int>>` (a `using
//                   namespace A;`, or the substituted body of a
//                   namespace-scoped alias template) spelled it bare,
//                   so ONE type filed TWO keys and two sets of
//                   statics. A non-template class argument never had
//                   the bug — `spell_owner_class_prefix` already
//                   derives its prefix from the declaration at
//                   `Pos::Arg` — so this is that same rule reaching
//                   the one position it could not name.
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
enum class Pos : std::uint8_t { Head, Arg, ArgHead, PathFirst, PathRest };

// #1049 A — the axes on which the spelling contracts legitimately
// differ, as DATA instead of as three hand-rolled copies of one
// recursion (this engine, overload_types.cpp's `spell_tid_canonical`,
// deduce_types.cpp's `spell_instance_key` — both now wrappers on the
// engine). Callers pick a PRESET below and never assemble one field
// by field.
struct Contract {
    // Which `using` / `typedef` names disappear from the key.
    //   PeelAny             every non-dependent alias (the registry-key
    //                       contract — see the NameRef peel rule
    //                       documented on `spell` below).
    //   PeelNamespaceScope  only namespace/global-scope aliases IN A
    //                       PATH POSITION (`Pos::Head` / `PathFirst` /
    //                       `PathRest`); a CLASS-scope alias keeps its
    //                       literal name there, because a substituted
    //                       instance's member keys use the alias
    //                       spelling (cb105 — the a09d620 landmine; the
    //                       scope-walk contract). In `Pos::Arg` EVERY
    //                       contract peels (#1306 / #1307): an argument
    //                       is a type, and the registry filed the
    //                       instance under the peeled type.
    // A third answer, `PeelNone` (#405: peel nothing, the key must
    // match the string the registry filed alias names and all), was
    // RETIRED 2026-09-05 — `as_registered()` was its only user and
    // C-1a/C-2 removed the reason it existed; the full history is at
    // that preset in canonical_name.cpp.
    enum class Alias : std::uint8_t { PeelAny, PeelNamespaceScope };
    // What happens to defaulted template args.
    //   AsWritten  the AST as `build_mapping` plus the CB-212 hook
    //              left it.
    //   Strip      skip every arg flagged `is_default_filled_arg` —
    //              the shape the registry keyed before
    //              `build_mapping` appended the defaults (CB-203 /
    //              CB-205). Implemented in the engine by A3, at EVERY
    //              TemplateId depth, because that is what deduce's
    //              hand-rolled copy did.
    //   Fill       complete a TemplateId's MISSING TRAILING args from
    //              the head template's parameter defaults
    //              (`equal_to<>` → `equal_to<void>`), recursively.
    //              The instantiator keys instances with the defaults
    //              RESOLVED, so a receiver whose declared type still
    //              carries the unfilled default misses the registry —
    //              the searcher/#125 root cause. Landed in the engine
    //              by A4; the four hand-rolled copies are gone.
    enum class Defaults : std::uint8_t { AsWritten, Fill, Strip };

    // `DefaultsAt` (WHERE the `Defaults` policy applies: All / TopOnly /
    // NestedOnly) was the fourth A4 datum retired by A9 (2026-09-04) —
    // every preset fills/strips at every TemplateId depth; evidence in
    // docs/design/consolidation/spellers.md.

    // #1049 A4 — what a `Fill` does with a parameter list it cannot
    // complete, and what an unusable head does to the whole spelling.
    //   StopAtFirstGap  overload_types.cpp's copy: stop filling at the
    //                   first parameter with no default, and spell an
    //                   arg list LONGER than the parameter list as
    //                   written. An arg whose spelling comes back
    //                   EMPTY (the placeholder arg `Tmpl<>` parses)
    //                   counts as physically absent.
    //   Exact           lookup.cpp's / lower_type.cpp's copies: more
    //                   args than parameters, or a gap with no
    //                   default, FAILS the spelling.
    enum class FillGap : std::uint8_t { StopAtFirstGap, Exact };

    // `Fallback` (WHAT a contract does when its `Fill`/`Strip` leg
    // cannot run: AsWritten / Fail / FailAtHead) was retired by A9
    // (2026-09-08) — every preset now takes the engine's own answer:
    // re-spell under `base_of` when the leg cannot run, `false` when
    // the HEAD itself is unspellable. Evidence in
    // docs/design/consolidation/spellers.md.

    // #1049 A4 ROUND 2 — how a `Path`-TRUNCATED QualifiedName leaf is
    // emitted. A9 (2026-09-08) ATTEMPTED the retirement onto the
    // engine's own `Verbatim` and STOPPED: it undoes #1172 (eight
    // capture files, `Outer::Box<int*, eq<void>>::operator()<int*>`
    // keys as `Outer::Box::operator()<int*>` and every member lowers
    // to a Placeholder). The datum stays.
    //   Verbatim  #405 / A3: the components being dropped WERE the
    //             qualification, so re-deriving one from
    //             `resolved_decl` would put back a different spelling
    //             than the one the registry holds. No alias peel, no
    //             #657 prefix.
    //   Respell   overload_types.cpp's fill, which picked the leaf out of the
    //             QualifiedName by hand and handed it to the ORDINARY
    //             NameRef leg — so a CLASS-NESTED head takes its #657
    //             owner prefix (`Outer::Searcher`) and a
    //             namespace-scope alias head is peeled.
    enum class TruncatedLeaf : std::uint8_t { Verbatim, Respell };

    // #405 / A3 — how a QualifiedName spells. A class-template
    // instance is filed under several shapes depending on the
    // registration path and era, and deduce_expressions.cpp's receiver-key probes
    // walk that ladder; these are the two axes its `InstanceKeyStyle`
    // called `full_head` / `full_args`.
    //   Full      every QualifiedName keeps its `a::b::c` path. The
    //             registry-key and scope-walk contracts, always.
    //   LeafHead  the key's OWN head (`Pos::Head`) truncates to its
    //             leaf, everything else keeps its path — the
    //             `inst->name` form instantiate_keys.cpp's
    //             `spell_canonical` writes (bare primary name + `<` +
    //             engine-spelled args + `>`).
    //   LeafHeads EVERY TemplateId head truncates to its leaf
    //             (`Pos::Head` and `Pos::PathFirst` alike), args keep
    //             their path — lookup.cpp's fill, which appended the
    //             head leaf's raw text at every depth while spelling
    //             its args through the ordinary engine (#1049 A4).
    //   Leaf      every QualifiedName truncates to its leaf, in head
    //             and arg position alike — the oldest registration
    //             shape, and the one `spell_instance_key`'s default
    //             `InstanceKeyStyle{}` probed with.
    // A truncated leaf is emitted VERBATIM: no alias peel and no #657
    // prefix, because the preceding components it dropped were the
    // qualification.
    enum class Path : std::uint8_t { Full, LeafHead, LeafHeads, Leaf };

    // `FillHead` (HOW a `Fill` finds the head's primary template:
    // LeafNameRef / QualifierFirst / LeafTypeDecl) was retired by A9
    // (2026-09-08) onto lookup.cpp's `QualifierFirst` answer: the
    // primary behind a head is a property of the HEAD, and a
    // class-nested head pins the PATH node, not its leaf (#1172).
    // Retiring onto the leaf-only rule instead REGRESSED
    // tree_interp/global_qualified_multicomponent_type. Evidence in
    // docs/design/consolidation/spellers.md.

    Alias    alias    = Alias::PeelAny;
    Defaults defaults = Defaults::AsWritten;
    Path     path     = Path::Full;
    bool qualify_owner_class = true;   // #657, gated by Pos
    bool qualify_namespace   = true;   // #989, gated by Pos
    // #946 — restrict the #657 owner-class prefix to a REAL class or
    // enum declaration, so an ALIAS never takes one. Only the
    // as-registered contract needs it: an alias whose target cannot
    // be reached (a DEPENDENT alias, or a chase that bottoms out)
    // survives even the peel, reaches the prefix leg, and its key
    // must stay the bare name the registry filed (the cb105
    // contract). The other peeling contracts must NOT set it — under
    // them a class-scope alias that survives the peel (`using SAlias
    // = S;`, whose chase bottoms out in a bare name) has always taken
    // the prefix, and A1 pinned that spelling byte-for-byte.
    bool prefix_real_class_only = false;

    // ---- #1049 A4: the axes the fill/strip copies disagreed on ----
    FillGap    fill_gap    = FillGap::Exact;
    TruncatedLeaf truncated_leaf = TruncatedLeaf::Verbatim;

    // `strip_filled_set` (WHICH predicate `Defaults::Strip` uses: the
    // `is_default_filled_arg` Node flag alone, or that flag widened
    // by the instantiator's LIVE pointer-set of appended TemplateIds,
    // CB-201(a)) was retired by A9 (2026-09-08) — every preset now
    // uses the flag, which is what A3 put in the engine and what the
    // registry's own key carries. Evidence in
    // docs/design/consolidation/spellers.md.

    // The TemplateId head is emitted VERBATIM — the leaf's own text
    // (`Contract::Path::LeafHead` / `Leaf`) or the whole `a::b::leaf`
    // chain (`Path::Full`), with NO alias peel and NO #657/#989
    // prefix. All five IR heads and lookup.cpp's fill head spelled
    // this way; the engine's own head does not (spellers.md, the
    // "positions × contracts" table row "TemplateId HEAD"). A head
    // that is not a NameRef chain takes `fallback`.
    bool head_verbatim = false;

    // T2 (#2300) — the target a non-type argument's VALUE is computed on
    // (`sizeof(long)`, `(char)300` in a key). Set by every preset below,
    // which all take it: there is no default target and no process-wide
    // one, so a key is always spelled for the compilation that asks.
    const target::TargetInfo* target_info = nullptr;
};

// The three contracts that exist for a reason. `registry_key()` is
// what the `spell(n, out[, hook])` overloads below expand to;
// `scope_walk_path()` is WIRED since A2 (#1049) — overload_types.cpp's
// `spell_tid_canonical` is a thin wrapper that maps its two position
// flags onto `Pos` and calls `spell` under it, so the cb105 gate in
// `peel_under` is the thing under test, not a port of it.
//
// `as_registered()` is WIRED since A3 (#1049) — deduce_types.cpp's
// `spell_instance_key` is gone and its ten call sites name this
// preset. Its two parameters are the axes its `InstanceKeyStyle`
// carried: which QualifiedName shape the registry filed
// (`Contract::Path`) and whether the default-filled args
// `build_mapping` appended are stripped back off. `Defaults::Fill`
// is still unimplemented and still refused (A4).
Contract registry_key(const target::TargetInfo& ti);
Contract scope_walk_path(const target::TargetInfo& ti);
Contract as_registered(const target::TargetInfo& ti,
                       Contract::Path path = Contract::Path::Leaf,
                       bool strip_defaults = false);

// #1049 A4 — the four default-arg contracts, one preset each. They
// are variants of the three above, and they exist as named presets
// for the same reason: a call site picks one, it never assembles a
// `Contract` field by field.
//
// `scope_walk_fill()` / `scope_walk_strip()` are overload_types.cpp's
// `spell_tid_canonical_fill_defaults` / `_arg_strip_filled` — the
// scope-walk contract plus the CB-135 receiver-key retry policy
// (`Path::LeafHead`: the receiver's own head is keyed bare, nested
// heads keep their path).
Contract scope_walk_fill(const target::TargetInfo& ti);
Contract scope_walk_strip(const target::TargetInfo& ti);

// `lookup_fill()` is lookup.cpp's `spell_type_canonical_with_defaults`
// — the registry key with a verbatim leaf head, filling at EVERY
// depth, falling back to the plain spelling when the head has no
// resolved primary (CB-T4.5, `chrono::seconds`).
Contract lookup_fill(const target::TargetInfo& ti);

// `ir_fill(hook)` / `ir_strip()` are ir/lower_type.cpp's
// `canonicalize_template_id_with_defaults` and the
// `canonicalize_template_id_strip_filled` / `spell_arg_strip_filled`
// pair (CB-167). Both spell the head verbatim; `ir_fill` fills the
// TOP level only and routes its args through the CB-212 hook, while
// `ir_strip` strips everything BELOW the top and keeps every
// top-level arg.
Contract ir_fill(const target::TargetInfo& ti);
Contract ir_strip(const target::TargetInfo& ti);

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
bool spell(const Node& n, std::string& out, const target::TargetInfo& ti);

// CB-212: same as `spell`, but applies `pre_arg` to each
// TemplateId arg before spelling. Used by callers that want
// alias-template reduction on the canonical key without
// forfeiting the per-shape logic (BuiltinType modifiers,
// FunctionType param spelling, etc.). When `pre_arg` is empty or
// returns null for a given node, the arg is spelled verbatim.

// The peel CHASE behind the NameRef rule above (the contract's
// `peel_under` gates it by owning scope). Exposed because lookup.cpp
// and the CB-212 hook consult the same chase. Walks
// `head` through its `using` / `typedef` chain (depth ≤ 4) and
// returns the first target that is NOT itself a NameRef; returns
// nullptr when `head` is not an alias, when the chain bottoms out in
// a bare name (an alias to a CLASS — `using SAlias = S;` keeps the
// alias spelling in BOTH contracts), or when the next target still
// carries an unbound template parameter.
//
// Callers decide what to do with the target; inside the engine that
// decision is `Contract::Alias` (the scope-walk preset accepts only
// a namespace/global-scope alias — cb105).
// `depth_exceeded`, when non-null, is set to true iff the walk stopped
// because the budget (16 plain hops, 4 members of instances) ran out
// WITH the chain still standing on an alias — the C-5 depth cut. Every other nullptr return ("not an
// alias", "unbound parameter", "no target") leaves it alone.
const Node* peel_alias_target(const Node& head,
                              bool* depth_exceeded = nullptr);

// C-5 (instance-aliases.md §4) — the two alias-peel budgets used to be
// SILENT: `peel_alias_target` and instantiate_aliases.cpp's
// `try_reduce_alias_template_id_impl` (depth 8) both returned "no
// reduction", which every caller spells as the literal alias NAME —
// exactly the decoy-minting spelling the whole C family is about, and
// indistinguishable from "this is not an alias". A cut now spells this
// marker instead — and the marker is PER ALIAS DECLARATION
// (`<alias-depth-exceeded:P5@19:1>`), not one shared string.
//
// Round-2 review finding, and the reason for the `:name@line:col` tail:
// this engine also FILES keys, so a single shared marker made every
// over-budget chain ONE key — two 5-hop chains `P5 -> Cell` and
// `Q5 -> Dell` became one `Box<<alias-depth-exceeded>>` instance and a
// legal program that runs on HEAD (exit 42) trapped. Distinctness
// restores HEAD's key separation while keeping the two properties the
// cut is for: no key a REAL spelling produces can contain the marker,
// and the cut is visible.
//
// Not a refusal at `materialize_one` (C-4 (b)'s rule for an argument the
// engine cannot render as identity), on purpose: the type here IS
// renderable — only this engine's hop budget declined to render it — so
// refusing the request would reject a program HEAD compiles and runs,
// which is a STOP by this family's own rule. C-4 (b) is about an
// argument with no renderable identity at all (a per-instance object
// with no value), and that stays a refusal.
extern const char kAliasDepthExceeded[];   // the prefix, without `>`

// Append the per-alias marker for `n` (a NameRef / QualifiedName whose
// alias chain ran out of budget) to `out`.
void spell_alias_depth_marker(const Node& n, std::string& out);

// One stderr line per cut under `CPPLET_DBG_KEYS=1`. `where` names the
// budget, `name` the alias the chain was standing on.
void note_alias_depth_cut(const char* where, std::string_view name);

// #1066 / C-2 — ONE cycle cut for alias EXPANSION, shared by the two
// re-entrant expanders: this engine's peel (`peel_under` +
// `spell_impl`, which spells the peeled target and so can arrive back
// at the same alias through the target's own argument positions) and
// instantiate_keys.cpp's CB-212 reduce hook (whose result is spelled
// through the same hook again). Neither had a cycle cut, so a
// CIRCULAR alias — `using R = typename ct<R>::type;`, which
// substitution produces whenever a template parameter is bound to the
// name of an alias declared in that same body — recursed until the
// stack died.
//
// Hold one of these across the expansion of an alias's target; while
// it is alive, `entered()` is false for that same Declaration, so the
// inner site spells the literal alias name (a stable key) instead of
// looping. A mutual cycle (`A -> B -> A`) is cut the same way.
//
// The Declaration key is the WHOLE cut — there is deliberately no depth
// backstop, because a silent depth cut would spell a bare alias name
// into a key with no diagnostic, i.e. mint the very kind of decoy this
// family exists to remove. It is sufficient: every site that consults
// the guard refuses to expand anything when the key is null.
//   * `spell_impl`'s two peels key on `head_decl(n)` and then call
//     `peel_under` -> `peel_alias_target`, whose first act is
//     `head_decl(*cur)`; a null decl (or one whose `ast_node` is not a
//     `UsingAliasDecl` / `TypedefDecl`) returns nullptr, so a null key
//     means no peel and nothing to re-enter.
//   * `alias_reduce_hook` keys on `a.resolved_decl`. Each of its three
//     remaining legs carries its own bound:
//     `try_reduce_alias_template_id_impl` caps at depth 8,
//     `try_reduce_plain_alias_tid` goes through `peel_alias_target`'s
//     4-hop chase, and `try_reduce_decltype_arg` does not chase aliases.
//     Its fourth, `try_reduce_alias_nameref`, was the one that recursed
//     back into spelling and C-5a retired it; the same recursion now
//     runs through the engine's instance-member leg, cut by the same
//     rule as here — ONE re-entry key, no depth backstop, loud when it
//     cuts — in `MemberExpansionGuard` below.
// Chain LENGTH is therefore never what the guard measures: a 70-deep
// typedef chain and a 70-deep alias-template chain spell byte-identically
// with and without it (#1066 review, probes p5/p6). Only a true cycle
// reaches it, and a cycle always re-enters one Declaration.
//
// The state is a plain process-wide static, not `thread_local`: cpplet
// compiles on one thread, and the two askers are both inside that one
// pipeline.
class AliasExpansionGuard {
public:
    explicit AliasExpansionGuard(const ::Declaration* alias_decl);
    ~AliasExpansionGuard();
    AliasExpansionGuard(const AliasExpansionGuard&) = delete;
    AliasExpansionGuard& operator=(const AliasExpansionGuard&) = delete;
    bool entered() const { return entered_; }

private:
    const ::Declaration* decl_ = nullptr;
    bool entered_ = false;
};

// C-5a (#1193) — the SECOND and last re-entry guard in this file, for
// the one expansion `AliasExpansionGuard` above cannot key: an
// INSTANCE's member alias, `Head::member`. Held by instantiate_members.cpp's
// `try_reduce_qname_member`, which is where every route back closes —
// its own tail recursion on the substituted target, and a spelling
// that peels through the engine's leg (below) and asks again.
//
// `A<T>::x = typename B<T>::y` with `B<T>::y = typename A<T>::x` is
// ill-formed (clang: "no type named 'x' in 'A<int>'") but must
// TERMINATE, and before C-5a it did — nothing reached this expansion
// with that shape. The leg reaches it, and the expansion then
// substitutes its way around the cycle forever.
//
// The key is the IDENTITY of the `Head::member` node — the head
// template's Declaration, the SHAPE of its ARGUMENTS, the member name
// (`append_member_expansion_key`, canonical_name.cpp). Every part of
// that is load-bearing:
//   * NOT the node. Every turn of the cycle is a FRESH tree (the
//     expansion hands back a new node), so a `const Node*` key never
//     repeats. That was round 3's guard, and it is why the two probes
//     hung.
//   * NOT the member alias's Declaration either. The legitimate
//     12-deep chain `L(k) = Tr<Al<L(k-1)>>::pointer`
//     (tests/unit/tree_interp/c5a_nested_member_alias_chain) reaches
//     the very same member-alias declaration `Tr::pointer` at every
//     level, so keying on it would cut a valid program. The ARGUMENTS
//     are what tells the two apart: a cycle REPEATS one identity, a
//     chain expands twelve different ones.
//   * the HEAD by Declaration, not by text (round 5). `a::Tr<char>::
//     pointer` and `b::Tr<char>::pointer` spell ONE string when each
//     is written unqualified inside its own namespace, and a text key
//     cut that legitimate 4-hop chain 82 times
//     (run/local/1193rv-nsshadow.in). The head's Declaration is at
//     hand — the resolver pins the TemplateId's head NameRef to the
//     PRIMARY class template — and it also makes the qualified and
//     the unqualified spelling of one head key alike, which is the
//     property the cut needs. An UNPINNED head falls back to the
//     qualified text (every component the source wrote), never to the
//     bare head name; a fallback collision costs a lost reduction,
//     never a wrong type.
//   * #1213 — and when there is nothing BUT the bare head name (no
//     pin, no qualifier written), the guard REFUSES the expansion
//     rather than key on that text: `a::Tr` and `b::Tr` written
//     unqualified in their own namespaces are one string, and since
//     #1212 a collision is not a lost reduction any more, it is a
//     WRONG compile error. `cycle()` is true for a refusal too, so
//     the caller answers nullptr and the key keeps the alias
//     spelling; the refusal is loud under CPPLET_DBG_KEYS=1.
//
// NO depth backstop, deliberately — the same rule as the guard above.
// A numeric bound silently spells a bare alias name into a key (a
// decoy) the moment a legitimate chain is deeper than the number,
// which is the thing C-2/C-5 removed; termination comes from the
// program being finite. `cycle()` true means the caller must answer
// nullptr, and the key then keeps the alias-vocabulary spelling — the
// pre-C-5a answer.
class MemberExpansionGuard {
public:
    explicit MemberExpansionGuard(const Node& qname);
    ~MemberExpansionGuard();
    MemberExpansionGuard(const MemberExpansionGuard&) = delete;
    MemberExpansionGuard& operator=(const MemberExpansionGuard&) = delete;
    bool cycle() const { return cycle_; }

private:
    bool cycle_ = false;
    bool entered_ = false;
};

// #1212 — one ill-formed cyclic member alias, as the guard above saw
// it. The guard cannot report it itself: it runs inside a SPELLING,
// which has no Diagnostics sink and may not have one (a speller that
// diagnoses is a speller that changes the program it describes). So it
// records, deduplicated by the re-entry identity, and the pipeline
// drains the store into the sink at the segment gate — an error there
// rejects the TU exactly like a `validate_*` pass, before anything
// lowers or runs (#299).
struct MemberAliasCycleReport {
    std::string message;
    std::size_t line = 0;
    std::size_t column = 0;
};

// The cycles seen since the last clear, in order of first sighting.
const std::vector<MemberAliasCycleReport>& member_alias_cycles();

// Dropped by `Compiler::run_pipeline` at the start of every run, so a
// nested pipeline (`--program`'s per-TU runs) never inherits another
// TU's reports.
void clear_member_alias_cycles();

// C-5a (#1193) — the ONE piece of environment the engine needs, and
// there is exactly ONE: `Head::member` -> the member's TYPE.
//
// `peel_alias_target`'s QualifiedName leg (canonical_name.cpp) turns
// an INSTANCE's own `Cls<concrete>::member` alias into the member's
// type — the spelling three C-5 reducers
// (`reduce_sibling_alias_template_args`, `try_reduce_alias_nameref`,
// the CB-212 `alias_reduce_hook`) existed to produce and which the
// engine could not do, so retiring any of them regressed keys
// (`reverse_iterator<char*>` back to
// `reverse_iterator<allocator_traits<allocator<char>>::pointer>`;
// run/local/c5-appendix.md §1/§2/§4). With the leg,
// `try_reduce_alias_nameref`'s spelling site is retired on
// byte-identical captures; the other two mechanisms STOPPED for
// reasons no spelling leg can reach (design doc §3).
//
// The reduction itself may not live here: it substitutes the
// PRIMARY's body with the head's arguments, which is instantiation
// work (instantiate_members.cpp `try_reduce_qname_member`), and
// canonical_name.cpp must not include instantiate.h. So it arrives
// as one plain callback — the same shape, and the same reason, the
// A4 `Defaults::Strip` predicate was declared rather than included
// (that declaration went with the datum in A9).
//
// NO INSTANCE IS ASKED FOR, and that is the point. The member alias
// lives in the primary's body and the head carries the arguments, so
// substituting the one gives the other: the answer exists whether or
// not the instance has been materialised, and a key therefore cannot
// depend on WHEN it was spelled. Round 1 of C-5a had a second
// callback that looked a MATERIALISED instance up and answered from
// its grafted scope; on
// tests/unit/tree_interp/vector_of_alias_to_pointer the decoy key
// `reverse_iterator<__detail::alloc_pointer<allocator<char>>::type>`
// is spelled at depth 2 while `alloc_pointer<allocator<char>, void>`
// only reaches the registry at depth 3, so 90 of 1581 captures
// regressed; with the reduce callback in front of it, the instance
// leg then answered 0 of 61 063 leg calls over the unit corpus +
// std/{algorithm,vector,string} (round-2 review, run/local/
// 1193rv-legstats-*.txt) and was deleted. REQUESTING an instance at
// key time would be the #1040 hazard in its purest form — a speller
// that changes the program it is only supposed to describe — so the
// engine must not be able to: there is no registry-facing callback
// left to do it with.
//
// INSTALLED ONCE for the whole pipeline, not threaded through
// `Contract`, on purpose: a key spelled WITH the leg and a key
// spelled WITHOUT it must never both exist (#1040), exactly the flaw
// the per-contract CB-212 hook has. With no scope installed the leg
// is inert and every contract spells what it spelled before C-5a.
//
// The callback hands the reduced tree over (an owning `NodePtr`); the
// ENGINE keeps it alive for the spelling that asked — see
// `InstanceLookupScope` for the lifetime rule. A null answer leaves
// the peel exactly where it was.
using MemberAliasReduceFn = NodePtr (*)(void* ctx, const Node& qname);

// #1313 — the SECOND piece of environment, installed by the same
// scope and for the same reason: an alias TEMPLATE in an ARGUMENT
// (`remove_cv_t<const char>`) -> the reduced type (`char`).
//
// Before this, that reduction existed ONLY as the CB-212
// `PreSpellHook` carried on `Contract::reduce`, which the registry
// path passes and the other two contracts do not. So
// `initializer_list<remove_cv_t<const char>>` was FILED as
// `initializer_list<char>` and the scope walk / the as-registered key
// asked for the verbatim spelling and missed it — a `>>> DRIFT` on
// every alias-template argument (the three on
// tests/unit/tree_interp/lower_type_alias_occurs_check). A per-contract
// hook is exactly the #1040 hazard the C-5a leg was built to remove:
// two spellings of one type, one of them reachable and one not.
//
// Installed once for the whole pipeline like the member-alias leg
// above, and consulted at the SAME positions the CB-212 hook acts on
// (`spell_arg_via_hook` — argument positions and the peeled target
// #1241 part 1 routes through it), so no contract can spell an alias
// template two ways again. #1193 C-5b (b) RETIRED the per-contract
// fallback it replaced: `Contract::reduce` (the CB-212 `PreSpellHook`
// field, the `registry_key(hook)` / `ir_fill(hook)` /
// `spell(n, out, hook)` overloads and the `spell_arg_via_hook` leg
// that consulted it) is gone, measured on the A9 capture with
// `cb212-after-env=0` on every input — this environment callback is
// now the ONLY place an alias template in an argument reduces, for
// every contract. A speller running with no `InstanceLookupScope`
// installed does not reduce, which is what it already meant for the
// scope walk and the as-registered key.
//
// The reduction itself may not live here for the same reason as the
// member one: it substitutes an alias template's body, which is
// instantiation work (`try_reduce_alias_template_id`, instantiate_aliases.cpp).
// Ownership as for the member leg: the callback hands the tree over.
using ArgAliasReduceFn = NodePtr (*)(void* ctx, const Node& arg);

// mem2 (the memory milestone) — LIFETIME of the reduced trees. Both
// callbacks hand their result to the scope, which owns it; the engine
// borrows `const Node*` from it. The borrow is bounded, never "for the
// run" (before mem2 nothing was ever released: 2.45 M trees, 3.45 M
// nodes — 81 % of every live AST node on a src/compiler.cpp run):
//   * a tree reduced INSIDE a spelling (any `spell_impl` / argument
//     leg — the engine's entries count their depth) is released when
//     the OUTERMOST entry returns: the engine consumes it on the spot
//     (`spell_impl(*reduced, …)`) and nothing it spells may keep a
//     node pointer (a spelling is a string);
//   * a tree reduced OUTSIDE any spelling — `peel_alias_target` asked
//     directly (instantiate_*.cpp's two callers compare / deep-copy the
//     target on the spot) — lives until the next PASS boundary,
//     `release_instance_lookup_pass()`, which run_pipeline's `timed`
//     calls before every pass.
// So NO pointer obtained from this environment may be stored — on a
// Node, a Declaration, an Instance, a memo — or held across a pass;
// a caller that needs the tree longer takes a `deep_copy`.
class InstanceLookupScope {
public:
    InstanceLookupScope(MemberAliasReduceFn reduce,
                        ArgAliasReduceFn reduce_arg, void* ctx);
    ~InstanceLookupScope();
    InstanceLookupScope(const InstanceLookupScope&) = delete;
    InstanceLookupScope& operator=(const InstanceLookupScope&) = delete;

    // The trees this scope still owns (the node census reads it).
    const std::deque<NodePtr>& owned() const { return owned_; }

private:
    MemberAliasReduceFn prev_reduce_ = nullptr;
    ArgAliasReduceFn prev_reduce_arg_ = nullptr;
    void* prev_ctx_ = nullptr;
    std::deque<NodePtr>* prev_owned_ = nullptr;
    int prev_depth_ = 0;
    std::deque<NodePtr> owned_;
};

// mem2 — the PASS boundary of the rule above: releases every tree the
// installed scope still owns. Must not be called inside a spelling
// (it is a no-op there, and with no scope installed).
void release_instance_lookup_pass();

// H3 root 1 (r4) — the environment's alias-template reduction (the
// `ArgAliasReduceFn` above) asked DIRECTLY, outside any spelling, by a
// reader that compares type STRUCTURE rather than spellings
// (overload_types.cpp `same_type_by_structure`). Not a spelling leg: nothing
// is spelled, and the reduced tree is handed to the CALLER, who owns
// it (it never enters the scope's storage). Null with no scope
// installed or when the node is no alias-template-id / `decltype` /
// alias of a class-template-id the environment reduces.
NodePtr reduce_arg_in_environment(const Node& arg);

// H3 root 1 (r4) — a counter that moves at every pass boundary
// (`release_instance_lookup_pass`) and whenever an
// `InstanceLookupScope` is installed or removed: the lifetime bound of a
// reader's per-pass memo (overload_types.cpp `structural_memo`).
std::uint64_t instance_lookup_pass_generation();

// time6 — the RANKING memo. `pick_best` ranks every candidate against
// the same argument types, and `conversion_rank`'s canonical-identity
// questions (`same_canonical_type`, `provably_different_canonical_type`,
// `structural_equality_is_type_identity`) spell the SAME nodes once per
// candidate — 65 % of the top-level `spell(n, out)` calls and 76 % of
// the alias-template argument reductions on a src/compiler.cpp run
// repeat a node already spelled inside the same ranking. Within one
// `pick_best` nothing can change a spelling's inputs (the caller
// materialises a template win AFTER the pick; the arg-type cache of
// #638 rests on the same fact), so while a scope is alive the engine
// remembers, per node SERIAL (never an address — a freed node's
// address is reused, its serial never is):
//   * the answer of `spell(n, out)` (registry key, `Pos::Arg`) asked
//     outside any spelling, and
//   * the environment's alias-template reduction of an argument
//     (`spell_arg_via_hook`), the tree owned by the memo until the
//     scope closes (mem2: nothing it lends outlives the scope).
// Both are consulted only when NO reduction and no alias / member
// expansion is in progress (their answers depend on those guards),
// and an answer is stored only when computing it raised no side
// effect (`note_spell_event`: a depth cut, a member-alias cycle or
// refusal, an unstamped reference — each of which prints or records
// something a skipped recomputation would not). Nested scopes share
// the outermost one. CPPLET_SPELL_MEMO_VERIFY=1 recomputes every hit
// and aborts on a disagreement.
class SpellMemoScope {
public:
    SpellMemoScope();
    ~SpellMemoScope();
    SpellMemoScope(const SpellMemoScope&) = delete;
    SpellMemoScope& operator=(const SpellMemoScope&) = delete;

private:
    bool owner_ = false;
};

// time6 — a spelling or reduction did something observable besides
// producing its answer (see `SpellMemoScope`): its answer is not
// memoised.
void note_spell_event();

// time7 — the count of `note_spell_event` calls so far, and whether no
// reduction / alias / member expansion is running: what a memo of an
// answer computed THROUGH the speller (the operand-type memo,
// deduce.h `OperandTypeMemoScope`) needs to know to store / consult.
std::uint64_t spell_event_count();
bool spell_state_quiescent();

// H3 root 1 — a number naming the OUTERMOST live `SpellMemoScope` (one
// ranking), 0 when none is alive; never reused. What a reader's
// per-ranking memo keyed by node SERIAL (overload_types.cpp's structural
// identity) checks to know the time6 invariant — nothing changes a
// node's content within one ranking — still covers its entries.
std::uint64_t spell_memo_scope_id();

// time6 — RAII: a reduction (the alias-template hook, the member-alias
// reduction) is running; the memo stays out of its way.
class ReductionInProgress {
public:
    ReductionInProgress();
    ~ReductionInProgress();
    ReductionInProgress(const ReductionInProgress&) = delete;
    ReductionInProgress& operator=(const ReductionInProgress&) = delete;
};

// #657 — enclosing-CLASS qualification for a nested type. When `d`
// is declared directly inside a class (or a chain of classes),
// appends `Outer::[Inner::…]` — outermost first — and returns true.
// Namespaces are NOT part of this prefix (the #357 namespace
// decoration is a separate, deliberate mechanism). Shared by the
// engine's NameRef leg, which since A3 is the ONLY implementation —
// A2 wired the scope walk onto it and A3 the as-registered keys — so
// all three contracts spell a nested class identically:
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
// All THREE contracts pass it on the same rule (round 2 of #989),
// and since A3 through the same code: `registry_key`,
// `scope_walk_path` and `as_registered`. They still differ on
// ALIASES — the #405 / cb105 contract, where a scope-walk key keeps a
// class-scope alias's bare name, and where an as-registered key takes
// no prefix on an alias at all (`prefix_real_class_only`, #946) —
// but they may not differ here: the
// walk has to spell the same string the registry filed, and with
// only the engine qualifying, `namespace drv { std::vector<Tok> }`
// lost `allocator_traits<...>::construct` to the mismatch. See the
// comment on the namespace walk in canonical_name.cpp for the `std`
// exclusion (a scope limit, with the measured cost of lifting it).
bool spell_owner_class_prefix(const ::Declaration& d, std::string& out,
                              bool with_namespace = false);

// The name of a function definition as its tree has it, `f<char>` in an instance.
const Node* name_slot_of_definition(const Node& fn);

// #1347 — the enclosing-NAMESPACE prefix of the key's OWN HEAD.
//
// #989 qualified a class-template ARGUMENT by its declaring
// namespace and #1346 the head of a TemplateId that IS an argument;
// the key's own head (`Pos::Head`) kept the primary's LEAF name, so
// `namespace a { template <class T> struct Tr; }` and a `b` twin
// filed ONE `Tr<char>` — one body, one set of statics, and under
// `--program` two TUs' anonymous-namespace `Tok` collapsed the same
// way (the `$tuN::` marker reached arguments but not the head).
//
// The prefix comes out of the SAME helper the argument rule uses, so
// the unnamed / inline-namespace skip
// and the `$tuN::` TU marker (#1026) are identical for a head and for
// an argument by construction. Deliberately narrow in one axis: only
// a class / enum declared DIRECTLY at namespace scope takes it. A
// class-NESTED template's key gets its owner chain from
// instantiate_materialize.cpp's own walk (materialize_one, #1175), which
// deliberately differs from `spell_owner_class_prefix` on an
// instance / template-primary owner; qualifying such a head here
// would spell a string the registry never filed.
//
// Writes nothing and returns false when the declaration is not a
// namespace-scope class / enum, when it is an INSTANCE
// (`Thing<int>`, whose name already carries its args), or when the
// prefix would be empty (global scope, and the real `::std`).
bool spell_head_ns_prefix(const ::Declaration& d, std::string& out);

// Registry owner prefix for a member template. Unlike type-argument
// qualification this includes materialized enclosing class instances.
// Shared by the registry writer and readers of filed member instances.
void spell_member_template_owner_prefix(const ::Declaration* primary,
                                        const ::Declaration* outer_instance,
                                        std::string& out);

// Node-level wrapper: the TemplateId HEAD node (a NameRef, or a
// QualifiedName whose leaf or whose own node carries the pin).
// `Lowerer::canonicalize_template_id` — the one hand-rolled head
// frame left outside the engine — asks through this.
bool spell_head_ns_prefix(const Node& head, std::string& out);

// ---------------------------------------------------------------
// #1049 A5 — the ONE "bare head + `<` + args + `>`" frame.
//
// Five call sites hand-rolled this frame before A5 (lookup.cpp's
// alias-target instance probe and its defaults-completed retry,
// resolver.cpp's qualified-TemplateId path entry, overload_types.cpp's
// `callee_path` qualified-head leg and its CB-135/CB-140
// strip-filled outer key). They agreed on the SHAPE — spell the
// bare head leaf, `<`, args joined by `", "`, `>`, bail on the
// first arg that will not spell — and disagreed only on WHICH
// speller runs on the head and on each arg. One of those
// disagreements was an accident: `overload_types.cpp`'s qualified-head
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
using SpellRef = bool (*)(const Node& n, std::string& out,
                          const target::TargetInfo& ti);

// A head speller that appends the node's own text verbatim — what
// `resolver.cpp` and `overload_types.cpp`'s qualified-head legs do (they
// have already required the leaf to be a NameRef and deliberately
// do NOT re-spell it, so no alias peel or #657 prefix applies).
bool spell_head_verbatim(const Node& n, std::string& out,
                         const target::TargetInfo& ti);

// The bare head leaf of a TemplateId head: the last component when
// the head is a QualifiedName, the head itself otherwise. The
// registry buckets instances under the leaf name.
const Node& template_id_head_leaf(const Node& head);

// The frame itself. `args` may contain nulls; a null (or an arg the
// speller rejects) fails the frame AFTER the separator for that
// position has been appended, which is what every hand-rolled copy
// did. On failure `out` keeps the partial text — every call site
// either discards it or compares it, never probes with it (see the
// A7 note on overload_calls.cpp's discarded bools).
// Spell a foldable integral NTTP by value, including its deduced type
// for a placeholder parameter. This also folds defaults which have not
// visited the ordinary folding pass. False requests structural spelling.
//
// #3143 r2 — `type_binding`: for a parameter whose TYPE is an earlier
// type parameter of the same list (`template<class T, T V>`, the
// `std::integral_constant` shape), the argument bound to that type
// parameter (`nttp_param_type_index` finds its position). When it names
// an ENUMERATION the parameter is one of that enumeration type, so its
// argument is spelled by value as for `template<E V>`: `ns::E::c`,
// `ns::E(2)`, `(ns::E)2` and `static_cast<ns::E>(2)` are one key.
bool spell_nttp_argument(const Node& arg, const Node& param,
                                     std::string& out,
                                     const target::TargetInfo& ti,
                                     const Node* type_binding = nullptr);
// #3143 r2 — the position, in `params`, of the type parameter a
// non-type parameter's type names (`T` of `T V`); SIZE_MAX for any
// other parameter.
std::size_t nttp_param_type_index(const Node* param, const Node* params);
// The parameter that the argument `i` of `head<args>` is for, with the argument
// its type is bound to; null when `head` is not known as a template.
struct ArgumentParameter {
    const Node* param = nullptr;
    const Node* type_binding = nullptr;
};
ArgumentParameter parameter_of_argument(const Node& head, const Node& args, std::size_t i);

// Whether two constant pointers or pointers to members are equal ([expr.eq]/3,
// /4), and whether one is no null pointer. Read off the expressions: null, a
// function, the address of an object, an array, a constexpr pointer that holds
// one of them. Nothing where these do not decide it.
std::optional<bool> equal_pointer_constants(const Node& l, const Node& r, const target::TargetInfo& ti);
std::optional<bool> pointer_constant_is_set(const Node& e, const target::TargetInfo& ti);

// Whether `x` and `y` are one argument of `param` ([temp.type]/1.3), `3u` and
// `3` of `short N`: each is converted to the parameter's type
// ([temp.arg.nontype]/1), and a placeholder keeps the argument's own. For a
// `T N` the caller has compared the arguments of `T` (`type_binding`: one of
// them). False = not proven.
bool same_nttp_argument(const Node& x, const Node& y, const Node& param,
                        const target::TargetInfo& ti,
                        const Node* type_binding = nullptr);
// #3143 r2 — THE rule for such a parameter, shared by the speller and
// the specialisation matcher (specialize.cpp `match_once`): a `T V`
// whose `T` is bound to an enumeration is a parameter of that
// enumeration type, so its argument is converted to it
// ([temp.arg.nontype]/2) and its VALUE identifies it ([temp.type]/1.3),
// as for `template<E V>`; so is a `T V` whose `T` is an integral type
// (`IC<int, true>` is `IC<int, 1>`). Any other identity, or binding, is
// returned unchanged.
//
// r3 — "is an enumeration" is decided on the binding REDUCED the way the
// key spells it (`enumeration_of_binding`): through cv, every pinned
// alias (namespace, member, typedef, alias of an alias, the member
// alias of a dependent type in an instance) and the environment's
// alias-template reduction.
semantics::NttpIdentity nttp_identity_bound(semantics::NttpIdentity identity,
                                            const Node* type_binding,
                                            const target::TargetInfo& ti);
// #3143 r3 — the enumeration (its Type Declaration) a type node names,
// reduced as above; null when it does not provably name one.
const ::Declaration* enumeration_of_binding(const Node* type,
                                            const target::TargetInfo& ti);
// The integral type it names, reduced the same way.
std::optional<target::IntKind> integral_type_of_binding(const Node* type,
                                                        const target::TargetInfo& ti);
// The type to ask those two about: what the parameter's type is bound to, or
// that type as written when it is no earlier parameter (`decltype(sizeof 0)`).
const Node* nttp_type_binding(const Node& param, const Node* binding);
// #3143 r3 — a non-type argument's value as the key reads it: the
// folder's (`semantics::nttp_value`), or, for `P::c` whose prefix only
// the reduction above shows to be an enumeration (`AT<int>::c`,
// `W<int>::type::c`, `D::c` with `using D = decltype(E::a)`), the value
// of that enumeration's enumerator `c`. The specialisation matcher
// reads the same answer.
std::optional<std::int64_t> enumeration_nttp_value(const Node& arg,
                                                   const target::TargetInfo& ti);
// #3143 r3 — the one fix-up after a STRUCTURAL fallback spelled a
// non-type argument into `out` from `pre`: when the parameter has an
// enumeration type (`T V` with `T` bound to one — `type_binding` — or
// `template<E V>` through any alias of `E`) and the fallback spelled
// `<that enumeration>::<enumerator>` — the argument's prefix reduced by
// the key's own reduction (`D::c`, `using D = decltype(E::a)`, whose
// `D` no pin reaches) — it is respelled as the enumerator's value, the
// spelling every other form of the same argument gets. Every caller of
// `spell_nttp_argument` (and the engine) runs it after its fallback.
bool respell_enumerator_by_value(std::string& out, std::size_t pre,
                                 const Node* param, const Node* type_binding,
                                 const target::TargetInfo& ti);

bool spell_template_id(const Node& head_leaf,
                       const std::vector<const Node*>& args,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out, const target::TargetInfo& ti);

// Convenience overload taking the TemplateId's TemplateArgList node
// (null = no args).
bool spell_template_id(const Node& head_leaf, const Node* arg_list,
                       SpellRef spell_head, SpellRef spell_arg,
                       std::string& out, const target::TargetInfo& ti);

// The name of an operator function: `operator+`, `operator const char*`, `operator""_kg`.
std::string operator_function_name(const Node& name);

}  // namespace canonical
