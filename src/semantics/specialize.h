#pragma once

#include "semantics/substitute.h"

#include <memory>
#include <string_view>
#include <unordered_set>
#include <vector>

class SymbolTable;
struct Declaration;
struct Node;

// c6f4b3 (R4c, #1619) — the ONE hop backstop for a chain of alias /
// member-alias / alias-template reductions of a single type argument
// (rationale and the measured depth at its use in specialize.cpp's
// `reduce_arg_once`). A backstop, not a policy: the alias graph is
// acyclic and a legitimate chain ends by itself; every loop that walks
// such a chain uses this constant rather than a private budget.
inline constexpr int kArgReductionBackstop = 16;

// #1618 — [temp.arg]/9 on a COPY: every TemplateId in `arg` written
// shorter than its class template's parameter list gets its defaulted
// tail (the partial-spec matcher's own completion leg,
// `fill_defaulted_args`). Null when nothing was completed. The
// object-call request door spells its deduced bindings through it so
// `vector<int>` written in an alias argument and the resolver's
// default-filled `vector<int, allocator<int>>` are ONE instance key.
NodePtr complete_defaulted_template_args(const Node& arg, const target::TargetInfo& ti);
// #2128 — the same completion for a deduction PATTERN: `opaque` names
// the parameters being deduced (a default that merely spells one of
// them is left uncompleted — `fill_defaulted_args`'s partial-spec rule).
NodePtr complete_defaulted_template_args(
    const Node& pattern, const std::unordered_set<std::string_view>* opaque, const target::TargetInfo& ti);

// c6-r2 (#1657) — the primary class template a TemplateId HEAD names
// (through an explicit / partial specialisation to its primary), or
// null when the head is unpinned or not a class template. The ONE
// reader `fill_defaulted_args` completes a list from; the
// template-template-parameter arm of `deduce_pattern` reads the same
// primary's parameter list for its [temp.arg.template]/3 fit check.
const Declaration* class_template_primary(const Node& head);

// Result of specialisation selection. `spec` is the picked
// Declaration (explicit or partial spec). For explicit specs,
// `spec_mapping` is empty — the spec body is already concrete.
// For partial specs, `spec_mapping` holds the bindings the matcher
// deduced from the spec's pattern, to be applied to the spec body
// during materialisation. `mapping_storage` keeps the deep-copied
// subtrees referenced by the mapping alive.
struct SpecMatch {
    Declaration* spec = nullptr;
    SubstitutionMap spec_mapping;
    // Bindings for the spec's own pack template parameter, if any.
    // Used when the spec's `specialization_args` contains a
    // `PackExpansion` and matching collected middle args into the
    // pack. `substitute` consumes this side-table during
    // materialisation.
    SubstitutionPackMap spec_pack_mapping;
    std::vector<NodePtr> mapping_storage;
    // Two or more partial specialisations matched and none is more
    // specialised than all the others ([temp.spec.partial.match]/1.3:
    // the use is ambiguous, ill-formed). `spec` stays null and every
    // caller still uses the PRIMARY, silently (materialize_one prints a
    // CPPLET_DBG_CHAIN line); the diagnostic is #1598, which needs the
    // [temp.inst] consumer points and the alias-spelled ordering misses
    // closed first — until then "none dominates" is not proof.
    bool ambiguous = false;
    // #2172 — no specialisation matched, but ONLY because an argument
    // in a non-type position is not a value yet and the evaluate-first
    // pick (#2058 / #2171) could not make it one (`sm<T>::value` read
    // through an `integral_constant`-style base, an `enum { value }`
    // trait, a constexpr call, a cut / untrusted evaluation, or the
    // pick being off). `spec` is null as for "the primary", but the
    // primary is NOT proven: a value pattern (`cond<false, T, F>`)
    // cannot match an unevaluated argument. A reader that must not
    // guess (the alias walker `try_reduce_qname_member`) treats it as
    // "no answer"; every other caller keeps the primary, as before.
    bool undecided = false;
    // #3002 #2918 — a candidate was KEPT only because its associated
    // constraints read UNDECIDED (the one-sided policy of
    // `matched_spec_is_viable`), so the pick rests on a guess. Mostly
    // the guess is EARLY, not final: a `sizeof` / trait atom over a
    // class whose instance — or whose template-id subobject's instance
    // — does not exist yet (`requires (sizeof(T) > 4)` for `Box<int>`,
    // `__is_constructible(T, const T&)` for a class with a `UP<int>`
    // member). A reader that can ask again later declines the pick
    // (the variable-template fold) or waits for the queue to make the
    // classes (the instantiator's request loop); every other caller
    // keeps the pick, as before.
    bool constraint_undecided = false;
};

// Argument `index` of `template_decl` binds a non-type parameter. A match
// reads its value alone: a `decltype` inside such an argument (the operand
// of a requires-expression) decides nothing by its type.
bool binds_non_type_parameter(const Node* template_decl, std::size_t index);

// Specialisation selection — given a primary template Declaration
// and the args the user wrote (or the synthesised canonical args
// after deduction), find the best matching specialisation if any.
//
// Match rules per spec:
//   - Explicit spec (zero template params): each spec arg must be
//     type-equal to the requested arg via `types_equal`.
//   - Partial spec (≥1 template params): each spec-arg pattern is
//     run through `deduce_pattern`/pack-aware split against the
//     requested args. The spec pattern may contain a
//     `PackExpansion` at any position; head args bind to spec's
//     fixed-head positions, tail args bind to fixed-tail, and the
//     middle args bind into the spec's pack mapping.
//
// When multiple specs match, the unique most-specialised wins via
// `patterns_more_specialized`. If no unique winner → empty result.
SpecMatch select_specialization(SymbolTable& st,
                                 const Declaration& primary,
                                 const std::vector<const Node*>& requested_args);

// #2171 — EVALUATE FIRST, the #2058 rule at every pick. When no
// specialisation matched the arguments as written and an argument in a
// non-type position is not yet a value (`narrow<long, int>::value`,
// substituted out of an alias template at key / lowering time, where
// no fold pass reaches it), `select_specialization` hands the request
// to THE evaluate-first pick of `fold_variable_templates`
// (`pick_specialization_evaluating_args`, fold_variable_templates.h —
// the very `pick_specialization_for_fold` that pass makes, with its
// trust / cut / cycle rules), and returns the specialisation it chose.
// One-sided: no specialisation there keeps the answer the arguments as
// written gave. OFF while it is suppressed: inside
// `fold_variable_templates` (which makes that pick itself) and inside
// an evaluation (an evaluation never starts another one).
namespace semantics {
bool nttp_arg_evaluation_suppressed();
void suppress_nttp_arg_evaluation(bool on);
// Defined here, not in specialize.cpp: a guard's constructor every TU
// can see (a single-TU `--dump-tree-ir` of a user TU has no body for an
// out-of-line one).
struct NttpArgEvaluationGuard {
    NttpArgEvaluationGuard() { suppress_nttp_arg_evaluation(true); }
    ~NttpArgEvaluationGuard() { suppress_nttp_arg_evaluation(false); }
    NttpArgEvaluationGuard(const NttpArgEvaluationGuard&) = delete;
    NttpArgEvaluationGuard& operator=(const NttpArgEvaluationGuard&) = delete;
};
// gc — the OTHER reason for the pick to be off: an evaluation is in
// progress (`pick_specialization_evaluating_args`,
// `evaluate_nttp_args_for_key_in`), and an evaluation never starts
// another one. Unlike the pass guard above, a foreign question asked
// inside an evaluation does NOT lift this one.
void suppress_nttp_arg_reentry(bool on);
struct NttpArgEvaluationReentryGuard {
    NttpArgEvaluationReentryGuard() { suppress_nttp_arg_reentry(true); }
    ~NttpArgEvaluationReentryGuard() { suppress_nttp_arg_reentry(false); }
    NttpArgEvaluationReentryGuard(const NttpArgEvaluationReentryGuard&) = delete;
    NttpArgEvaluationReentryGuard& operator=(const NttpArgEvaluationReentryGuard&) = delete;
};
// gc — a question FOREIGN to the fold pass in progress: the type of an
// unevaluated operand (deduce.cpp `UnevaluatedOperandScope`, which
// `infer_decltype_type` opens). The pass guard keeps the evaluate-first
// pick off because the pass makes ITS OWN picks with its own maps; the
// overload ranking that types `decltype(o.f(x))` reaches
// `select_specialization` through the alias reducer instead
// (`conversion_rank` -> `try_reduce_alias_template_id_decided`), which
// no pick of the pass answers, so with the pick off every value-
// dependent alias parameter (`cond_t<narrows<T>::value, nofun, T>`)
// read as UNDECIDED and the call was typed by a guess. While one of
// these is alive the pass guard is set aside (restored on exit); an
// evaluation's re-entry guard is not.
struct NttpArgEvaluationForeignQuestion {
    NttpArgEvaluationForeignQuestion();
    ~NttpArgEvaluationForeignQuestion();
    NttpArgEvaluationForeignQuestion(const NttpArgEvaluationForeignQuestion&) = delete;
    NttpArgEvaluationForeignQuestion& operator=(const NttpArgEvaluationForeignQuestion&) = delete;
private:
    int saved_pass_;
};
}  // namespace semantics

// w31 — [temp.spec.partial.general]/7 + [temp.expl.spec]: the class a
// TemplateId `Tmpl<args>` names is the explicit / partial specialisation
// whose pattern matches `args` when one does, and then the PRIMARY's
// members are not its members. Returns that specialisation (or null when
// the primary is the pattern). The requested list is filled with the
// primary's trailing defaults first — what `build_mapping` does at
// instantiation time — so the pick matches the instantiator's. The ONE
// reader of "which pattern does this TemplateId name" outside the
// instantiator: the object-call collector and `try_member_operator`
// (overload.cpp), and since w110 (#2122) the scope builder's
// using-declaration whose qualifier is such a TemplateId.
//
// #2736 — `select_specialization_for_template_id` is the same pick with
// its whole SpecMatch: for a partial specialisation, the bindings of
// the spec's OWN parameters deduced from its pattern
// ([temp.spec.partial.match]/2). A member of `P<T*>` read through a
// `P<int*>` receiver substitutes `T = int` from these, never the
// receiver's argument list positionally (`substitute_member_ret`).
SpecMatch select_specialization_for_template_id(SymbolTable& st,
                                                const Declaration& cls,
                                                const Node& tid);
const Declaration* specialization_for_template_id(SymbolTable& st,
                                                  const Declaration& cls,
                                                  const Node& tid);
