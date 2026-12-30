#pragma once

// What the files of type inference and template argument deduction (deduce.cpp and deduce_*.cpp)
// share: types, constants, the state of a query, and the prototypes of the functions that more
// than one of them calls. The interface is deduce.h; nothing else includes this file. What only
// one file uses is in the unnamed namespace of that file.

#include "parser/ast.h"
#include "semantics/adl.h"
#include "semantics/aggregate.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/builtin_kinds.h"
#include "semantics/builtin_operand_conversion.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/default_args.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/key_id.h"
#include "semantics/lookup.h"
#include "semantics/lower_coroutines.h"
#include "semantics/lower_lambdas.h"
#include "semantics/operand_validity.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace overload_internal {
void name_decltypes(NodePtr& n, SymbolTable& st, const Scope* scope);   // see overload_internal.h
}

namespace deduce_internal {}
using namespace deduce_internal;

namespace deduce_internal {

bool deducible_parameter_name(const Node& n,
        const std::unordered_set<std::string_view>& names);
extern thread_local const Node* t_member_call_args;

void read_to_class(NodePtr& type, SymbolTable& st, const InstanceRegistry* registry);

// Defined beside `infer_operand_type`.
NodePtr answer_operand_decltype_leaf(const Node& t, SymbolTable& st, const Scope* scope,
                                     const InstanceRegistry* registry, int depth = 0);
extern thread_local const UnevaluatedOperandScope* t_unevaluated_operand;
extern thread_local const Node* t_operator_member_call;
extern thread_local const Declaration** t_member_field_out;

// #2868 — the `decltype` specifiers being answered right now, innermost
// first (one frame per open answer, on its stack): `infer_decltype_type`'s
// own operand node, and the WRITTEN return type of a function whose
// declared `decltype` return type `infer_type` answers through a copy.
struct DecltypeInProgress {
    const Node* node;
    const DecltypeInProgress* outer;
};
extern thread_local const DecltypeInProgress* t_decltype_in_progress;
struct DecltypeInProgressScope {
    DecltypeInProgress frame;
    explicit DecltypeInProgressScope(const Node& n)
        : frame{&n, t_decltype_in_progress} {
        t_decltype_in_progress = &frame;
    }
    ~DecltypeInProgressScope() { t_decltype_in_progress = frame.outer; }
    DecltypeInProgressScope(const DecltypeInProgressScope&) = delete;
    DecltypeInProgressScope& operator=(const DecltypeInProgressScope&) = delete;
};
NodePtr make_builtin(KeywordId kw, const Node& loc_src);
bool is_sizeof_decltype(const Node& n);
NodePtr make_size_t_builtin(const Node& loc_src, const target::TargetInfo& ti);

// #1049 A3 — the AS-REGISTERED receiver-key speller IS the engine.
//
// `infer_type`'s MemberAccess receiver lookup has to reproduce the
// several key shapes a class-template instance may be filed under
// (#405 — they differ by registration path and era). That used to be
// six copy-pasted lambdas, then ONE 240-line `spell_instance_key`
// that mirrored canonical_name.cpp's recursion leg for leg and drifted
// from it anyway: an 8-case BuiltinType switch that keyed `unsigned
// long` as `int`, no ArrayType leg, no `decltype`, no NTTP constant
// fold. It is now a six-line wrapper on `canonical::spell` under the
// `as_registered()` preset, and the knobs are that contract's data:
//
//   InstanceKeyStyle::full_head / full_args -> Contract::Path
//        Leaf     = both false (leaf everywhere)
//        LeafHead = full_head false, full_args true (only the key's
//                   OWN head truncates — `Pos::Head`)
//        Full     = both true
//   InstanceKeyStyle::strip_defaults        -> Contract::Defaults::Strip
//   allow_owner_prefix (#946)               -> `pos_takes_owner_prefix`
//        (off at `Pos::PathRest`), narrowed to a REAL class/enum decl
//        by `Contract::prefix_real_class_only`, which the preset sets:
//        an alias the peel cannot resolve (dependent, or a chase that
//        bottoms out) still reaches the prefix leg and must keep the
//        bare name the registry filed (the cb105 contract)
//   allow_ns_prefix (#989)                  -> `pos_takes_ns_prefix`
//        (`Pos::Arg` only)
//
// The entry position is `Pos::Head`: the node handed in IS the key's
// own head, which is exactly what the old `in_head = true` default
// meant, and what makes `Path::LeafHead` truncate the outer head while
// `Holder<std::vector<int>>` keeps its inner one whole.
//
// LANDMINE (#405 / a09d620): the CONTRACT, not the code, is what must
// not move — these keys match the as-registered spelling VERBATIM.
// (Its alias half, `Alias::PeelNone`, was retired 2026-09-05: an
// instance's alias resolves since C-1a/C-2, so the key spells the
// alias TARGET, which is what `materialize_one` files too.) Change
// the contract by changing the preset in canonical_name.cpp, never by
// re-hand-rolling a walk here.
using KeyPath = canonical::Contract::Path;
bool spell_instance_key(const Node& n, KeyPath path, bool strip_defaults,
                        std::string& out, const target::TargetInfo& ti);
const Declaration* lookup_name_decl(const Node& name_ref,
                                     SymbolTable& st,
                                     const Scope* scope);

}  // namespace deduce_internal

NodePtr expand_over_template_params(const Node& pattern,
                                    const Declaration& alias_decl,
                                    const Node& written);

namespace deduce_internal {

const Node* unwrap_alias_step(const Node* n);
const Node* unwrap_alias(const Node* n);
void peel_arith_operand_type(NodePtr& t, const Node& loc_src, const target::TargetInfo& ti);
void reduce_arith_operand_aliases(NodePtr& ty, SymbolTable& st,
                                     const Node& loc_src);

// ---- the [expr.arith.conv] ladder, shared by every operator that
// ---- performs the usual arithmetic conversions
//
// T2 (#2300) — over KINDS: an operand type is read through the ONE
// mapping (`int_kind_of` / `float_kind_of`, builtin_kinds.h) and the
// integer half is the ONE [conv.prom] + [expr.arith.conv]/1.5 rule
// (`promoted_int_kind`, `usual_arithmetic_int_kind`), whose "the signed
// type can represent every value of the unsigned one" leg is the
// target's WIDTH comparison — `long + unsigned int` is `long` on LP64 and
// `unsigned long` on ILP32. Before T2 this was a keyword-ordinal ladder
// that answered that leg as "the higher rank wins" (true on LP64 only)
// and declined every character type (`L'a' + 1` was untyped).
//
// These used to be lambdas inside `infer_type`'s BinaryOp / UnaryOp
// case. They are at file scope since #898, when the CONDITIONAL operator
// turned out to need the very same conversions on its two arms
// ([expr.cond]/7) — one rule, so a fix here reaches every operator that
// uses it at once.
struct ArithOperandKind {
    bool is_float = false;
    target::IntKind ik = target::IntKind::Int;
    target::FloatKind fk = target::FloatKind::Double;
};
std::optional<ArithOperandKind> arith_operand_kind(const Node& t, const target::TargetInfo& ti);
NodePtr promoted_arith_type(const ArithOperandKind& a, const Node& loc_src, const target::TargetInfo& ti);
NodePtr usual_arith_result_type(const Node& l, const Node& r,
                                const Node& loc_src, const target::TargetInfo& ti);
const Node* enum_decl_named_by_type(const Node* n);
void promote_unscoped_enum_operand(NodePtr& t, const Node& e,
                                   const Node& loc_src, const target::TargetInfo& ti);
void promote_bit_field_operand(NodePtr& t, const Node& e, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry);
const Node* type_slot_of(const Declaration& d);
const Declaration* lookup_single_decl(std::string_view name,
                                      SymbolTable& st,
                                      const Scope* scope,
                                      const Node* name_node = nullptr);

const Declaration* resolve_class_decl_for_type(
        const Node* t, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry);
// `cv_out` (optional): the const / volatile peeled BELOW the last
// reference on the way down — the cv of the object an array result
// designates ([basic.type.qualifier]/3: an array's cv is its elements').
struct StrippedCv { bool is_const = false; bool is_volatile = false; };
const Node* strip_wrappers_and_aliases(const Node* t, SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry,
                                       StrippedCv* cv_out = nullptr);
const Scope* class_scope_of(const Declaration& d);
const Declaration* peel_alias_decl_to_class(
        const Declaration* d, SymbolTable& st,
        const InstanceRegistry* registry);
const Declaration* class_of_named_type(const Node& name, const Declaration& pin, SymbolTable& st, const Scope* from,
                                       const InstanceRegistry* registry);
const Node* peel_alias_by_name(const Node* t, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry = nullptr);
const Declaration* find_instance_structural(const Node& receiver_tid,
                                            const InstanceRegistry& registry,
                                            SymbolTable& st,
                                            const Scope* scope,
                                            const Declaration* owned_by = nullptr);
const Declaration* instance_nested_class_decl(
        const Node& qn, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry, bool allow_template_leaf = false);
NodePtr member_return_type(const Scope& class_scope,
                           std::string_view member);
bool type_mentions_dependent(const Node& n);
extern thread_local int t_read_through_captures;
void name_types_of_decltypes(NodePtr& type, const Declaration& d, SymbolTable& st, const Scope* scope,
                             const InstanceRegistry* registry);
NodePtr captured_name_type(const Declaration& d, SymbolTable& st, const InstanceRegistry* registry);
NodePtr infer_through_auto_init(const Declaration& d, SymbolTable& st, const Scope* scope);
const Node* type_slot_of_enumerator(Declaration& d);
NodePtr resolved_return_type(const Declaration& decl, const Node& fn);
const Scope* class_member_scope(const Declaration* d);
const Declaration* iife_call_operator_decl(const Node& callee,
                                           SymbolTable& st,
                                           const Scope* scope);
const Node* closureless_iife_written_return(const Node& callee);
NodePtr substitute_member_ret(const Declaration& member,
                               const Node& receiver,
                               const Node& ret,
                               SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry = nullptr);

// Defined beside `infer_operand_type`.
NodePtr answer_instance_member_alias_leaf(const Node& t, SymbolTable& st,
                                          const Scope* scope,
                                          const InstanceRegistry* registry);
NodePtr synth_function_type(const Declaration& d, const Node& expr, SymbolTable* st);
bool is_the_operand_itself(const Node& type, const Node& e);
NodePtr member_operator_call(const Node& e, std::string_view name);
void stamp_member_fn_quals_from_decl(Node& fnt, const Declaration& d);
const Declaration* addressed_member_decl(const Node& operand);

}  // namespace deduce_internal

bool c6f4b_any_dependent(const Node& t);

namespace deduce_internal {

NodePtr std_class_type(SymbolTable& st, std::string_view cat,
                       const Node& loc_src);
// The per-TU memo of `tu_declares_nonmember_operator`. Keyed by the
// SymbolTable's address, which is a local of `run_pipeline` and so is
// REUSED by the next Compiler in the same process — hence it lives here
// and `reset_deduce_process_state` clears it (#291: N inputs behave as N
// processes; w118 r8).
struct NonmemberOperatorMemo {
    const SymbolTable* st;
    std::string op;
    std::size_t n;
    std::size_t scanned;
    bool found;
};
std::vector<NonmemberOperatorMemo>& nonmember_operator_memos();

}  // namespace deduce_internal

// The types of the operands of the operators whose type is asked for now. The one of `a + b` in an
// unevaluated operand is that of a function `operator+` or of the built-in one, and both questions
// start with the types of `a` and `b`: asked twice at each level, a sum of thirty takes seconds.
// An entry is there while its operator is looked at, and its nodes as long.
struct KnownOperand {
    // How the type was asked for.
    struct Question {
        const Scope* scope;
        const InstanceRegistry* registry;
        bool unevaluated;
        const Scope* unevaluated_in;
        std::vector<const Node*> answering;     // the `decltype`s, innermost first
        int through_captures;
        std::size_t instances;
        bool operator==(const Question& o) const {
            return scope == o.scope && registry == o.registry && unevaluated == o.unevaluated
                && unevaluated_in == o.unevaluated_in && answering == o.answering
                && through_captures == o.through_captures && instances == o.instances;
        }
    };
    const Node* node;
    const Node* same_as;      // `node` is a copy of this operand
    std::vector<std::pair<Question, NodePtr>> types;
};
std::vector<KnownOperand>& known_operands();
class KnownOperands {
public:
    explicit KnownOperands(const Node& expr) : before_(known_operands().size()) {
        for (const auto& c : expr.children)
            if (c) add(*c, c.get());
    }
    ~KnownOperands() { known_operands().resize(before_); }
    KnownOperands(const KnownOperands&) = delete;
    KnownOperands& operator=(const KnownOperands&) = delete;
    void add_copy(const Node& copy, const Node& of) { add(copy, &of); }

private:
    static void add(const Node& node, const Node* same_as) { known_operands().push_back({&node, same_as, {}}); }
    std::size_t before_;
};
void qualify_array_element(NodePtr& element, const std::vector<KeywordId>& quals);
void drop_cv_over_reference_in(NodePtr& ty, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry);
void drop_cv_over_reference(NodePtr& ty, const Declaration& d,
                            SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry);
bool names_const_copy(const Declaration& v, const Declaration& entity, const Scope* from);
NodePtr type_of_copied_capture(const Node& operand, SymbolTable& st, const Scope* from);
void builtin_operand_class_conversion(
        NodePtr& t, const Node* other, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry, const Node& loc_src);
bool class_operands_converted(const Node& expr, const std::vector<NodePtr*>& types, SymbolTable& st,
                              const Scope* scope, const InstanceRegistry* registry);
NodePtr splice_member_alias_return(NodePtr ret,
                                   const Scope* class_scope);
bool type_takes_no_user_operator(const Node* t);
bool class_declares_unary_member_amp(const Node* t, SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry);
NodePtr object_call_operator_type(const Declaration& op_decl,
                                  const Node& expr,
                                  const Node& callee_n,
                                  SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry);

NodePtr class_assignment_result_type(const Node& expr, const NodePtr& l);
NodePtr implicit_class_assignment_type(const Node& expr,
                                       const NodePtr& l,
                                       const NodePtr& r,
                                       SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry);
EnumOperatorReading enum_operands_reading(
        const Node& expr, const std::vector<const Node*>& operands,
        const std::vector<const Node*>& types, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry,
        const Declaration** selected = nullptr);
NodePtr selected_enum_operator_return_type(const Declaration* sel);
NodePtr class_comparison_reading(const Node& expr, SymbolTable& st,
                                 const Scope* scope,
                                 const InstanceRegistry* registry,
                                 bool& pending);

namespace deduce_internal {

// Two array arms of a conditional, `a` with the cv `aq` on top and `b` with `bq`
// ([basic.type.qualifier]/3: the cv of its elements too): `First` or `Second`, the type at
// least as cv-qualified, where the other binds to a reference to it directly ([expr.cond]
// /4.1); `Other` for two bounds or cv sets of which none includes the other.
enum class ArrayPair { Unknown, Other, First, Second };
ArrayPair array_pair(const Node& a, unsigned aq, const Node& b, unsigned bq, SymbolTable& st,
                     const Scope* scope, const InstanceRegistry* registry);

}  // namespace deduce_internal

NodePtr composite_pointer_type(const Node& t, const Node& e,
                               SymbolTable& st, const Scope* scope,
                               const InstanceRegistry* registry);
NodePtr explicit_nullary_call_type(const Node& call, SymbolTable& st);

namespace deduce_internal {

bool operand_type_memo_verify();
bool same_inferred_type(const Node* a, const Node* b);
extern thread_local const SubstitutionPackMap* t_explicit_packs;
struct ExplicitPacksScope {
    const SubstitutionPackMap* prev;
    explicit ExplicitPacksScope(const SubstitutionPackMap* packs) : prev(t_explicit_packs) {
        t_explicit_packs = packs;
    }
    ~ExplicitPacksScope() { t_explicit_packs = prev; }
    ExplicitPacksScope(const ExplicitPacksScope&) = delete;
    ExplicitPacksScope& operator=(const ExplicitPacksScope&) = delete;
};
// w59-r2 (#1515) — [temp.deduct.call]/4.3: when the (reference- and
// cv-stripped, or pointed-to) parameter type P is a class template
// specialization and the argument's class is DERIVED from one,
// deduction uses that base. The per-call loop of
// `deduce_template_args` names the ONE top-level P node here, with the
// lookup context the base walk needs; `deduce_pattern` consults it only
// for that node, so a TemplateId nested in a template argument list
// (`vector<B<T>>` against `vector<D<int>>`) never walks bases.
struct DerivedBaseCtx {
    const Node* pattern = nullptr;
    SymbolTable* st = nullptr;
    const Scope* scope = nullptr;
};
extern thread_local const DerivedBaseCtx* t_derived_base_ctx;

class DerivedBaseCtxScope {
public:
    explicit DerivedBaseCtxScope(const DerivedBaseCtx* c)
        : prev_(t_derived_base_ctx) { t_derived_base_ctx = c; }
    ~DerivedBaseCtxScope() { t_derived_base_ctx = prev_; }
    DerivedBaseCtxScope(const DerivedBaseCtxScope&) = delete;
    DerivedBaseCtxScope& operator=(const DerivedBaseCtxScope&) = delete;
private:
    const DerivedBaseCtx* prev_;
};
const Node* derived_base_top_pattern(const Node* p);
bool can_deduce_through(const Node& n, const std::unordered_set<std::string_view>& type_param_names);
bool deduce_pattern(const Node& pattern,
                     const Node& arg_in,
                     const std::unordered_set<std::string_view>& type_param_names,
                     SubstitutionMap& mapping,
                     std::vector<NodePtr>& owned_storage, const target::TargetInfo& ti,
                     bool arg_is_lvalue = false,
                     bool strict_partial_spec = false,
                     bool under_reference = false,
                     SubstitutionPackMap* pack_mapping = nullptr);

}  // namespace deduce_internal

void collect_deducible_param_names(
        const Node& params,
        std::unordered_set<std::string_view>& names,
        std::unordered_set<std::string_view>* packs);
