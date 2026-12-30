#pragma once

#include "parser/ast.h"
#include "semantics/substitute.h"

#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

class InstanceRegistry;
class SymbolTable;
struct Declaration;
struct Scope;
struct SpecMatch;

struct EnclosingInstance;   // specialize.h

namespace semantics {

// Kind, text, value and pin of every node of `n`: equal for equal trees.
void append_structural_key(const Node& n, std::string& out);

// Inline-expand every reference to a variable template into the
// template's substituted initializer. Variable templates parse as
// `TemplateDecl(params, [DeclModifierList(] VarDecl(Type, Name, Init) [)])`;
// references appear as `TemplateId(name-head, TemplateArgList)`. For each
// reference we substitute the template parameters with the supplied
// arguments inside the var-template's initializer and replace the
// TemplateId in its parent slot with the result. The replacement is
// then walked recursively so chains like
// `derived_from<…>` → `is_base_of_v<…>` → `is_base_of<…>::value` all
// collapse before downstream passes (class-template instantiation,
// constant folding, …) see the expression.
//
// Idempotent: a TemplateId that no longer resolves to a known
// var-template is left alone. Run AFTER scope/name resolution so the
// var-template's body can carry its own resolved references, and
// BEFORE `instantiate_all` so class-template references created by
// the substitution (`is_class<const B>` etc.) are picked up by the
// instance materialisation pass.
//
// `st`: optional SymbolTable. When provided, the value-alias fold
// (`Cls<args>::value` / `Cls<args>()` shapes) consults
// `select_specialization` before pulling the body — so partial /
// explicit specs (`is_const<const T>`, `extent<T[N]>`,
// `tuple_size<Wrap>`, …) win over the primary's default. Null `st`
// keeps the legacy primary-only path for dump pipelines that don't
// construct a SymbolTable.
//
// True when a specialization was not chosen because its constraint has no
// verdict yet: a class it asked for (`request_class_instance`) is not made.
bool fold_variable_templates(Node& root, SymbolTable* st = nullptr);
// How often a specialization was not chosen for that reason so far.
long variable_picks_without_a_verdict();
// How often the type of a `decltype` in an argument was not known yet.
long arguments_without_a_type();
void note_argument_without_a_type();
// Does the value of `n` depend on what an unevaluated operand names (`noexcept(e)`, `requires { e; }`)?
// In a template that is for each instance to say, whatever the names in it are.
bool holds_an_operand(const Node& n);
// Does `n` name `decltype(v)` of a variable whose class template arguments are still to be deduced?
bool mentions_pending_ctad_decltype(const Node& n);

// While the instance of a template has no closure classes of its own yet
// (`synthesize_pack_capture_closures`), a `decltype` that names one has no answer: that is the
// closure of the pattern.
struct ClosuresAreOfThePattern {
    ClosuresAreOfThePattern();
    ~ClosuresAreOfThePattern();
    ClosuresAreOfThePattern(const ClosuresAreOfThePattern&) = delete;
    ClosuresAreOfThePattern& operator=(const ClosuresAreOfThePattern&) = delete;

private:
    bool outer_;
};

// Same rewrite, but with the target declarations taken from
// `decl_sources` instead of from `subtree` itself.
//
// The entry point above collects its var-template / value-alias maps
// by walking the very tree it rewrites, which only works when that
// tree is the translation unit. Constraint evaluation hands it a
// synthetic one-expression wrapper (a substituted requires-clause
// atom) that contains no declaration at all, so the maps came out
// empty and the pass was a no-op (#371). Pass the atom's own
// `TemplateDecl`s here instead.
//
// `decl_sources` must hold the LIVE TU nodes: the fold feeds them to
// `SymbolTable::primary_for_template_decl` to reach the primary
// Declaration and pick explicit / partial specialisations. A copy
// would miss that registry and always fold through the primary.
void fold_variable_templates_in(Node& subtree,
                                 const std::vector<const Node*>& decl_sources,
                                 SymbolTable* st = nullptr);

// `tree`, the initializer `init` of a static member of the class template `cd` with the arguments of
// `head`, `C<2>`, filled in: `f() + m` read outside of the class is `C<2>::f() + C<2>::m`.
NodePtr with_own_members_named(NodePtr tree, const Node& cd, const Node* init, const Node& head,
                               const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                               const target::TargetInfo& ti);

// Has the constant that `name` names a value in an instance only ([temp.dep.constexpr]/2):
// `constexpr int n = sizeof(T);`?
bool constant_of_dependent_value(const Node& name);

// `U::k`, `U*`, `W<U>` in `template <class T> struct U`: the injected-class-name is that of an
// instance, which has `U<int>` for it ([temp.local]/1). Asks for the node around the name.
bool names_class_pattern(const Node& n);
// The same of an argument list: `f<U>()` with a type parameter of `f`, where `scope` is in the class `U`. In a class
// derived from `U<int>` the name is that of the base. So is an alias of the template, `index` with `using index = T;`,
// which a lambda in the template has for its parameter.
bool type_argument_is_class_pattern(const Node& template_decl,
                                    const std::unordered_map<std::string_view, const Node*>& arguments, const Scope* scope);
// Is there a class in `n` that only an instance names: `S<U::k + 1>`?
bool holds_class_pattern(const Node& n);

// The ids left in the tree and in the instances whose argument is the type of an expression:
// `same<decltype(f(a)), int>` has a value only when overload resolution has chosen `f`.
// true = some name an object, now in `root` with an initializer that no pass has seen.
// `array<int, f(4)>`: has `type` a non-type argument whose value only the backend can tell? Until it
// has, nobody knows whether two such types are one.
bool type_waits_for_a_value(const Node& type, const target::TargetInfo& ti);
// `cond<(f(4) > 3), int, char>::type`: does a template argument in `t` call a function?
bool calls_in_a_template_argument(const Node& t, bool in_argument = false);

bool fold_variable_ids_over_calls(Node& root, InstanceRegistry& registry, SymbolTable& st);

// The template `C<int>::vt<2>` names once `C<int>` is a class, and `A::vt<2>`
// where `A` has taken the place of a template parameter: that class's own `vt`
// or a base's. Null when the head is pinned (the pin answers) or the class is
// not known.
const Declaration* template_of_named_class(const Node& tid, SymbolTable& st);

// #2171 — the ONE evaluate-first pick (#2058) for a pick made OUTSIDE
// this pass: `select_specialization` at key / lowering time, where an
// alias template's body was substituted (`typename K<narrow<long, int>
// ::value>::t`) and no fold pass ever reaches the argument. When an
// argument in a non-type slot is concrete but not a value
// (`nttp_arg_wants_evaluation`, instantiate.h), the request goes through
// the very pick this pass makes (`pick_specialization_for_fold`) with
// the maps collected from the live TU root: a COPY of the arguments is
// evaluated INSIDE the pick-argument context — an unpinned head whose
// bare name names several templates is not read and makes the answer
// the pre-#2058 one (`Settled::Untrusted`), the #480 depth bound and
// the per-slot retry cap cut it the same way (`Settled::Cut`), a cycle
// keeps the primary. True with `out` filled only when that pick
// answers a SPECIALISATION; false = the answer the arguments as written
// gave (one-sided). Off inside this pass (it evaluates its own picks)
// and inside an evaluation; memoised per TU.
// #2172 — `undecided` (optional) is set when the answer is false and
// it is NOT a decided primary: an argument in a non-type slot wanted
// evaluation and the evaluation did not turn every such argument into
// a value (it stayed a member read / a call, a head was untrusted, a
// pick inside was cut, or the pick is off / has no TU root yet). False
// with `undecided` clear = the evaluated values matched no
// specialisation (the primary, proven) or nothing wanted evaluation.
// `enclosing`: as `select_specialization`'s.
bool pick_specialization_evaluating_args(
    SymbolTable& st, const Declaration& primary,
    const std::vector<const Node*>& requested, SpecMatch& out,
    bool* undecided = nullptr, const EnclosingInstance* enclosing = nullptr);
// #2171 (N1) — the same evaluation BEFORE a key is spelled: every
// class template-id in `n` (an alias template's substituted body at
// key / request time, `K<narrow<long, int>::value>`) whose argument in
// a non-type slot is concrete but not a value gets that argument's
// VALUE, when the evaluation above produces a literal under the same
// trust / cut rules — so the key is `K<0>`, the class the pick chose,
// not a decoy `K<narrow<long int, int>::value>` with its own statics.
// One-sided: an argument with no trusted literal stays as written.
// True when something was replaced. Off where the pick is off.
bool evaluate_nttp_args_for_key_in(Node& n, SymbolTable& st);
// `ratio<12>` for `half<ratio<24>>::type`, the member alias `ratio<A::num / g>`: the type that the
// argument `arg` names, where its own arguments are to be computed and have their values now.
NodePtr member_type_with_values(const Node& arg, SymbolTable& st);
// The bounds of the array types in `n`, constant expressions that name no parameter,
// as their values: `char[V<int>::k]` is `char[4]`. False when one stays as written.
bool evaluate_array_bounds_in(Node& n, SymbolTable& st);
void reset_evaluate_first_pick_memo();

// #2791 — a specialisation of a variable template that is neither
// `constexpr` nor `const` names an OBJECT ([temp.pre]/1): the fold
// above declares one namespace-scope variable per specialisation
// (`vt<int>`, next to the primary) and rewrites each concrete use to a
// name of it, instead of to the initialiser. A DEPENDENT use is left as
// written; `materialize_var_template_objects_in` rewrites it in each
// freshly substituted instance body (`tu_root`: the live TU, for the
// maps). The definitions wait in
// `SymbolTable::pending_var_template_objects`;
// `drain_var_template_objects` inserts them into `root` after their
// primaries — called by the fold itself and once more before lowering,
// for the objects instance bodies declared later.
// #2808 — a `constexpr` / `const` one with specialisations is likewise left
// by the pattern's fold and read here, now that its arguments pick one.
// `member_specializations`: the TU explicitly specialises a member
// variable template of an instance (`R<int>::vt<long>`, #3337), so a use
// may name one without its own template being specialised.
void materialize_var_template_objects_in(Node& body, SymbolTable& st,
                                         const Node* tu_root,
                                         bool member_specializations = false);
void drain_var_template_objects(Node& root, SymbolTable& st);

// `A::P::n` for `using A = R<int>;`, pinned to the member of the class
// template: `R<int>` may have one of its own, `template <> const int
// R<int>::P::n = 9;` ([temp.expl.spec]/1).
struct MemberConstant {
    // The VarDecl of that specialisation; null: the template's member.
    const Node* specialization = nullptr;
    // Which one is not known, or its initialiser is elsewhere.
    bool unknown = false;
};
MemberConstant member_constant_of_instance(const Node& expr,
                                           const Declaration& member,
                                           const target::TargetInfo& ti);

// Binds the static constants and the enumerators that `n` reads from classes outside any
// template, own or inherited (`(int)N::B::value`, which was `(int)T::value` before a
// substitution). Did it bind one?
bool bind_constants_of_plain_classes(Node& n, SymbolTable& st);

// #3296 — the folds above take their declarations from the TU root, and
// collecting them walks the whole program. While a window is open the
// collection of the root (`InstanceRegistry::root_ast`) is kept and
// shared by every fold; outside one, each fold collects afresh.
//
// A window is opened by the pass that owns the root for its duration,
// after an audit of what that pass writes into the root:
// `instantiate_all`, `resolve_overloads` and `lower_to_ir`. The kept maps go
//   - when the outermost window opens and when it closes, so nothing is
//     carried from one pass to the next;
//   - when a node they name is destroyed, assigned over, moved from or
//     reported as edited (`NodeLiveTicket`);
//   - at `bump_named_node_epoch`, which a pass calls when it adds a
//     declaration to the root or takes a part of the root out of it.
// `CPPLET_DBG_FOLD_MAPS=1` collects afresh on every use as well and
// aborts, naming the member, when the kept maps differ;
// `CPPLET_DBG_FOLD_MAPS=stats` also prints one line per window.
void open_fold_map_window(SymbolTable& st);
// What another cache of the root's declarations is valid for: the open window
// and the epoch of the nodes it named (`NodeLiveTicket::name_in_cache`). No
// window (`window` = 0): nothing is kept.
struct DeclarationsState {
    std::uint64_t window = 0;
    std::uint64_t epoch = 0;
    bool operator==(const DeclarationsState& o) const { return window == o.window && epoch == o.epoch; }
};
DeclarationsState declarations_state(SymbolTable& st);
// CPPLET_DBG_FOLD_MAPS: check every kept cache on every use.
bool fold_maps_checked();
void close_fold_map_window(SymbolTable& st, const char* pass);
class FoldMapWindow {
public:
    FoldMapWindow(SymbolTable& st, const char* pass) : st_(st), pass_(pass) {
        open_fold_map_window(st);
    }
    ~FoldMapWindow() { close_fold_map_window(st_, pass_); }
    FoldMapWindow(const FoldMapWindow&) = delete;
    FoldMapWindow& operator=(const FoldMapWindow&) = delete;

private:
    SymbolTable& st_;
    const char* pass_;
};

}  // namespace semantics
