// Overload resolution: the best candidate of a set (`pick_best`), redeclarations and hidden members in
// it, and the function that a target type selects ([over.over]).
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"
#include "semantics/resolve_auto.h"

namespace overload_internal {

// Filter out raw template Declarations from a candidate list. Used by
// callsites that don't (yet) support member-function or UDL templates
// — keeps pick_best in concrete-only mode for those paths.
std::vector<const Declaration*> drop_templates(
    const std::vector<const Declaration*>& in) {
    std::vector<const Declaration*> out;
    out.reserve(in.size());
    for (const Declaration* d : in) {
        if (!d->is_template) out.push_back(d);
    }
    return out;
}

namespace {

// Run the slice-8 rank-and-tie-break selection over a candidate set
// and an arg vector. Returns a PickResult describing the winner. The
// caller materialises template wins via `instantiate_on_demand`.
// When the caller supplied `f<args>(call_args)` with explicit
// template args, previously-instantiated specs whose own
// `specialization_args` don't structurally match should be
// dropped — both `get<0>(t)` and `get<1>(t)` rank identically
// against the call args (each takes a `Wrap&`), so without
// filtering the spec set becomes ambiguous and pick_best returns
// nothing.
bool spec_args_match(const Declaration& spec, const Node& explicit_args, const target::TargetInfo& ti) {
    if (!spec.specialization_args) return false;
    const Node& spec_args = *spec.specialization_args;
    if (spec_args.kind != NodeKind::TemplateArgList) return false;
    if (explicit_args.kind != NodeKind::TemplateArgList) return false;
    if (spec_args.children.size() != explicit_args.children.size()) return false;
    // #1859 — STRUCTURAL equality is not identity: a local class of a
    // function template is one class per instance of its enclosing
    // function, so `cnt<Z*>()` in `f<int>` and in `f<char>` write the
    // same `Z*` text over two different `Z`s (keys `cnt<f<int>()::Z*>`
    // and `cnt<f<char>()::Z*>`). Compared by `types_equal` alone, the
    // first instance's bare-name alias matched the second call too and
    // swallowed it — `f<char>` called `f<int>`'s counter. The pin-aware
    // check (#1454) asks the canonical speller only when the pins
    // differ, so every other spec keeps its historical answer.
    for (std::size_t i = 0; i < spec_args.children.size(); ++i) {
        if (!types_equal_with_identity(*spec_args.children[i],
                                       *explicit_args.children[i], ti)) {
            return false;
        }
    }
    return true;
}

}  // namespace

MemberRefQual member_ref_qual(const Declaration* d) {
    if (!d || !d->ast_node) return MemberRefQual::None;
    if (d->ast_node->punct_id == PunctuatorId::Amp) return MemberRefQual::Lvalue;
    if (d->ast_node->punct_id == PunctuatorId::LogicalAnd) {
        return MemberRefQual::Rvalue;
    }
    return MemberRefQual::None;
}

bool variable_object_arg(const Declaration& var, const Scope* scope,
                         ObjectArg& obj, SymbolTable& st) {
    Node receiver;
    receiver.kind = NodeKind::NameRef;
    receiver.text = var.name;
    receiver.resolved_decl = &var;
    return expression_object_arg(receiver, scope, obj, &st);
}

// #2235 — a constructor (its own AST, or a ctor template's wrapped one).
bool is_ctor_decl(const Declaration& d) {
    const Node* n = d.ast_node;
    if (n && n->kind == NodeKind::TemplateDecl) n = template_wrapped_decl(*n);
    return n && (n->kind == NodeKind::CtorDef || n->kind == NodeKind::CtorDecl);
}

// [expr.type]/2: a non-class prvalue does not carry top-level cv from
// its function's declared return type. Reference and class results keep it.
const Node* conversion_call_result_type(const Node& declared, SymbolTable& st,
                                       const Scope* scope) {
    const Node* result = peel_type_alias_chain(&declared, st, scope, st.instance_registry());
    const Node* core = ast_helpers::peel_cv(result);
    if (core && (core->kind == NodeKind::BuiltinType || core->kind == NodeKind::PointerType
        || core->kind == NodeKind::MemberPointerType
        || enum_decl_of_type_node(core, true, st, scope))) return core;
    return result;
}

// `pt` is the type of the parameter, no alias; nothing is recorded where the conversion is
// not known.
UserSequence user_sequence_of(const Node& arg, const Node& at, const Node& pt, SymbolTable& st,
                              const Scope* scope, const Scope* param_scope,
                              const InstanceRegistry* registry) {
    const Declaration* const from = class_decl_for_type(at, st, scope, registry);
    const Declaration* const to = class_decl_for_type(pt, st, param_scope, registry);
    const auto cat = arg_category(arg, &at, st, scope);
    UserSequence seq;
    const ProbeRefShape ps = probe_ref_shape(pt);
    const bool src_const = (top_cv_quals(at) & kCvConst) != 0;
    const bool to_lref = ps.is_ref && !ps.is_rvalue_ref && !ps.is_const;
    (void)user_conversion_exists(at, from, pt, to, st, scope,
        cat == refbind::Category::LValue, src_const, to_lref, false,
        &seq.conversion, false, &seq.second_rank, &seq.result_type, &seq.specialization);
    // A closure has one conversion, known by its `operator()`.
    if (!seq.conversion && from && !to && verdict_is_closure_class(from)) {
        if (!user_conversion_exists(at, from, pt, to, st, scope, false, src_const, to_lref, false, nullptr, false,
                                    &seq.second_rank, &seq.result_type)) return {};
        seq.conversion = closure_call_operator(*from);
        seq.target_reference = ps.is_ref;
        if (seq.conversion && seq.result_type) seq.second = sequence_from_result(*seq.result_type, pt, st, scope, param_scope);
        return seq;
    }
    if (cat == refbind::Category::Unknown) {
        // #3041 — [over.ics.rank]/3.3 compares two
        // user-defined sequences through the conversion each one
        // uses, and with the same conversion goes on to the
        // second standard conversion — /3.2.3's rvalue binding
        // among it. An unrecorded sequence ties every pair, so
        // `q.insert(q.begin(), "s")` over `(const_iterator,
        // const T&)` / `(const_iterator, T&&)` was ambiguous and
        // the operand-type pick of `m["k"]` had no winner. An
        // argument whose value category is not proven (a string
        // literal, a conditional) still has a known sequence
        // when the category cannot change it: the lvalue reading
        // selects the same conversion, with the same second
        // standard conversion, as the rvalue one.
        if (!seq.conversion) return {};
        UserSequence other;
        (void)user_conversion_exists(at, from, pt, to, st, scope,
            true, src_const, to_lref, false, &other.conversion, false,
            &other.second_rank, &other.result_type, &other.specialization);
        if (other.conversion != seq.conversion
            || other.second_rank != seq.second_rank
            || other.specialization != seq.specialization) return {};
    }
    seq.ambiguous = !seq.conversion && conversion_is_ambiguous(arg, at, pt, st, scope, param_scope);
    seq.target_class = to;
    seq.target_reference = ps.is_ref;
    if (seq.conversion && seq.conversion->ast_node && !seq.result_type) {
        const Node& conv = *seq.conversion->ast_node;
        const bool ctor = conv.kind == NodeKind::CtorDef || conv.kind == NodeKind::CtorDecl;
        const Node* result = ctor
            ? refbind::peel_ref_and_cv(&pt)
            : (conv.children.empty() ? nullptr : conv.children[0].get());
        if (result) {
            result = conversion_call_result_type(*result, st, seq.conversion->owning_scope);
            if (result) seq.result_type = deep_copy(*result);
        }
        if (ctor) return seq;
    }
    if (seq.conversion && seq.conversion->ast_node && seq.result_type
        && seq.conversion->ast_node->kind != NodeKind::CtorDef
        && seq.conversion->ast_node->kind != NodeKind::CtorDecl) {
        seq.second = sequence_from_result(*seq.result_type, pt, st,
            seq.conversion->owning_scope, param_scope);
    }
    return seq;
}

namespace {

bool distinct_function_namespaces(const Declaration*, const Declaration*,
                                  const target::TargetInfo*);

}  // namespace

PickResult pick_best(const std::vector<const Declaration*>& all_functions,
                      const std::vector<const Node*>& args,
                      SymbolTable& st,
                      const Scope* scope,
                      const Node* explicit_template_args,
                      const InstanceRegistry* registry,
                      PickProbe* probe,
                      const ObjectArg* object,
                      bool report_equal_sequences,
                      bool namespace_ambiguity_only) {
    // One question for all the candidates: `iter_difference_t<I>` stands in the signature of each `operator-` of std.
    const DecltypeAnswersKept one_question;
    PickResult none;
    if (all_functions.empty()) return none;
    std::vector<const Declaration*> functions = all_functions;
    drop_members_hidden_by_derived(functions, st);
    // time6 — one ranking, one spelling per node (canonical_name.h).
    canonical::SpellMemoScope spell_memo;
    // time7 — the ranking (deduction, constraints, on-demand folds) runs
    // in contexts of its own: no operator site's memo reaches into it.
    OperandTypeMemoSuspend operand_memo_off;
    const int n_args = static_cast<int>(args.size());

    // #638 — infer each arg's type ONCE per call site and share the
    // result across candidates (see rank_args_vec's cache note).
    // Within one pick_best invocation nothing can change an arg's
    // inferred type between candidates, so this is purely a cost
    // transform: O(candidates × args) infer_type walks → O(args).
    // #1394 — when a probe is present the cache LIVES in it, so the
    // pin site reads the very types the ranker read (no second
    // `infer_type` walk, and no chance of the two disagreeing).
    std::vector<NodePtr> local_arg_types;
    std::vector<NodePtr>& cached_arg_types =
        probe ? probe->arg_types : local_arg_types;
    cached_arg_types.reserve(args.size());
    for (const Node* a : args) {
        // #971 — the registry is what names the receiver class of a
        // member call on a class-template INSTANCE, so a prvalue
        // argument (`r.begin()`) gets a real type instead of null and
        // the candidate can actually be ranked against it.
        cached_arg_types.push_back(
            a ? infer_operand_type(*a, st, scope, registry) : nullptr);
        // The type a call returns, spelled as a member of a trait, is read as the type it
        // names: `typename add_ref<T>::type declval()`.
        NodePtr& type = cached_arg_types.back();
        if (type && ast_helpers::peel_parens(a)->kind == NodeKind::CallExpr && names_alias_with_arguments(*type))
            reduce_inferred_alias_ids(type, st);
    }

    // Per-candidate scratch: rank for concretes; rank + mapping for
    // templates. Indexing into `template_state` is by candidate index
    // in `functions`, so we keep parallel structure here.
    struct Candidate {
        const Declaration* decl;
        int rank;                  // sum of per-argument conversion ranks
        std::vector<int> ranks;    // per-argument conversion ranks
        bool is_template;
        // Template-specific bits — populated only when is_template.
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
        bool pack_elements_ranked = true;   // the conversion to each element of a pack is known
        bool ambiguous_conversion = false;   // of an argument: refused when it is the best
    };
    std::vector<Candidate> survivors;
    bool undecided = false;

    // Find pack position (if any) in a candidate's ParamList — pack
    // can be anywhere, not just trailing. Returns SIZE_MAX when no
    // pack is present.
    auto pack_position = [](const Declaration& d) -> std::size_t {
        if (!d.ast_node) return SIZE_MAX;
        const Node& nd = *d.ast_node;
        // #1821 — a constructor keeps its ParamList in slot 1.
        const bool ctor = nd.kind == NodeKind::CtorDef
                          || nd.kind == NodeKind::CtorDecl;
        if (!ctor && nd.kind != NodeKind::FuncDef
            && nd.kind != NodeKind::FuncDecl) return SIZE_MAX;
        const std::size_t pl_at = ctor ? 1 : 2;
        if (nd.children.size() <= pl_at) return SIZE_MAX;
        const Node& pl = *nd.children[pl_at];
        if (pl.kind != NodeKind::ParamList) return SIZE_MAX;
        std::size_t idx = 0;
        for (const auto& c : pl.children) {
            if (c->kind == NodeKind::ParamDecl) {
                if (c->is_pack) return idx;
                ++idx;
            }
        }
        return SIZE_MAX;
    };

    // The candidates that are no templates are ranked once, for `exact_function` and in the loop below.
    struct PlainRank {
        const Declaration* decl;
        int rank;
        std::vector<int> ranks;
        bool undecided = false, ambiguous = false;
    };
    std::vector<PlainRank> plain_ranks;
    const auto plain_rank = [&](const Declaration& d) -> const PlainRank& {
        for (const PlainRank& known : plain_ranks)
            if (known.decl == &d) return known;
        PlainRank r{&d, 0, {}};
        r.rank = rank_args_vec(d, args, st, scope, &r.ranks, &cached_arg_types, registry, &r.undecided, &r.ambiguous);
        return plain_ranks.emplace_back(std::move(r));
    };
    // A function that is no template and takes every argument as it is: by value, where an array may become a
    // pointer, or an lvalue by an lvalue reference and an rvalue by an rvalue reference with the cv of the argument.
    // No conversion of a template is better, and of two equal ones the template loses ([over.match.best]/2.1, 2.4),
    // so its deduction and its constraints need no answer.
    const auto exact_function = [&]() -> bool {
        if (explicit_template_args || n_args == 0
            || std::none_of(functions.begin(), functions.end(), [](const Declaration* d) { return d->is_template; })
            || std::any_of(args.begin(), args.end(), [](const Node* a) { return !a || a->kind == NodeKind::InitList; })
            || std::any_of(cached_arg_types.begin(), cached_arg_types.end(), [](const NodePtr& t) { return !t; }))
            return false;
        return std::any_of(functions.begin(), functions.end(), [&](const Declaration* d) {
            if (d->is_template || d->is_specialization || !d->ast_node || d->associated_constraints()
                || ast_helpers::has_explicit_object_parameter(*d->ast_node) || decl_has_c_ellipsis(*d) || n_args < param_count_min(*d)
                || n_args > param_count(*d) || pack_position(*d) != SIZE_MAX
                || (object && object_param_rank(*d, *object) != kRankExact)) return false;
            const PlainRank& r = plain_rank(*d);
            if (r.rank != kRankExact || r.undecided || r.ambiguous) return false;
            for (int i = 0; i < n_args; ++i) {
                const Node& type = *cached_arg_types[i];
                const Node* const param = param_type_at_node(*d->ast_node, i);
                if (!param) return false;
                const auto category = arg_category(*args[i], &type, st, scope);
                const StandardSequence to = standard_sequence(*args[i], type, category, *param, st, scope, d->owning_scope);
                if (to.state != StandardSequence::State::Viable || !to.identity) return false;
                if (!to.reference) continue;
                const bool lvalue = category == refbind::Category::LValue;
                if (category == refbind::Category::Unknown || (to.reference == 1) != lvalue || to.binds_function
                    || param->kind != NodeKind::ReferenceType || param->children.empty() || !param->children[0]
                    || top_cv_quals(*param->children[0]) != top_cv_quals(type)) return false;
            }
            return true;
        });
    };
    const bool no_template_wins = exact_function();

    for (const Declaration* d : functions) {
        if (no_template_wins && d->is_template) continue;
        // A cached specialization is not an independent overload. Its
        // primary must deduce and validate this call, including used
        // default arguments; a previous f<int> cannot rescue f<double>
        // after SFINAE has removed the primary (#2267, #2210).
        if (d->is_specialization && d->specialization_of
            && std::find(functions.begin(), functions.end(),
                         d->specialization_of) != functions.end()) {
            continue;
        }
        // With explicit template args present, drop pre-existing
        // specs whose own template args don't match: those specs
        // were materialised for a different call site, and keeping
        // them turns the rank tier into a stalemate (every spec
        // ranks identically against the call args). The matching
        // spec — if one exists — stays in the running.
        // CB-200 residual — when the spec is an instantiated
        // function-template instance (no explicit `template<>` was
        // written in source), `specialization_args` is null but
        // the instance's NAME carries the substituted args (e.g.
        // `per_T_counter<int>`). Compare the call's mangled-with-
        // explicit-args spelling against the spec's name as a
        // canonical-spelling fallback. Without this, the
        // explicit-arg filter dropped every instantiated spec and
        // the picker resolved to "none"; bind_callsites' CB-184
        // fallback then suffix-matched the first matching IR
        // Function (often the wrong one — recursive inner
        // `any_cast<T>(&operand)` inside the value-form's body
        // landed on the pointer-form spec when both were
        // materialised under the same canonical name).
        if (explicit_template_args && d->is_specialization
            && !spec_args_match(*d, *explicit_template_args, st.target_info())) {
            continue;
        }
        // #2235 — a template-id callee names only TEMPLATES: a plain
        // function of the same name is no candidate for `f<int>(0)`
        // ([temp.arg.explicit]/4, [over.call.func]). Kept, it beat a
        // viable template on exact match (`int f(int)` vs
        // `template<class T, class U> int f(T)` for `f<int, int>(0)`)
        // and silenced the too-many-arguments verdict.
        // A CONSTRUCTOR is exempt: `A<int>(7)` is a functional cast whose
        // arguments belong to the CLASS template, not to the ctor.
        if (explicit_template_args && !d->is_template
            && !d->is_specialization && !is_ctor_decl(*d)) {
            continue;
        }
        const int pc = param_count(*d);
        if (pc < 0) continue;
        const int pc_min = param_count_min(*d);
        const std::size_t pack_pos = pack_position(*d);
        const bool variadic = (pack_pos != SIZE_MAX);
        if (variadic) {
            // head_count + tail_count = pc - 1 (everything but the
            // pack). The pack absorbs the remaining 0+ args.
            if (n_args < pc - 1) continue;
        } else {
            // Standard call shape: at least the non-defaulted params
            // must be provided; the rest fill in from their default
            // initializers at the call site. `lower_call_args` re-
            // attaches the defaulted init exprs in declaration order
            // for any trailing positions the caller omitted. A
            // trailing C-style `...` removes the upper bound.
            if (n_args < pc_min) continue;
            if (n_args > pc && !decl_has_c_ellipsis(*d)) continue;
        }
        // #1394 — past the arity gate: this candidate is one the
        // RANKER judged, so its refusal is about types, not shape.
        if (probe) ++probe->arity_matches;
        if (d->is_template) {
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            std::vector<int> ranks;
            bool braced_non_deduced_failure = false;
            bool constraint_failure = false, substitution_fails = false, constraint_undecided = false;
            int r = rank_template_candidate(*d, args, st, scope,
                                             explicit_template_args,
                                             mapping, pack_mapping, storage,
                                             &ranks, registry, &undecided,
                                             &braced_non_deduced_failure,
                                             &constraint_undecided,
                                             &constraint_failure, &substitution_fails);
            if (r == kRankIncompat) {
                if (probe && constraint_undecided) ++probe->constraint_undecided;
                if (probe && substitution_fails) ++probe->substitution_fails;
                if (probe && constraint_failure) ++probe->constrained_out;
                if (probe && braced_non_deduced_failure)
                    ++probe->braced_non_deduced;
                continue;
            }
            if (object) {
                const int o = object_param_rank(*d, *object);
                if (o == kRankIncompat) continue;
                ranks.insert(ranks.begin(), o);
                if (o > 0) r += o;
            }
            if (probe && constraint_undecided) ++probe->viable_on_trust;
            Candidate c;
            c.decl = d;
            c.rank = r;
            c.ranks = std::move(ranks);
            c.is_template = true;
            c.mapping = std::move(mapping);
            c.pack_mapping = std::move(pack_mapping);
            c.storage = std::move(storage);
            survivors.push_back(std::move(c));
        } else {
            // #1124 — [temp.constr.decl]/[over.match.viable]: a
            // NON-template function may carry a requires-clause too
            // (a member of a class template: `constexpr iterator
            // end() const requires (!same_as<Bound, …>)`). In an
            // INSTANCE that clause is already substituted, so it is
            // concrete and decidable here; an unsatisfied one makes
            // the candidate non-viable exactly as it does for a
            // template. Without this the pair
            // `end() requires C` / `end()` stayed two user-written
            // survivors, the tier partition had no tie-break for
            // them and the call resolved to NOTHING — every caller
            // then lowered untyped (`__end_fn::operator()` returned
            // a Placeholder, the repeat_view trap).
            // A still-DEPENDENT clause (the primary's own body) is
            // not decidable and is left alone: only the concrete
            // spelling is judged, which keeps this one-sided.
            // Arguments the parameters refuse decide first: the clause of
            // another class's `friend void swap(Box&, Box&) requires
            // swappable<T>` may ask about the very call that is resolved.
            const PlainRank& plain = plain_rank(*d);
            std::vector<int> ranks = plain.ranks;
            const bool rank_undecided = plain.undecided, ambiguous_conversion = plain.ambiguous;
            bool on_trust = false;
            int r = plain.rank;
            if (r == kRankIncompat && !rank_undecided
                && (!probe || !d->associated_constraints()
                    || candidate_refused_by_proof(st, d, args, cached_arg_types,
                                                  functions, scope)))
                continue;
            if (d->associated_constraints()
                && !associated_constraints_dependent(d->associated_constraints())) {
                const SubstitutionContext written_in(written_scope(*d, st));
                ConstraintResult cr =
                    evaluate_associated_constraints(d->associated_constraints(), {}, {}, st,
                                        scope);
                if (cr.undecided && std::getenv("CPPLET_DBG_CONSTRAINT")) {
                    std::fprintf(stderr, "[constraint] undecided member clause at %u:%u sat=%d\n",
                                 d->associated_constraints().first()->start_loc.line,
                                 d->associated_constraints().first()->start_loc.column, (int)cr.satisfied);
                }
                on_trust = cr.undecided;
                if (!cr.satisfied) {
                    if (probe) ++(cr.undecided ? probe->constraint_undecided : probe->substitution_fails);
                    if (probe && !cr.undecided
                        && unsatisfied_constraint_is_proof(
                               d->associated_constraints(), {}, {},
                               d->owning_scope)) {
                        ++probe->constrained_out;
                    }
                    continue;
                }
            }
            if (rank_undecided) undecided = true;
            if (r == kRankIncompat) continue;
            if (object) {
                const int o = object_param_rank(*d, *object);
                if (o == kRankIncompat) continue;
                ranks.insert(ranks.begin(), o);
                if (o > 0) r += o;
            }
            if (probe && on_trust) ++probe->viable_on_trust;
            Candidate c;
            c.decl = d;
            c.rank = r;
            c.ranks = std::move(ranks);
            c.is_template = false;
            c.ambiguous_conversion = ambiguous_conversion;
            survivors.push_back(std::move(c));
        }
    }
    // #1394 — the VIABILITY half of the verdict: how many candidates
    // the ranker did not refuse. Zero here (with a non-zero arity
    // match) is "no candidate can accept these arguments"; anything
    // else that still returns no winner is a tie-break failure, which
    // is a different diagnosis and not this one's business.
    if (probe) {
        probe->viable = static_cast<int>(survivors.size());
        probe->undecided = undecided;
    }
    if (undecided || survivors.empty()) return none;

    // Top-level qualification of a directly bound reference is an
    // identity conversion. Its cv preference only orders two reference
    // bindings; it cannot cost a conversion against a value parameter.
    const std::size_t object_offset = object ? 1 : 0;
    std::vector<std::vector<char>> identity_refs(survivors.size());
    std::vector<std::vector<unsigned>> reference_quals(survivors.size());
    // 0 unknown, 1 value parameter, 2 reference, 3 temporary binding,
    // 4 reference to a pointer that differs in the pointee's cv.
    std::vector<std::vector<int>> parameter_bindings(survivors.size());
    std::vector<std::vector<int>> binds(survivors.size());
    bool reference_comparison_refined = false;
    std::vector<NodePtr> substituted_params;   // what the sequences point into
    std::vector<std::vector<UserSequence>> user_sequences(survivors.size());
    for (std::size_t k = 0; k < survivors.size(); ++k) {
        const Candidate& c = survivors[k];
        user_sequences[k].resize(c.ranks.size());
        if (c.ranks.size() != args.size() + object_offset || !c.decl->ast_node) continue;
        for (std::size_t i = 0; i < std::min(args.size(), pack_position(*c.decl)); ++i) {
            if (c.ranks[i + object_offset] != kRankUserConversion
                || !args[i] || !cached_arg_types[i]) continue;
            const Node* pt = param_type_at_node(*c.decl->ast_node, static_cast<int>(i));
            if (!pt) continue;
            if (c.is_template) {
                auto sub = substitute(*pt, c.mapping, c.pack_mapping, st.target_info());
                if (!sub.ok || !sub.tree) continue;
                pt = sub.tree.get();
                substituted_params.push_back(std::move(sub.tree));
            }
            pt = peel_type_alias_chain(pt, st, c.decl->owning_scope, registry);
            if (!pt) continue;
            user_sequences[k][i + object_offset] = user_sequence_of(
                *args[i], *cached_arg_types[i], *pt, st, scope, c.decl->owning_scope, registry);
            survivors[k].ambiguous_conversion |= user_sequences[k][i + object_offset].ambiguous;
        }
    }

    for (std::size_t k = 0; k < survivors.size(); ++k) {
        const Candidate& c = survivors[k];
        if (c.ranks.size() != args.size() + object_offset
            || pack_position(*c.decl) != SIZE_MAX || !c.decl->ast_node) continue;
        identity_refs[k].assign(c.ranks.size(), 0);
        reference_quals[k].assign(c.ranks.size(), 0);
        parameter_bindings[k].assign(c.ranks.size(), 0);
        for (std::size_t i = 0; i < args.size(); ++i) {
            const UserSequence& sequence = user_sequences[k][i + object_offset];
            if (!args[i] || !cached_arg_types[i]
                || (c.ranks[i + object_offset] > kRankCvAdjust && !sequence.result_type)) continue;
            const Node* pt = param_type_at_node(*c.decl->ast_node, static_cast<int>(i));
            if (!pt) continue;
            NodePtr substituted;
            if (c.is_template) {
                SubstitutionResult sub = substitute(*pt, c.mapping, c.pack_mapping,
                                                    st.target_info());
                if (!sub.ok || !sub.tree) continue;
                substituted = std::move(sub.tree);
                pt = substituted.get();
            }
            pt = ast_helpers::peel_cv(peel_type_alias_chain(
                pt, st, c.decl->owning_scope, registry));
            if (!pt) continue;
            if (pt->kind != NodeKind::ReferenceType) {
                parameter_bindings[k][i + object_offset] = 1;
                continue;
            }
            parameter_bindings[k][i + object_offset] = 2;
            if (pt->children.empty() || !pt->children[0]) continue;
            const Node& at = sequence.result_type ? *sequence.result_type : *cached_arg_types[i];
            refbind::Category category = arg_category(*args[i], &at, st, scope);
            if (sequence.result_type) {
                const auto result = value_category::return_type_category(&at);
                category = result == value_category::OpCallCategory::LValue ? refbind::Category::LValue
                    : result == value_category::OpCallCategory::XValue ? refbind::Category::XValue
                    : refbind::Category::PRValue;
            }
            const refbind::Result binding = refbind::ref_binding(
                at, top_cv_quals(at), category,
                *pt, st, scope, c.decl->owning_scope, true);
            if (binding.verdict == refbind::Verdict::ViaTemporary)
                parameter_bindings[k][i + object_offset] = 3;
            if (binding.verdict != refbind::Verdict::Direct) continue;
            const Node* a = list_type_core(&at, st, scope, registry);
            const Node* b = list_type_core(pt->children[0].get(), st,
                                           c.decl->owning_scope, registry);
            if (a && b && (types_equal_with_identity(*a, *b, st.target_info())
                          || same_canonical_type(*a, *b, st.target_info()))) {
                identity_refs[k][i + object_offset] = 1;
                reference_quals[k][i + object_offset] = top_cv_quals(*pt->children[0]);
            } else if (a && b && a->kind == NodeKind::PointerType && b->kind == NodeKind::PointerType
                       && classify_reference_binding(at, *pt->children[0], st, scope,
                                                     c.decl->owning_scope) == RefBinding::Compatible) {
                // `const int* const&` bound to an `int*`: a qualification
                // conversion, where `int* const&` is the identity.
                parameter_bindings[k][i + object_offset] = 4;
            } else if (a && b && a->kind == NodeKind::ArrayType && b->kind == NodeKind::ArrayType) {
                // The cv of an array is written on its elements.
                const Node* const whole = ast_helpers::peel_cv(peel_type_alias_chain(&at, st, scope, registry));
                const Node& from = whole && whole->kind == NodeKind::ReferenceType && !whole->children.empty()
                    ? *whole->children[0] : at;
                unsigned from_cv = 0, to_cv = 0;
                const NodePtr x = array_without_cv(from, from_cv, st, scope);
                const NodePtr y = array_without_cv(*pt->children[0], to_cv, st, c.decl->owning_scope);
                if (x && y && types_equal_with_identity(*x, *y, st.target_info())) {
                    identity_refs[k][i + object_offset] = 1;
                    reference_quals[k][i + object_offset] = to_cv;
                }
            }
        }
    }

    // #2654 — [over.ics.rank]/4.4.3-4.4.6: two derived-to-base
    // conversions of ONE argument, by pointer (`B*` / `Mid*` from `D*`),
    // by reference (`const B&` / `const Mid&` from a `D`) or by value,
    // and two pointer-to-member conversions (`int A::*` to `int B::*` /
    // `int C::*`, the other way round, [conv.mem]): the conversion to the
    // class NEARER the argument's is the better one. The integer rank
    // cannot carry it (both are Conversion). Recorded here as the pair
    // of classes each candidate's conversion at a position links;
    // `compare_ics` orders two such pairs from the same class.
    struct BaseConversion {
        const Declaration* from = nullptr;
        const Declaration* to = nullptr;
        bool member = false;   // a pointer-to-member conversion (reversed)
        unsigned member_cv = 0;   // and the cv of the member type it leads to
        // A reference binding: +1 an rvalue reference, -1 an lvalue one,
        // and whether the argument is an rvalue — what /3.2.3 compares
        // when the two classes are unrelated.
        // `category_known` is false when `arg_category` cannot prove the
        // argument's category (a conditional, a builtin comma): /3.2.3
        // is then undecided here, and `compare_ics` keeps the pre-#2654
        // comparison for that argument instead of calling it a tie.
        int ref = 0;
        bool rvalue_arg = false;
        bool category_known = false;
    };
    std::vector<std::vector<BaseConversion>> base_conversions(survivors.size());
    for (std::size_t k = 0; k < survivors.size(); ++k) {
        const Candidate& c = survivors[k];
        if (c.ranks.size() != args.size() + object_offset
            || pack_position(*c.decl) != SIZE_MAX || !c.decl->ast_node) continue;
        auto class_of = [&](const Node* type, const Scope* where) -> const Declaration* {
            type = ast_helpers::peel_cv(peel_type_alias_chain(type, st, where, registry));
            if (!type) return nullptr;
            const Declaration* d = class_decl_for_type(*type, st, where, registry);
            return d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl ? d : nullptr;
        };
        for (std::size_t i = 0; i < args.size(); ++i) {
            const int r = c.ranks[i + object_offset];
            if (r < kRankConversion || r >= kRankUserConversion || !args[i]
                || i >= cached_arg_types.size() || !cached_arg_types[i]) continue;
            const Node* pt = param_type_at_node(*c.decl->ast_node, static_cast<int>(i));
            if (!pt) continue;
            NodePtr substituted;
            if (c.is_template) {
                SubstitutionResult sub = substitute(*pt, c.mapping, c.pack_mapping,
                                                    st.target_info());
                if (!sub.ok || !sub.tree) continue;
                substituted = std::move(sub.tree);
                pt = substituted.get();
            }
            const Scope* owner = c.decl->owning_scope;
            pt = ast_helpers::peel_cv(peel_type_alias_chain(pt, st, owner, registry));
            const Node* at = cached_arg_types[i].get();
            for (int hop = 0; at && hop < 4; ++hop) {
                at = ast_helpers::peel_cv(peel_type_alias_chain(at, st, scope, registry));
                if (at && at->kind == NodeKind::ReferenceType && !at->children.empty()) {
                    at = at->children[0].get();
                    continue;
                }
                break;
            }
            if (!pt || !at) continue;
            BaseConversion bc;
            const bool by_reference = pt->kind == NodeKind::ReferenceType;
            if (by_reference) {
                if (pt->children.empty()) continue;
                if (pt->punct_id == PunctuatorId::LogicalAnd) bc.ref = 1;
                else if (pt->punct_id == PunctuatorId::Amp) bc.ref = -1;
                const auto cat = arg_category(*args[i], cached_arg_types[i].get(), st, scope);
                bc.rvalue_arg = cat == refbind::Category::PRValue
                    || cat == refbind::Category::XValue;
                bc.category_known = cat != refbind::Category::Unknown;
                // `int T::* const&`: a temporary of the referent's type is
                // bound, converted as a by-value one is ([over.ics.ref]/2).
                pt = ast_helpers::peel_cv(peel_type_alias_chain(pt->children[0].get(), st,
                                                                owner, registry));
                if (!pt) continue;
            }
            if (pt->kind == NodeKind::PointerType) {
                if (at->kind != NodeKind::PointerType || pt->children.empty()
                    || at->children.empty()) continue;
                bc.to = class_of(pt->children[0].get(), owner);
                bc.from = class_of(at->children[0].get(), scope);
            } else if (pt->kind == NodeKind::MemberPointerType) {
                if (at->kind != NodeKind::MemberPointerType || pt->children.size() != 2
                    || at->children.size() != 2) continue;
                bc.to = class_of(pt->children[1].get(), owner);
                bc.from = class_of(at->children[1].get(), scope);
                bc.member = true;
                bc.member_cv = top_cv_quals(*pt->children[0]);
            } else {
                bc.to = class_of(pt, owner);
                bc.from = class_of(at, scope);
            }
            if (!bc.from || !bc.to || bc.from == bc.to) continue;
            if (bc.member ? !class_derives(bc.to, bc.from, st) : !class_derives(bc.from, bc.to, st))
                continue;
            if (base_conversions[k].empty()) base_conversions[k].assign(c.ranks.size(), {});
            base_conversions[k][i + object_offset] = bc;
        }
    }

    // #994 #1958 — [over.ics.rank]/3.2.3: of two reference
    // bindings of an RVALUE argument, the one binding an rvalue
    // reference is the better conversion sequence. The integer ranks
    // cannot carry it — the rule compares two REFERENCE bindings only,
    // and a tick on `const T&` would also make it lose to a by-value
    // `T` or to a template, where the standard sees two identities —
    // so it is applied here, as a refinement of rank EQUALITY: a
    // candidate whose per-argument ranks equal another's everywhere and
    // which loses this test at some argument while winning it at none
    // is not the best function and leaves the set. Before this
    // `f(const S&)` and `f(const S&&)` tied for a const xvalue and the
    // first declared won; between the two TEMPLATES `cc(const T&)` /
    // `cc(const T&&)` partial ordering ([temp.deduct.partial]/9) then
    // picked the lvalue one, which only runs when the sequences are
    // indistinguishable. Only PROVABLE rvalues
    // (`is_rvalue_expr_shape_proven`) and only parameters whose
    // reference kind deduction's own reader names
    // (`reference_param_kind`) take part; a forwarding reference under
    // explicit template arguments, a pack, an alias it cannot read and
    // every other shape keep the historical tie.
    if (survivors.size() > 1) {
        std::vector<char> rvalue_arg(args.size(), 0);
        bool any_rvalue = false;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (!args[i]) continue;
            if (args[i]->kind == NodeKind::InitList) {
                // The reference binds a temporary made of the list, or what
                // its one element binds to ([over.ics.list]/10).
                const auto& of = args[i]->children;
                rvalue_arg[i] = of.size() != 1 || !of[0] || of[0]->kind == NodeKind::InitList
                    || value_category::is_rvalue_expr_shape_proven(*of[0]);
                any_rvalue |= rvalue_arg[i] != 0;
                continue;
            }
            bool rvalue = value_category::is_rvalue_expr_shape_proven(*args[i]);
            // wave-d10 — a member of an xvalue object and an element of
            // its array member are xvalues ([expr.ref]/6.2, [expr.sub]/2)
            // the AST shape cannot prove; the ranker's own reading
            // (`member_access_category`, the one that refuses `C&` for
            // them) can. Without it `f(const C&)` / `f(const C&&)` tied
            // for `std::move(cs).c` and the call was left unresolved.
            if (!rvalue) {
                const Node* e = args[i];
                while (e->kind == NodeKind::ParenExpr && !e->children.empty()
                       && e->children[0]) {
                    e = e->children[0].get();
                }
                const Node* inferred = i < cached_arg_types.size()
                    ? cached_arg_types[i].get() : nullptr;
                refbind::Category cat = refbind::Category::Unknown;
                if (e->kind == NodeKind::MemberAccess
                    || e->kind == NodeKind::SubscriptExpr) {
                    cat = arg_category(*args[i], inferred, st, scope);
                } else if (e->kind == NodeKind::CallExpr) {
                    cat = arg_category(*args[i], inferred, st, scope);
                } else if (!value_category::is_lvalue_expr_shape(*e)) {
                    // wave-d10 — and the built-in shapes the reference
                    // arm of `conversion_rank` already proves for a
                    // NON-template (`&s`, `i + 1`, `i++`):
                    // `h(const T&)` / `h(const T&&)` picked the `const
                    // T&` template for them where `k(const S&)` /
                    // `k(const S&&)` picked the `&&` overload.
                    cat = proven_rvalue_category(*args[i], inferred);
                }
                rvalue = cat == refbind::Category::XValue
                    || cat == refbind::Category::PRValue;
            }
            if (rvalue) {
                rvalue_arg[i] = 1;
                any_rvalue = true;
            }
        }
        // refbind S1 — the same rule for an argument that binds through
        // a TEMPORARY: a `T&&` the predicate reads as ViaTemporary
        // (`long&&` from an `int` lvalue) binds an rvalue — the
        // temporary — so against an lvalue reference of the same rank
        // (`const long&`, also a temporary) it is the better binding.
        // Asked only of a concrete `&&` parameter, before any pack and
        // with no template parameter in it (`f(S&&, A&&...)`: partial
        // ordering does not compare two with packs); every other shape
        // stays "not read". Without it the
        // two tied and the call was ambiguous (or fell to the IR
        // re-pick), where g++ picks the `&&` overload.
        const std::size_t off_t = object ? 1 : 0;
        std::vector<std::vector<char>> temp_rref(survivors.size());
        bool any_temp = false;
        for (std::size_t k = 0; k < survivors.size(); ++k) {
            const Candidate& c = survivors[k];
            if (c.ranks.size() != args.size() + off_t) continue;
            const Node* fn = c.decl->ast_node;
            if (!fn) continue;
            for (std::size_t i = 0; i < std::min(args.size(), pack_position(*c.decl)); ++i) {
                if (rvalue_arg[i] || !args[i]
                    || i >= cached_arg_types.size() || !cached_arg_types[i]) {
                    continue;
                }
                const Node* pt = param_type_at_node(*fn, static_cast<int>(i));
                if (!pt || pt->kind != NodeKind::ReferenceType
                    || pt->punct_id != PunctuatorId::LogicalAnd
                    || pt->children.empty() || !is_concrete_referent(*pt)
                    || (c.is_template && tree_has_dependent_name_ref(*pt))) {
                    continue;
                }
                const Node& at = *cached_arg_types[i];
                const refbind::Result rbr = refbind::ref_binding(
                    at, top_cv_quals(at), arg_category(*args[i], &at, st, scope),
                    *pt, st, scope, c.decl->owning_scope, /*allow_udc=*/true);
                if (rbr.verdict != refbind::Verdict::ViaTemporary) continue;
                if (temp_rref[k].empty()) temp_rref[k].assign(args.size(), 0);
                temp_rref[k][i] = 1;
                any_temp = true;
            }
        }
        if (any_temp) {
            for (std::size_t i = 0; i < args.size(); ++i) {
                for (std::size_t k = 0; k < survivors.size(); ++k) {
                    if (!temp_rref[k].empty() && temp_rref[k][i]) {
                        rvalue_arg[i] = 2;   // read below, as a temporary
                        break;
                    }
                }
            }
        }
        if (any_rvalue || any_temp) {
            const std::size_t off = object ? 1 : 0;
            // +1 rvalue reference, -1 lvalue reference, 0 not read.
            for (std::size_t k = 0; k < survivors.size(); ++k) {
                const Candidate& c = survivors[k];
                if (c.ranks.size() != args.size() + off) continue;
                const Node* td = c.is_template ? c.decl->template_decl_node.get()
                                               : nullptr;
                const Node* fn = td ? template_wrapped_decl(*td)
                                    : c.decl->ast_node;
                if (!fn) continue;
                std::vector<int>& b = binds[k];
                b.assign(args.size(), 0);
                for (std::size_t i = 0; i < std::min(args.size(), pack_position(*c.decl)); ++i) {
                    if (!rvalue_arg[i]) continue;
                    const Node* pt = param_type_at_node(*fn, static_cast<int>(i));
                    if (!pt) continue;
                    if (rvalue_arg[i] == 2) {
                        // A temporary-bound argument: +1 only for the
                        // `&&` the predicate read as ViaTemporary, -1
                        // for a concrete lvalue reference.
                        if (!temp_rref[k].empty() && temp_rref[k][i]) {
                            b[i] = 1;
                        } else if ((!td || !tree_has_dependent_name_ref(*pt)) && reference_param_kind(td, *pt)
                                              == ReferenceParamKind::LValue) {
                            b[i] = -1;
                        }
                        continue;
                    }
                    switch (reference_param_kind(td, *pt)) {
                        case ReferenceParamKind::LValue:     b[i] = -1; break;
                        case ReferenceParamKind::RValue:     b[i] = 1;  break;
                        case ReferenceParamKind::Forwarding:
                            b[i] = explicit_template_args ? 0 : 1;
                            break;
                        default: break;
                    }
                }
            }
        }
    }

    // The standard conversion sequences that are read whole; two of them are
    // compared by [over.ics.rank] itself, not by their ranks.
    std::vector<std::vector<StandardSequence>> sequences(survivors.size());
    // The parameters of a template with a pack, one for each element of it.
    const auto expanded_parameters = [&](const Candidate& c) -> const Node* {
        const auto& parts = c.decl->ast_node->children;
        const auto list = std::find_if(parts.begin(), parts.end(), [](const NodePtr& p) {
            return p && p->kind == NodeKind::ParamList;
        });
        if (!c.is_template || list == parts.end()) return nullptr;
        Node signature;
        signature.kind = NodeKind::FunctionType;
        signature.children.push_back(deep_copy(**list));
        SubstitutionResult sub = substitute(signature, c.mapping, c.pack_mapping, st.target_info());
        if (!sub.ok || !sub.tree || sub.tree->children.empty()) return nullptr;
        substituted_params.push_back(std::move(sub.tree));
        const Node* const params = substituted_params.back()->children[0].get();
        const bool one_each = params && params->children.size() >= args.size()
            && std::all_of(params->children.begin(), params->children.end(), [](const NodePtr& p) {
                   return p && p->kind == NodeKind::ParamDecl && !p->is_pack && !p->children.empty()
                       && p->children[0] && p->children[0]->kind != NodeKind::PackExpansion;
               });
        return one_each ? params : nullptr;
    };
    // `{p}` for a parameter that is no class is converted as `p` is ([over.ics.list]/9.1, [dcl.init.list]/3.9). For
    // what is or becomes a pointer that says more than the rank: which qualifiers of the pointee are added.
    std::vector<NodePtr> braced_types(args.size());
    const auto one_pointer_in_braces = [&](std::size_t i) -> const Node* {
        const Node* const e = args[i] && args[i]->kind == NodeKind::InitList && args[i]->children.size() == 1
            ? args[i]->children[0].get() : nullptr;
        if (!e || !rules::is_expr_kind(e->kind) || e->kind == NodeKind::InitList) return nullptr;
        if (!braced_types[i]) braced_types[i] = infer_operand_type(*e, st, scope, registry);
        const Node* const core = braced_types[i] ? list_type_core(braced_types[i].get(), st, scope, registry) : nullptr;
        return core && (core->kind == NodeKind::PointerType || core->kind == NodeKind::MemberPointerType
                        || core->kind == NodeKind::ArrayType || core->kind == NodeKind::FunctionType
                        || names_nullptr_type(*core, st, scope)) ? e : nullptr;
    };
    for (std::size_t k = 0; survivors.size() > 1 && k < survivors.size(); ++k) {
        Candidate& c = survivors[k];
        if (c.ranks.size() != args.size() + object_offset || !c.decl->ast_node) continue;
        const std::size_t pack = pack_position(*c.decl);
        const Node* const expanded = pack != SIZE_MAX ? expanded_parameters(c) : nullptr;
        if (pack != SIZE_MAX) c.pack_elements_ranked = expanded != nullptr;
        if (pack != SIZE_MAX && !expanded) continue;
        sequences[k].resize(args.size());
        for (std::size_t i = 0; i < args.size(); ++i) {
            const Node* const braced = one_pointer_in_braces(i);
            const int rank = c.ranks[i + object_offset];
            if (!args[i] || (braced ? rank < 100 || rank >= 200   // `list_argument_rank`
                                    : rank >= kRankUserConversion || !cached_arg_types[i])) {
                if (i >= pack) c.pack_elements_ranked = false;
                continue;
            }
            const Node* pt = expanded ? expanded->children[i]->children[0].get()
                                      : param_type_at_node(*c.decl->ast_node, static_cast<int>(i));
            if (pt && c.is_template && !expanded) {
                SubstitutionResult sub = substitute(*pt, c.mapping, c.pack_mapping,
                                                    st.target_info());
                pt = sub.ok ? sub.tree.get() : nullptr;
                substituted_params.push_back(std::move(sub.tree));
            }
            if (!pt) continue;
            const Node& arg = braced ? *braced : *args[i];
            const Node& type = braced ? *braced_types[i] : *cached_arg_types[i];
            sequences[k][i] = standard_sequence(arg, type, arg_category(arg, &type, st, scope), *pt, st, scope,
                                                c.decl->owning_scope);
            if (i >= pack && sequences[k][i].state != StandardSequence::State::Viable)
                c.pack_elements_ranked = false;
        }
    }

    // Of two references to one type that a list initializes: what the list makes is one, and the reference
    // decides ([over.ics.rank]/3.2.3, /3.2.6). 0 where nothing does, or a type is not read.
    const auto list_reference_order = [&](std::size_t a, std::size_t b, std::size_t i) {
        struct Referent { const Node* type = nullptr; unsigned cv = 0; bool rvalue = false; };
        const auto referent = [&](std::size_t k) {
            Referent r;
            const Candidate& c = survivors[k];
            const Scope* const home = c.decl->owning_scope;
            const Node* t = c.decl->ast_node && pack_position(*c.decl) == SIZE_MAX
                ? param_type_at_node(*c.decl->ast_node, static_cast<int>(i)) : nullptr;
            if (t && c.is_template) {
                SubstitutionResult sub = substitute(*t, c.mapping, c.pack_mapping, st.target_info());
                t = sub.ok ? sub.tree.get() : nullptr;
                substituted_params.push_back(std::move(sub.tree));
            }
            t = t ? peel_type_alias_chain(t, st, home, registry) : nullptr;
            if (!t || t->kind != NodeKind::ReferenceType || t->children.empty()) return r;
            r.rvalue = t->punct_id == PunctuatorId::LogicalAnd;
            t = t->children[0].get();
            for (int hop = 0; t && hop < 16; ++hop) {
                r.cv |= top_cv_quals(*t);
                const Node* const next = peel_type_alias_chain(ast_helpers::peel_cv(t), st, home, registry);
                if (next == t) break;
                t = next;
            }
            r.type = t;
            return r;
        };
        const Referent x = referent(a), y = referent(b);
        if (!x.type || !y.type) return 0;
        if (!one_type_in_two_scopes(*x.type, survivors[a].decl->owning_scope, *y.type,
                                    survivors[b].decl->owning_scope, st)) {
            // `{}` is an identity conversion to every type that is no class ([over.ics.list]/9.2).
            const auto no_class = [&](const Node& t, std::size_t k) {
                const Scope* const home = survivors[k].decl->owning_scope;
                return names_scalar_type(&t, st, home, /*enums=*/true) || names_nullptr_type(t, st, home);
            };
            return x.rvalue != y.rvalue && args[i]->children.empty() && no_class(*x.type, a) && no_class(*y.type, b)
                ? (x.rvalue ? -1 : 1) : 0;
        }
        if (x.rvalue != y.rvalue) {
            // `{c}` with an lvalue `c` is no rvalue where the reference binds `c` itself: to its class or
            // to a base of it ([dcl.init.list]/3.9). An `initializer_list<C>` is made of it.
            const auto& of = args[i]->children;
            const auto binds_the_element = [&] {
                const NodePtr from = infer_operand_type(*of[0], st, scope, registry);
                if (!from) return true;
                const Node& type = strip_const(from->kind == NodeKind::ReferenceType && !from->children.empty()
                                                   ? *from->children[0] : *from);
                const Scope* const home = survivors[a].decl->owning_scope;
                const auto class_of = [&](const Node& t, const Scope* in) {
                    const Declaration* const d = class_decl_for_type(t, st, in, registry);
                    return d && d->ast_node && d->ast_node->kind != NodeKind::EnumDecl ? d : nullptr;
                };
                const Declaration* const source = class_of(type, scope);
                const Declaration* const target = class_of(*x.type, home);
                if (target) return source && (source == target || class_derives(source, target, st));
                const Node* const core = peel_type_alias_chain(&type, st, scope, registry);
                return source || !core || core->kind != NodeKind::BuiltinType || x.type->kind != NodeKind::BuiltinType
                    || one_type_in_two_scopes(*core, scope, *x.type, home, st);
            };
            const bool rvalue = of.size() != 1 || !of[0] || of[0]->kind == NodeKind::InitList
                || value_category::is_rvalue_expr_shape_proven(*of[0]) || !binds_the_element();
            return !rvalue ? 0 : x.rvalue ? -1 : 1;
        }
        return x.cv == y.cv ? 0 : (x.cv & ~y.cv) == 0 ? -1 : (y.cv & ~x.cv) == 0 ? 1 : 0;
    };

    // Of two parameters that are a std::initializer_list, the one whose elements the clauses convert to better: the
    // conversion of a list is the worst of its elements' ([over.ics.list]/6).
    const auto list_element_order = [&](std::size_t a, std::size_t b, std::size_t i) {
        const auto element_of = [&](std::size_t k) -> const Node* {
            const Candidate& c = survivors[k];
            const Node* t = c.decl->ast_node && pack_position(*c.decl) == SIZE_MAX
                ? param_type_at_node(*c.decl->ast_node, static_cast<int>(i)) : nullptr;
            if (t && c.is_template) {
                SubstitutionResult sub = substitute(*t, c.mapping, c.pack_mapping, st.target_info());
                t = sub.ok ? sub.tree.get() : nullptr;
                substituted_params.push_back(std::move(sub.tree));
            }
            const Node* const core = t ? list_type_core(t, st, c.decl->owning_scope, registry) : nullptr;
            return core ? initializer_list_element(*core, st, c.decl->owning_scope, registry) : nullptr;
        };
        const Node* const x = args[i]->children.empty() ? nullptr : element_of(a);
        const Node* const y = x ? element_of(b) : nullptr;
        if (!y) return 0;
        int order = 0;
        bool agreed = true;
        StandardSequence worst_to_x, worst_to_y;
        for (const NodePtr& clause : args[i]->children) {
            const NodePtr type = clause && clause->kind != NodeKind::InitList && clause->kind != NodeKind::PackExpansion
                ? infer_operand_type(*clause, st, scope, registry) : nullptr;
            if (!type) return 0;
            const refbind::Category category = arg_category(*clause, type.get(), st, scope);
            StandardSequence to_x = standard_sequence(*clause, *type, category, *x, st, scope, survivors[a].decl->owning_scope);
            StandardSequence to_y = standard_sequence(*clause, *type, category, *y, st, scope, survivors[b].decl->owning_scope);
            if (to_x.state != StandardSequence::State::Viable || to_y.state != StandardSequence::State::Viable) return 0;
            const int one = compare_standard_sequences(to_x, to_y, st);
            const bool first = clause == args[i]->children.front();
            agreed = agreed && (first || one == order);
            order = one;
            // (Which of two arithmetic conversions the sub-rank prefers says nothing of two clauses.)
            if (to_x.rank >= kRankPromotion) to_x.rank -= to_x.rank % 10;
            if (to_y.rank >= kRankPromotion) to_y.rank -= to_y.rank % 10;
            if (first || compare_standard_sequences(worst_to_x, to_x, st) < 0) worst_to_x = to_x;
            if (first || compare_standard_sequences(worst_to_y, to_y, st) < 0) worst_to_y = to_y;
        }
        return agreed ? order : compare_standard_sequences(worst_to_x, worst_to_y, st);
    };

    // Compare each argument once, including qualification and reference
    // binding tie-breaks. A benefit at one position cannot cancel a loss
    // at another; only undominated candidates reach template tie-breaks.
    auto compare_ics = [&](std::size_t a, std::size_t b, std::size_t pos) {
        int x = survivors[a].ranks[pos], y = survivors[b].ranks[pos];
        if (x == kNoObjectIcs || y == kNoObjectIcs) return 0;
        // That an rvalue object binds `const &` is worse beside `const &&` alone: a member without a
        // ref-qualifier is not compared by it ([over.ics.rank]/3.2.3).
        if (pos < object_offset
            && (member_ref_qual(survivors[a].decl) == MemberRefQual::None
                || member_ref_qual(survivors[b].decl) == MemberRefQual::None)) {
            x -= x % kRankCvAdjust;
            y -= y % kRankCvAdjust;
        }
        const int old_order = x == y ? 0 : (x < y ? -1 : 1);
        const bool read_whole = pos >= object_offset && !sequences[a].empty() && !sequences[b].empty()
            && sequences[a][pos - object_offset].state == StandardSequence::State::Viable
            && sequences[b][pos - object_offset].state == StandardSequence::State::Viable;
        if (pos >= object_offset && args[pos - object_offset] && !read_whole
            && args[pos - object_offset]->kind == NodeKind::InitList) {
            if (const int order = list_reference_order(a, b, pos - object_offset)) {
                if (order != old_order) reference_comparison_refined = true;
                return order;
            }
            // Otherwise that a parameter is a reference decides nothing, nor do the qualifiers of its type.
            const auto of_the_value = [](int list_rank) {
                const int rank = list_rank % 100;   // `list_argument_rank`
                return list_rank - (rank < kRankPromotion ? rank : rank % kRankCvAdjust);
            };
            x = of_the_value(x);
            y = of_the_value(y);
            if (const int order = x == y ? list_element_order(a, b, pos - object_offset) : 0) {
                reference_comparison_refined = true;
                return order;
            }
        }
        if (read_whole) {
            const StandardSequence& sa = sequences[a][pos - object_offset];
            const StandardSequence& sb = sequences[b][pos - object_offset];
            const int order = compare_standard_sequences(sa, sb, st);
            if (order != old_order || (order == 0 && !same_parameter(sa, sb, st)))
                reference_comparison_refined = true;
            return order;
        }
        // #2654 — two conversions of the argument's class to two
        // different classes: the nearer one is better
        // ([over.ics.rank]/4.4.3-4.4.6), and two classes neither of which
        // derives from the other are indistinguishable (#1465: `g(const
        // B1&)` / `g(B2&)` for a `D : B1, B2` is ambiguous). The cv tick
        // of [over.ics.rank]/3.2.6 compares two bindings to ONE type only.
        if (!base_conversions[a].empty() && !base_conversions[b].empty()) {
            const BaseConversion& ca = base_conversions[a][pos];
            const BaseConversion& cb = base_conversions[b][pos];
            if (ca.to && cb.to && ca.from == cb.from && ca.member == cb.member
                && ca.to != cb.to) {
                int order = 0;
                if (ca.member ? class_derives(cb.to, ca.to, st) : class_derives(ca.to, cb.to, st))
                    order = -1;
                else if (ca.member ? class_derives(ca.to, cb.to, st)
                                   : class_derives(cb.to, ca.to, st))
                    order = 1;
                if (order != 0) {
                    if (order != old_order) reference_comparison_refined = true;
                    return order;
                }
                // Unrelated classes: /4.4 distinguishes nothing, so the
                // comparison goes on to /3.2.3 — an rvalue reference
                // bound to an rvalue beats an lvalue reference (`f(const
                // B1&)` / `f(B2&&)` for a `D()`) — but not to the cv and
                // identity tie-breaks, which compare bindings to one type.
                if (pos >= object_offset && !binds[a].empty() && !binds[b].empty()) {
                    const int ar = binds[a][pos - object_offset];
                    const int br = binds[b][pos - object_offset];
                    if (ar && br && ar != br) {
                        reference_comparison_refined = true;
                        return ar > br ? -1 : 1;
                    }
                }
                // /3.2.3 applies only between an rvalue and an lvalue
                // reference binding. Any other pair is decided here: the
                // two sequences are indistinguishable.
                const bool rref_vs_lref = ca.ref && cb.ref && ca.ref != cb.ref;
                if (!rref_vs_lref) {
                    reference_comparison_refined = true;
                    return 0;
                }
                // The rvalue the `binds` reader does not prove (`D()`):
                // the argument's own category, as reference binding reads
                // it. Only a PROVEN category decides; an unknown one (a
                // conditional, a comma) keeps the comparison below, as it
                // ran before #2654, rather than reading a false tie.
                if (ca.category_known && cb.category_known) {
                    reference_comparison_refined = true;
                    if (ca.rvalue_arg) return ca.ref > cb.ref ? -1 : 1;
                    return 0;
                }
            }
        }
        // [over.ics.rank]/3.2.5: of two conversions to a member of one class
        // the one that adds fewer qualifiers is better, whatever references
        // bind the results (g++ and clang compare this before /3.2.3).
        if (!base_conversions[a].empty() && !base_conversions[b].empty()) {
            const BaseConversion& ca = base_conversions[a][pos];
            const BaseConversion& cb = base_conversions[b][pos];
            if (ca.member && cb.member && ca.to && ca.to == cb.to && ca.from == cb.from
                && ca.member_cv != cb.member_cv) {
                reference_comparison_refined = true;
                if ((ca.member_cv & ~cb.member_cv) == 0) return -1;
                if ((cb.member_cv & ~ca.member_cv) == 0) return 1;
                return 0;
            }
        }
        const bool both_user = x == kRankUserConversion && y == kRankUserConversion;
        if (both_user) {
            const UserSequence& as = user_sequences[a][pos];
            const UserSequence& bs = user_sequences[b][pos];
            // [over.ics.rank]/3.3: different user conversions cannot be
            // ordered by the reference binding of their result.
            // An ambiguous one is no better and no worse than another.
            if ((!as.conversion && !as.ambiguous) || (!bs.conversion && !bs.ambiguous)) return 0;
            reference_comparison_refined = true;
            if (as.ambiguous || bs.ambiguous) return 0;
            if (as.conversion != bs.conversion || as.specialization != bs.specialization) return 0;
            if (as.second.state == StandardSequence::State::Viable
                && bs.second.state == StandardSequence::State::Viable)
                return compare_standard_sequences(as.second, bs.second, st);
            // Preserve exact-match qualification refinements; numerical
            // conversion sub-bands still belong to a single standard rank.
            const Scope* result_scope = as.conversion->owning_scope;
            const Node* result = as.result_type
                ? list_type_core(as.result_type.get(), st, result_scope, registry) : nullptr;
            const bool numeric = result && (result->kind == NodeKind::BuiltinType
                || enum_decl_of_type_node(result, true, st, result_scope));
            x = numeric && as.second_rank >= kRankPromotion
                ? (as.second_rank / 10) * 10 : as.second_rank;
            y = numeric && bs.second_rank >= kRankPromotion
                ? (bs.second_rank / 10) * 10 : bs.second_rank;
            if (as.target_class && bs.target_class && as.target_class != bs.target_class) {
                if (semantics::derived_to_base_convertible(as.target_class, bs.target_class)) return -1;
                if (semantics::derived_to_base_convertible(bs.target_class, as.target_class)) return 1;
            }
            // Slicing to B and binding const B& from the same D result
            // have indistinguishable derived-to-base sequences. The cv
            // preference only compares two reference bindings to B.
            if (as.target_class && as.target_class == bs.target_class
                && as.target_reference != bs.target_reference
                && x >= kRankConversion && x < kRankUserConversion
                && y >= kRankConversion && y < kRankUserConversion)
                x = y = kRankConversion;
        }
        if (object && pos == 0) {
            const Declaration* ad = survivors[a].decl;
            const Declaration* bd = survivors[b].decl;
            const unsigned aq = (ad->is_const_method ? 1u : 0u)
                | (ad->ast_node && ad->ast_node->is_volatile_method ? 2u : 0u);
            const unsigned bq = (bd->is_const_method ? 1u : 0u)
                | (bd->ast_node && bd->ast_node->is_volatile_method ? 2u : 0u);
            if (aq != bq && (aq & ~bq) && (bq & ~aq)) {
                reference_comparison_refined = true;
                const auto ar = member_ref_qual(ad), br = member_ref_qual(bd);
                if (object->is_rvalue && ar != br
                    && ar != MemberRefQual::None && br != MemberRefQual::None)
                    return ar == MemberRefQual::Rvalue ? -1 : 1;
                return 0;
            }
        }
        const bool ax = !identity_refs[a].empty() && identity_refs[a][pos]
            && (both_user || survivors[a].ranks[pos] != kRankUserConversion);
        const bool bx = !identity_refs[b].empty() && identity_refs[b][pos]
            && (both_user || survivors[b].ranks[pos] != kRankUserConversion);
        if (ax && bx) {
            const unsigned aq = reference_quals[a][pos], bq = reference_quals[b][pos];
            x = y = kRankExact;
            if (aq != bq) {
                // #2367: const and volatile are incomparable sets.
                // An unchanged numerical tie must still retain the
                // ambiguity instead of the legacy declaration-order pick.
                if ((aq & ~bq) && (bq & ~aq)) reference_comparison_refined = true;
                if ((aq & ~bq) == 0) y = kRankCvAdjust;
                if ((bq & ~aq) == 0) x = kRankCvAdjust;
            }
        } else {
            const int ap = parameter_bindings[a].empty() ? 0 : parameter_bindings[a][pos];
            const int bp = parameter_bindings[b].empty() ? 0 : parameter_bindings[b][pos];
            if (ax && (bp == 1 || bp == 3 || bp == 4)) x = kRankExact;
            if (bx && (ap == 1 || ap == 3 || ap == 4)) y = kRankExact;
        }
        const int normalized_order = x == y ? 0 : (x < y ? -1 : 1);
        if (normalized_order != old_order) reference_comparison_refined = true;
        if (x != y) return normalized_order;
        if (pos >= object_offset && args[pos - object_offset]
            && args[pos - object_offset]->kind == NodeKind::InitList) {
            // [over.ics.rank]/3.1.2: of two arrays of one element type, the one with
            // fewer elements for the list to initialize.
            const auto array_of = [&](std::size_t k) -> const Node* {
                const Declaration& d = *survivors[k].decl;
                const Node* const pt = d.is_template ? nullptr
                    : param_type_at(d, static_cast<int>(pos - object_offset));
                const Node* const core = pt ? list_type_core(pt, st, d.owning_scope, registry) : nullptr;
                return core && core->kind == NodeKind::ArrayType && core->children.size() > 1
                    && core->children[0] && core->children[1] ? core : nullptr;
            };
            const Node* const at = array_of(a);
            const Node* const bt = at ? array_of(b) : nullptr;
            const auto an = bt ? semantics::nttp_value(*at->children[1], st.target_info()) : std::nullopt;
            const auto bn = bt ? semantics::nttp_value(*bt->children[1], st.target_info()) : std::nullopt;
            if (an && bn && *an != *bn && types_equal(*at->children[0], *bt->children[0]))
                return *an < *bn ? -1 : 1;
        }
        if (pos >= object_offset && !binds[a].empty() && !binds[b].empty()) {
            const int ar = binds[a][pos - object_offset];
            const int br = binds[b][pos - object_offset];
            if (ar && br && ar != br) return ar > br ? -1 : 1;
        }
        return 0;
    };
    auto conv_dominates = [&](std::size_t a, std::size_t b) {
        if (survivors[a].ranks.size() != survivors[b].ranks.size()
            || survivors[a].ranks.empty()) return false;
        bool better = false;
        for (std::size_t pos = 0; pos < survivors[a].ranks.size(); ++pos) {
            const int order = compare_ics(a, b, pos);
            if (order > 0) return false;
            better |= order < 0;
        }
        return better;
    };
    std::vector<std::size_t> maximal;
    for (std::size_t i = 0; i < survivors.size(); ++i) {
        bool dominated = false;
        for (std::size_t j = 0; j < survivors.size(); ++j) {
            if (i != j && conv_dominates(j, i)) { dominated = true; break; }
        }
        if (!dominated) maximal.push_back(i);
    }
    // Namespace unions can prove two different entities tied even when
    // same-namespace redeclarations have not yet been fully normalized.
    // The latter alone are not evidence of an ambiguous call (#2233).
    bool distinct_namespace_tie = false;
    if (namespace_ambiguity_only) {
        for (std::size_t a = 0; a + 1 < maximal.size(); ++a)
            for (std::size_t b = a + 1; b < maximal.size(); ++b)
                distinct_namespace_tie |= distinct_function_namespaces(
                    survivors[maximal[a]].decl, survivors[maximal[b]].decl,
                    &st.target_info());
        if (probe) probe->namespace_ambiguity = distinct_namespace_tie;
    }
    for (std::size_t a = 0; a + 1 < maximal.size(); ++a) {
        for (std::size_t b = a + 1; b < maximal.size(); ++b) {
            const auto& ra = survivors[maximal[a]].ranks;
            const auto& rb = survivors[maximal[b]].ranks;
            if (ra.size() != rb.size()) continue;
            for (std::size_t pos = 0; pos < ra.size(); ++pos) {
                if (compare_ics(maximal[a], maximal[b], pos) != 0) {
                    if (probe) {
                        probe->ambiguous = true;
                        probe->reference_ambiguity = reference_comparison_refined;
                    }
                    return none;
                }
            }
        }
    }
    // The better of two conversions is no order: `f(const X&)` loses to `template <class T> f(T&)`, this
    // to `template <class T> f(Bx<T>)`, and this, a template, to the first. The best function is better than
    // each of the others ([over.match.best.general]/3), those that lost to a third one included.
    std::vector<char> loses_to_a_dropped_one;
    for (std::size_t i : maximal) {
        const auto beats = [&](std::size_t j) {
            const Declaration &d = *survivors[j].decl, &m = *survivors[i].decl;
            if (survivors[j].ranks.size() != survivors[i].ranks.size() || d.is_specialization
                || (!survivors[i].is_template && !m.is_specialization)) return false;
            for (std::size_t pos = 0; pos < survivors[i].ranks.size(); ++pos)
                if (compare_ics(j, i, pos) != 0) return false;
            if (!survivors[j].is_template) return true;
            if (!survivors[i].is_template || !d.template_decl_node || !m.template_decl_node) return false;
            const auto more_specialized = [&](const Declaration& x, const Declaration& y) {
                return is_more_specialized(*x.template_decl_node, *y.template_decl_node, st.target_info(),
                                           static_cast<std::size_t>(n_args),
                                           survivors[i].pack_elements_ranked && survivors[j].pack_elements_ranked);
            };
            return more_specialized(d, m)
                || (!more_specialized(m, d) && templates_have_other_parameters(m, d, st.target_info()));
        };
        bool loses = false;
        for (std::size_t j = 0; maximal.size() < survivors.size() && !loses && j < survivors.size(); ++j)
            loses = std::find(maximal.begin(), maximal.end(), j) == maximal.end() && beats(j);
        loses_to_a_dropped_one.push_back(loses);
    }
    std::vector<Candidate> maximal_candidates;
    for (std::size_t k : maximal) maximal_candidates.push_back(std::move(survivors[k]));
    survivors = std::move(maximal_candidates);

    // Partition best-rank survivors. Order of preference:
    //   1) user-written concrete decl (highest priority).
    //   2) instantiated specialization concrete decl.
    //   3) raw template — to be materialised by the caller.
    // The user-written-vs-specialization preference mirrors
    // slice-7's behaviour. Templates participate as a third tier so
    // that an explicit non-template overload wins ties cleanly.
    std::vector<std::size_t> user_written;
    std::vector<std::size_t> specializations;
    std::vector<std::size_t> templates;
    for (std::size_t i = 0; i < survivors.size(); ++i) {
        if (survivors[i].is_template) templates.push_back(i);
        else if (survivors[i].decl->is_specialization) specializations.push_back(i);
        else user_written.push_back(i);
    }

    // The best one with an ambiguous conversion makes the call ill-formed.
    auto refused = [&](const Candidate& c) {
        if (c.ambiguous_conversion && probe) probe->ambiguous = true;
        return c.ambiguous_conversion;
    };
    auto make_concrete = [&](const Candidate& c) {
        PickResult r;
        if (!refused(c)) r.concrete = c.decl;
        return r;
    };
    auto make_template = [&](Candidate& c) {
        PickResult r;
        if (refused(c)) return r;
        r.template_decl = c.decl;
        r.template_mapping = std::move(c.mapping);
        r.template_pack_mapping = std::move(c.pack_mapping);
        r.mapping_storage = std::move(c.storage);
        return r;
    };

    if (user_written.size() == 1) {
        return make_concrete(survivors[user_written.front()]);
    }
    if (user_written.size() > 1) {
        // #1124 — the same constraint tie-break tier 5 already runs
        // for templates, for NON-template candidates: two members of
        // a class-template instance can have the identical signature
        // and differ only in their (already substituted)
        // requires-clause, and [temp.constr.order] makes the more
        // constrained one the winner. Unconstrained candidates carry
        // an empty `associated_constraints()`, which `is_more_constrained`
        // reads as the empty atom set, so "constrained beats
        // unconstrained" needs no special case. No unique dominator
        // → fall through to the existing tiers, i.e. unchanged.
        const SubstitutionMap kNoMap;
        const SubstitutionPackMap kNoPacks;
        std::size_t cwinner = SIZE_MAX;
        for (std::size_t a : user_written) {
            bool dominates_all_others = true;
            for (std::size_t b : user_written) {
                if (a == b) continue;
                if (!is_more_constrained(survivors[a].decl->associated_constraints(),
                                         kNoMap, kNoPacks,
                                         survivors[b].decl->associated_constraints(),
                                         kNoMap, kNoPacks, st, scope)) {
                    dominates_all_others = false;
                    break;
                }
            }
            if (dominates_all_others) {
                if (cwinner != SIZE_MAX) { cwinner = SIZE_MAX; break; }
                cwinner = a;
            }
        }
        if (cwinner != SIZE_MAX) {
            return make_concrete(survivors[cwinner]);
        }
        if ((reference_comparison_refined || report_equal_sequences) && probe) {
            bool unconstrained = true;
            for (std::size_t k : user_written)
                unconstrained &= !survivors[k].decl->associated_constraints();
            if (unconstrained && (reference_comparison_refined
                || !namespace_ambiguity_only || distinct_namespace_tie)) {
                probe->ambiguous = true;
                probe->reference_ambiguity = reference_comparison_refined;
                return none;
            }
        }
    }
    // B2 (#1855 H3) — an already-materialised instance is not a
    // candidate of its own ([temp.over]/1: the candidate is the
    // template's specialization, ranked AS that template). So it may
    // not short-cut partial ordering: when a template that ties with it
    // is more specialized for this call than the instance's own
    // primary, the instance stands aside and the template tier below
    // decides. `f(p, 3)` instantiating `f<int*&>(T&&, int = 0)` must
    // not then capture a later `f(p)` that `f(T*)` wins.
    // Each instance is judged alone, so two earlier calls that left an
    // instance of EACH template behind keep only the one whose primary
    // nothing outranks.
    if (user_written.empty() && !specializations.empty()
        && !templates.empty()) {
        auto outranked = [&](std::size_t si) {
            // Only an IMPLICIT instance left behind by an earlier call
            // stands aside. When the instance's primary has a
            // user-written explicit specialization, the instance may BE
            // that specialization's body (`template<> int f<int>(int*)`
            // materialised through the primary), and the primary it is
            // filed under is the FIRST arity-matching template, not the
            // one its signature specializes (scope_builder.cpp
            // "pragmatic placeholder") — so judging it by that primary
            // would drop the user's body. Such an instance keeps the
            // old tier.
            const Declaration* prim = survivors[si].decl->specialization_of;
            if (prim && !st.specializations_of(prim).empty()) return false;
            const Node* prim_td = prim ? prim->template_decl_node.get() : nullptr;
            if (!prim_td) return false;
            for (std::size_t t : templates) {
                const Node* td_t = survivors[t].decl->template_decl_node;
                if (!td_t || td_t == prim_td) continue;
                if (is_more_specialized(*td_t, *prim_td, st.target_info(),
                                        static_cast<std::size_t>(n_args),
                                        survivors[t].pack_elements_ranked)) {
                    return true;
                }
            }
            return false;
        };
        std::vector<std::size_t> kept;
        for (std::size_t si : specializations) {
            if (!outranked(si)) kept.push_back(si);
        }
        specializations = std::move(kept);
    }
    const auto is_beaten = [&](std::size_t i) {
        if (loses_to_a_dropped_one[i] && probe) probe->ambiguous = true;
        return loses_to_a_dropped_one[i] != 0;
    };
    if (user_written.empty() && specializations.size() == 1) {
        if (is_beaten(specializations.front())) return none;
        return make_concrete(survivors[specializations.front()]);
    }
    if (user_written.empty() && specializations.empty()) {
        if (templates.size() == 1) {
            if (is_beaten(templates.front())) return none;
            return make_template(survivors[templates.front()]);
        }
        if (templates.size() > 1) {
            // Partial-ordering tie-break ([temp.func.order]): pick the
            // unique most-specialised template. Iterate looking for an
            // index `i` such that for every other index `j`,
            // `is_more_specialized(template_i, template_j, st.target_info())` holds.
            // If exactly one such index exists → winner. Otherwise
            // truly ambiguous; leave unresolved.
            std::size_t winner = SIZE_MAX;
            for (std::size_t a : templates) {
                const Node* td_a = survivors[a].decl->template_decl_node;
                if (!td_a) continue;
                bool dominates_all_others = true;
                for (std::size_t b : templates) {
                    if (a == b) continue;
                    const Node* td_b = survivors[b].decl->template_decl_node;
                    // B2 — order on the parameters the call has
                    // arguments for ([temp.deduct.partial]/3.1);
                    // `n_args` excludes the object of a member call.
                    if (!td_b
                        || !is_more_specialized(
                               *td_a, *td_b, st.target_info(),
                               static_cast<std::size_t>(n_args),
                               survivors[a].pack_elements_ranked && survivors[b].pack_elements_ranked)) {
                        dominates_all_others = false;
                        break;
                    }
                }
                if (dominates_all_others) {
                    if (winner != SIZE_MAX) {
                        // Two templates each dominate everyone else —
                        // impossible per strict ordering, but bail
                        // defensively to keep the picker total.
                        return none;
                    }
                    winner = a;
                }
            }
            if (winner != SIZE_MAX) {
                if (is_beaten(winner)) return none;
                return make_template(survivors[winner]);
            }
            // Tier 5 — constraint-based tie-break. Patterns are
            // equally specialised; consult constraints. A candidate
            // wins if its atomic-conjunct set is a strict superset of
            // every other candidate's. "Constrained beats
            // unconstrained" falls out for free because the latter's
            // atom set is empty.
            const auto may_order = [&](std::size_t a, std::size_t b) {
                const Node* const td_a = survivors[a].decl->template_decl_node;
                const Node* const td_b = survivors[b].decl->template_decl_node;
                return !td_a || !td_b || (constraints_may_order(*td_a, *td_b)
                    && !templates_have_other_parameters(*survivors[a].decl, *survivors[b].decl, st.target_info()));
            };
            const auto parameters = [&](std::size_t i) {
                const Node* const td = survivors[i].decl->template_decl_node;
                return td && !td->children.empty() ? td->children[0].get() : nullptr;
            };
            const auto more_specialized = [&](std::size_t a, std::size_t b) {
                const Node* const td_a = survivors[a].decl->template_decl_node;
                const Node* const td_b = survivors[b].decl->template_decl_node;
                return td_a && td_b
                    && is_more_specialized(*td_a, *td_b, st.target_info(), static_cast<std::size_t>(n_args),
                                           survivors[a].pack_elements_ranked && survivors[b].pack_elements_ranked);
            };
            std::size_t cwinner = SIZE_MAX;
            for (std::size_t a : templates) {
                bool dominates_all_others = true;
                for (std::size_t b : templates) {
                    // Of three, one may lose by its parameters and one by its constraint.
                    if (a == b || (templates.size() > 2 && more_specialized(a, b))) continue;
                    if (!may_order(a, b) || !is_more_constrained(
                            survivors[a].decl->associated_constraints(),
                            survivors[a].mapping, survivors[a].pack_mapping,
                            survivors[b].decl->associated_constraints(),
                            survivors[b].mapping, survivors[b].pack_mapping,
                            st, scope, parameters(a), parameters(b))) {
                        dominates_all_others = false;
                        break;
                    }
                }
                if (dominates_all_others) {
                    if (cwinner != SIZE_MAX) return none;
                    cwinner = a;
                }
            }
            if (cwinner != SIZE_MAX) {
                if (is_beaten(cwinner)) return none;
                return make_template(survivors[cwinner]);
            }
            // refbind S2 — no tie-break decided and partial ordering
            // PROVED every pair of the tied templates equivalent (each
            // at least as specialised as the other, no /11 pack rule):
            // the call is ambiguous ([over.match.best]/2), not merely
            // undecided. Said so on the probe — the member-call path
            // diagnoses it like a crossing pair instead of leaving the
            // call to the IR's name-based re-pick, which may run a
            // candidate the ranker refused (`x.g(d)` with `g(U)`,
            // `g(U&&)` and a non-viable `g(P&&)` ran `g(P&&)`). Only
            // templates without constraints, or that these do not order:
            // a constraint pair the subsumption reader cannot order is
            // not a proof.
            // A fold expression is an atom here, and may be ordered as what it expands to.
            const auto constraints_are_read = [&](std::size_t i) {
                std::function<bool(const Node&)> folds = [&](const Node& n) {
                    return n.kind == NodeKind::FoldExpr || n.kind == NodeKind::PackExpansion
                        || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && folds(*c); });
                };
                const AssociatedConstraints c = survivors[i].decl->associated_constraints();
                return !(c.head && folds(*c.head)) && !(c.trailing && folds(*c.trailing));
            };
            bool proved_tie = probe != nullptr;
            for (std::size_t a : templates) {
                if (!proved_tie) break;
                const Declaration* da = survivors[a].decl;
                if (!da->template_decl_node) {
                    proved_tie = false;
                    break;
                }
                for (std::size_t b : templates) {
                    if (b <= a) continue;
                    const Node* td_b = survivors[b].decl->template_decl_node;
                    const bool constrained = da->associated_constraints()
                        || survivors[b].decl->associated_constraints();
                    if (!td_b || (constrained && may_order(a, b) && !(constraints_are_read(a) && constraints_are_read(b)))
                        || !partial_order_equivalent(
                                     *da->template_decl_node, *td_b, st.target_info(),
                                     static_cast<std::size_t>(n_args))) {
                        proved_tie = false;
                        break;
                    }
                }
            }
            if (proved_tie) {
                probe->ambiguous = true;
                for (std::size_t t : templates) probe->tied_templates.push_back(survivors[t].decl);
            }
        }
    }
    return none;
}

// Filter a raw lookup result to function decls, deduplicating by
// `ast_node` (slice-5 dedup that handles slice-4 mangled-name +
// bare-name alias pairs).
// True when a function-decl carries a body. Forward declarations
// (`template<…> T f(…);`) have FuncDecl ast_node kind; definitions
// (`template<…> T f(…) { body }`) have FuncDef. Used to dedupe
// same-signature template redeclarations against their body-bearing
// sibling.
bool function_has_body(const Declaration* d) {
    if (!d || !d->ast_node) return false;
    return d->ast_node->kind == NodeKind::FuncDef;
}

// Map each of a template's parameter names to its positional index
// (`T`→0, `U`→1, …). Empty for non-templates. Lets the redeclaration
// compare treat two templates that differ only in parameter spelling
// (`operator==(Box<T>&,…)` vs the friend's `operator==(Box<U>&,…)`)
// as the same signature — alpha-equivalence.
std::unordered_map<std::string_view, int> tparam_index_map(
    const Declaration* d) {
    std::unordered_map<std::string_view, int> m;
    if (!d || !d->template_decl_node) return m;
    const Node& td = *d->template_decl_node;
    if (td.children.empty() || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) return m;
    int idx = 0;
    for (const auto& p : td.children[0]->children) {
        if (!p) continue;
        std::string_view nm;
        if (p->kind == NodeKind::TemplateTypeParam
            && !p->children.empty()
            && p->children[0]
            && p->children[0]->kind == NodeKind::NameRef) {
            nm = p->children[0]->text;
        } else if (p->kind == NodeKind::TemplateNonTypeParam
                   && p->children.size() >= 2
                   && p->children[1]
                   && p->children[1]->kind == NodeKind::NameRef) {
            nm = p->children[1]->text;
        }
        if (!nm.empty()) m[nm] = idx;
        ++idx;
    }
    return m;
}

// Structural type compare where a NameRef naming a template parameter
// of `a` is equal to a NameRef naming a template parameter of `b` when
// they share the same POSITIONAL index — i.e. compare modulo
// template-parameter renaming. Falls back to `types_equal`'s textual
// rule for every non-tparam node, so concrete type names
// (`int`, `Box`) still compare by spelling. The maps are empty for
// non-templates, in which case this degrades to exact `types_equal`.
bool types_equal_modulo_tparams(
    const Node& a, const Node& b,
    const std::unordered_map<std::string_view, int>& ma,
    const std::unordered_map<std::string_view, int>& mb) {
    if (a.kind == NodeKind::NameRef && b.kind == NodeKind::NameRef) {
        auto ia = ma.find(a.text);
        auto ib = mb.find(b.text);
        const bool a_is_tp = ia != ma.end();
        const bool b_is_tp = ib != mb.end();
        if (a_is_tp || b_is_tp) {
            // Both must be template params at the same index. A tparam
            // can't be equal to a concrete name (`T` vs `int`).
            return a_is_tp && b_is_tp && ia->second == ib->second;
        }
    }
    if (a.kind != b.kind) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.text != b.text) return false;
    if (a.kind == NodeKind::BuiltinType
            ? builtin_identity_modifiers(a.keyword_id, a.type_modifiers)
                  != builtin_identity_modifiers(b.keyword_id, b.type_modifiers)
            : a.type_modifiers != b.type_modifiers) {
        return false;
    }
    if (a.kind == NodeKind::IntegerLit && a.int_value != b.int_value) {
        return false;
    }
    if (a.kind == NodeKind::FloatLit && !semantics::same_float_literal_value(a, b)) {
        return false;   // #2300 T5: the exact value, the soft stamp included
    }
    if (a.kind == NodeKind::FunctionType
        && a.is_noexcept != b.is_noexcept) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (!a.children[i] || !b.children[i]) {
            if (a.children[i] != b.children[i]) return false;
            continue;
        }
        if (!types_equal_modulo_tparams(*a.children[i], *b.children[i],
                                         ma, mb)) {
            return false;
        }
    }
    return true;
}

namespace {

// True when two templates have positionally-matching parameter KINDS
// (type-param vs non-type-param vs pack). Distinguishes
// `get<size_t I, T1, T2>` from `get<class T, class U, class V>` — both
// take a `pair<.,.>&` whose arg-shapes are alpha-equivalent, but they
// are DIFFERENT overloads (by-index vs by-type). A non-template's map
// is empty; two non-templates trivially match.
bool tparam_kinds_match(const Declaration* a, const Declaration* b) {
    auto kinds = [](const Declaration* d, std::vector<int>& out) {
        if (!d || !d->template_decl_node) return;
        const Node& td = *d->template_decl_node;
        if (td.children.empty() || !td.children[0]
            || td.children[0]->kind != NodeKind::TemplateParamList) return;
        for (const auto& p : td.children[0]->children) {
            if (!p) continue;
            // Encode kind + pack-ness as a small int.
            int k = static_cast<int>(p->kind) * 2 + (p->is_pack ? 1 : 0);
            out.push_back(k);
        }
    };
    std::vector<int> ka, kb;
    kinds(a, ka);
    kinds(b, kb);
    return ka == kb;
}

// Structurally compare two function templates' SIGNATURES (template-
// param kinds, return type, and parameter-type list) modulo template-
// parameter renaming. Used by the redeclaration dedupe — a forward
// declaration + its definition, or a friend declaration + its out-of-
// line definition, share a signature and must collapse to one
// candidate. Distinct overloads that merely share a param-shape
// (`get` by-index vs by-type) are kept apart by the param-kind and
// return-type checks.
// #2954 r2 — a parameter's type as the parameter-type-list holds it
// ([dcl.fct]/5: top-level cv dropped), with every plain alias that names
// the WHOLE type hopped through its own pin (`value_category::
// alias_hop_through_pin`, never a by-name lookup) and the top-level cv
// the alias carried dropped too: `using CI = const int;` makes `f(CI)`'s
// list `(int)`. Inner aliases (`const CI*`) are left to the speller.
static const Node* param_list_type_through_aliases(const Node* n) {
    for (int hop = 0; n && hop < 16; ++hop) {
        n = ast_helpers::peel_cv(n);
        const Node* target = n ? value_category::alias_hop_through_pin(n) : nullptr;
        if (!target) return n;
        n = target;
    }
    return nullptr;
}

// #2954 r2 — built from builtin types alone (cv, pointers, references),
// optionally through plain aliases (`through_aliases`; `using U =
// unsigned;`, `std::size_t`) hopped through their own pin.
static bool param_type_builtin_only(const Node* n, bool through_aliases) {
    for (int hop = 0; n && hop < 16; ++hop) {
        if (n->kind == NodeKind::BuiltinType) return true;
        if ((n->kind == NodeKind::QualifiedType || n->kind == NodeKind::PointerType
             || n->kind == NodeKind::ReferenceType) && n->children.size() == 1) {
            n = n->children[0].get();
            continue;
        }
        if (through_aliases) {
            if (const Node* target = value_category::alias_hop_through_pin(n)) {
                n = target;
                continue;
            }
        }
        return false;
    }
    return false;
}

}  // namespace

// #2954 r2 — the registry spellings of two builtin-only parameter types
// reached through aliases, top-level cv dropped: equal spellings are the
// same type, different ones different types. Null when either is not
// builtin-only or cannot be spelled.
std::optional<bool> builtin_param_types_same(const Node* a, const Node* b,
                                             const target::TargetInfo& ti) {
    const Node* ta = param_list_type_through_aliases(a);
    const Node* tb = param_list_type_through_aliases(b);
    if (!ta || !tb || !param_type_builtin_only(ta, true) || !param_type_builtin_only(tb, true))
        return std::nullopt;
    std::string sa, sb;
    if (!canonical::spell(*ta, sa, ti) || !canonical::spell(*tb, sb, ti)
        || sa.empty() || sb.empty()) return std::nullopt;
    return sa == sb;
}

namespace {

// Do `a` and `b`, types in the parameters of two function templates, provably differ where the template
// parameters are paired by position? `Bx<T>` and `U` do; a value, an alias template and a pack are no proof.
static bool never_the_same_pattern(const Node* a, const Node* b, const std::unordered_map<std::string_view, int>& ma,
                                   const std::unordered_map<std::string_view, int>& mb, const target::TargetInfo& ti) {
    const auto named = [](const Node* n) {
        for (int hop = 0; n && hop < 16; ++hop) {
            const Node* const target = value_category::alias_hop_through_pin(n);
            if (!target) break;
            n = target;
        }
        return n;
    };
    a = named(a), b = named(b);
    if (!a || !b) return false;
    enum class Is { Parameter, Class, Builtin, Pointer, Reference, Array, Unread };
    struct View { Is is; int index; const Declaration* cls; };
    const auto view = [](const Node& n, const std::unordered_map<std::string_view, int>& m) -> View {
        const Node* head = &n;
        switch (n.kind) {
        case NodeKind::PointerType: return {Is::Pointer, 0, nullptr};
        case NodeKind::ReferenceType: return {Is::Reference, 0, nullptr};
        case NodeKind::ArrayType: return {Is::Array, 0, nullptr};
        case NodeKind::BuiltinType: return {n.keyword_id == KeywordId::Auto ? Is::Unread : Is::Builtin, 0, nullptr};
        case NodeKind::NameRef:
            if (const auto it = m.find(n.text); it != m.end()) return {Is::Parameter, it->second, nullptr};
            break;
        case NodeKind::TemplateId: head = n.children.empty() ? nullptr : n.children[0].get(); break;
        case NodeKind::QualifiedName: break;
        default: return {Is::Unread, 0, nullptr};
        }
        const Declaration* d = head ? head->resolved_decl : nullptr;
        if (head && !d && head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
            d = head->children.back()->resolved_decl;
        const bool cls = scope_pred::is_class_or_enum(d)   // or a class template
            || (d && d->kind == DeclKind::Type && d->is_template && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl);
        return {cls ? Is::Class : Is::Unread, 0, d};
    };
    const Node &x = *ast_helpers::peel_cv(a), &y = *ast_helpers::peel_cv(b);
    const View v = view(x, ma), w = view(y, mb);
    if (v.is == Is::Unread || w.is == Is::Unread) return false;
    if (v.is != w.is || top_cv_quals(*a) != top_cv_quals(*b)) return true;
    const auto differs_in = [&](std::size_t i) {
        return x.children.size() > i && y.children.size() > i
            && never_the_same_pattern(x.children[i].get(), y.children[i].get(), ma, mb, ti);
    };
    switch (v.is) {
    case Is::Parameter: return v.index != w.index;
    case Is::Builtin: return builtin_param_types_same(&x, &y, ti) == false;
    case Is::Reference: return x.punct_id != y.punct_id || differs_in(0);
    case Is::Pointer: case Is::Array: return differs_in(0);
    case Is::Class: {
        if (v.cls != w.cls && (v.cls->name != w.cls->name || v.cls->owning_scope != w.cls->owning_scope)) return true;
        if (x.kind != NodeKind::TemplateId || y.kind != NodeKind::TemplateId || x.children.size() < 2 || y.children.size() < 2
            || !x.children[1] || !y.children[1] || x.children[1]->children.size() != y.children[1]->children.size()) return false;
        for (std::size_t i = 0; i < x.children[1]->children.size(); ++i)
            if (never_the_same_pattern(x.children[1]->children[i].get(), y.children[1]->children[i].get(), ma, mb, ti)) return true;
        return false;
    }
    case Is::Unread: break;
    }
    return false;
}

}  // namespace

bool templates_have_other_parameters(const Declaration& a, const Declaration& b, const target::TargetInfo& ti) {
    const auto ma = tparam_index_map(&a), mb = tparam_index_map(&b);
    for (int i = 0; i < param_count(a) && i < param_count(b); ++i) {
        const Node *p = param_type_at(a, i), *q = param_type_at(b, i);
        if (!p || !q) continue;
        p = ast_helpers::peel_cv(p), q = ast_helpers::peel_cv(q);   // [dcl.fct]/5
        if (p->kind == NodeKind::ArrayType || q->kind == NodeKind::ArrayType) continue;   // is a pointer
        if (never_the_same_pattern(p, q, ma, mb, ti)) return true;
    }
    return false;
}

namespace {

// #2985 — do two parameter types name DIFFERENT classes through the same
// spelling? `const Q&` in a hidden friend of `G` names `G::Q`
// ([class.friend]/6: lookup from the class), `const Q&` at namespace scope
// names `::Q`; the spelling compare (`types_equal_modulo_tparams`) calls
// them equal, and the forward-redeclaration collapse then dropped the
// friend as a second definition of the namespace-scope function. The two
// trees are walked in lockstep; a pair of names counts only when both are
// pinned to a class or enumeration (never an alias, a template parameter
// or an unpinned name) and the two entities are owned by different scopes
// — a forward declaration and its definition share the owning scope, so
// they are never told apart. One-sided: false = not shown distinct.
// `cls`: the class both functions are declared in, or null. In `V<size_type>`
// with a member alias `size_type` the parameters of `f(T)` and `f(size_type)`
// have one text; the name that came for `T` has the class it means.
static bool pinned_to_distinct_entities(const Node& a, const Node& b, const Scope* cls) {
    if (a.kind == NodeKind::NameRef || a.kind == NodeKind::QualifiedName) {
        auto pin = [](const Node& n) -> const Declaration* {
            const Declaration* d = n.resolved_decl;
            if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
                && n.children.back()) {
                d = n.children.back()->resolved_decl;
            }
            return d;
        };
        auto names_class = [](const Declaration* d) {
            return d && d->kind == DeclKind::Type && d->ast_node
                && (d->ast_node->kind == NodeKind::ClassDecl
                    || d->ast_node->kind == NodeKind::EnumDecl);
        };
        auto owner = [](const Declaration* d) {
            const Scope* s = d->owning_scope;
            while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
            return s;
        };
        const Declaration* da = pin(a);
        const Declaration* db = pin(b);
        if (b.kind == a.kind && da != db && names_class(da) && names_class(db)
            && owner(da) && owner(db) && owner(da) != owner(db)) {
            return true;
        }
        if (cls && a.kind == NodeKind::NameRef && b.kind == a.kind && a.text == b.text
            && scope_pred::is_class_or_enum(da) != scope_pred::is_class_or_enum(db)
            && owner(names_class(da) ? da : db) != cls) {
            const auto* const member = cls->find_direct(a.text);
            return member && !member->empty() && member->front()->ast_node
                && ast_helpers::alias_target_of(*member->front()->ast_node);
        }
        if (a.kind == NodeKind::NameRef) return false;
    }
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (a.children[i] && b.children[i]
            && pinned_to_distinct_entities(*a.children[i], *b.children[i], cls)) {
            return true;
        }
    }
    return false;
}

}  // namespace

// `returns_too` false: the parameter-type-lists (and template heads) alone.
bool function_param_lists_equal(const Declaration* a, const Declaration* b,
                                const target::TargetInfo* ti,
                                bool returns_too) {
    if (!a || !b || !a->ast_node || !b->ast_node) return false;
    if (!tparam_kinds_match(a, b)) return false;
    auto get_pl = [](const Node& n) -> const Node* {
        if ((n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl)
            || n.children.size() < 3
            || !n.children[2]
            || n.children[2]->kind != NodeKind::ParamList) return nullptr;
        return n.children[2].get();
    };
    const Node* pa = get_pl(*a->ast_node);
    const Node* pb = get_pl(*b->ast_node);
    if (!pa || !pb) return false;
    if (pa->children.size() != pb->children.size()) return false;
    const auto ma = tparam_index_map(a);
    const auto mb = tparam_index_map(b);
    // [temp.over.link]/6: the TYPES of non-type template parameters are
    // part of a function template's signature — `tparam_kinds_match`
    // above only compares parameter KINDS. Two `f(T)` templates
    // differing solely in a `typename enable_if<P<T>, int>::type` NTTP
    // slot (the pre-C++20 SFINAE idiom) are distinct overloads, not a
    // redeclaration pair; treating them as one dropped whichever arm
    // was declared second, leaving the surviving arm's predicate to
    // decide the call on its own. #606.
    {
        auto tpl = [](const Declaration* d) -> const Node* {
            if (!d || !d->template_decl_node) return nullptr;
            const Node& td = *d->template_decl_node;
            if (td.children.empty() || !td.children[0]
                || td.children[0]->kind != NodeKind::TemplateParamList) {
                return nullptr;
            }
            return td.children[0].get();
        };
        const Node* ta = tpl(a);
        const Node* tb = tpl(b);
        // `tparam_kinds_match` above already proved the per-slot kinds
        // agree, but it skips null children while building its vector,
        // so bound the walk by the shorter raw list.
        if (ta && tb) {
            const std::size_t n = std::min(ta->children.size(),
                                            tb->children.size());
            for (std::size_t i = 0; i < n; ++i) {
                const Node* xa = ta->children[i].get();
                const Node* xb = tb->children[i].get();
                if (!xa || !xb) continue;
                if (xa->kind != NodeKind::TemplateNonTypeParam) continue;
                if (xa->children.empty() || xb->children.empty()) continue;
                if (!types_equal_modulo_tparams(*xa->children[0],
                                                 *xb->children[0], ma, mb)) {
                    return false;
                }
            }
        }
    }
    // [temp.over.link]/6 once more: the RETURN TYPE is part of a
    // function TEMPLATE's signature (unlike a plain function's). Two
    // `f(T)` templates returning `typename enable_if<P, int>::type`
    // and `typename enable_if<!P, int>::type` are distinct overloads;
    // collapsing them as a redeclaration pair dropped the second arm
    // before SFINAE could ever prune the first, which is why the
    // return-type spelling of `enable_if` always picked the arm
    // declared first. #742.
    //
    // Only when BOTH are definitions: a declaration and its
    // out-of-line definition legitimately spell one return type two
    // ways (`size_type` in-class, `typename basic_string<C, T, A>::
    // size_type` outside), and a structural compare cannot prove them
    // equivalent — treating that pair as two overloads left the
    // body-less declaration in the candidate set and `s->size()`
    // answered 0. Two DEFINITIONS with one parameter list and two
    // return-type spellings cannot be a redeclaration pair in valid
    // code (that would be a redefinition), so there the difference is
    // decisive.
    {
        // `= delete` is on the first declaration of a function ([dcl.fct.def.delete]/4).
        auto is_definition = [](const Declaration& d) {
            const Node& n = *d.ast_node;
            return (n.kind == NodeKind::FuncDef && !n.children.empty()
                    && n.children.back()
                    && n.children.back()->kind == NodeKind::Block)
                || (d.is_deleted && d.is_template);
        };
        // A const / non-const method pair (`iterator begin()` /
        // `const_iterator begin() const`) is exempt: the picker has
        // no receiver-constness ranking on that path and has always
        // leaned on this dedupe collapsing the pair to its first
        // member — splitting it turned every `begin()` in a
        // range-for into an ambiguous call. Pre-existing, out of
        // scope here.
        const Node* const ra = a->ast_node->children[0].get();
        const Node* const rb = b->ast_node->children[0].get();
        if (returns_too && ti && a->is_template && a->is_const_method == b->is_const_method
            && never_the_same_pattern(ra, rb, ma, mb, *ti)) return false;
        if (returns_too && a->is_const_method == b->is_const_method
            && is_definition(*a) && is_definition(*b)) {
            if ((ra == nullptr) != (rb == nullptr)) return false;
            if (ra && rb && !types_equal_modulo_tparams(*ra, *rb, ma, mb)) {
                if (std::getenv("CPPLET_DBG_SFINAE")) {
                    std::fprintf(stderr, "ret-split %s @%u:%u vs @%u:%u ra=%d rb=%d\n",
                                 std::string(a->name).c_str(),
                                 a->location.line, a->location.column,
                                 b->location.line, b->location.column,
                                 (int)ra->kind, (int)rb->kind);
                }
                return false;
            }
        }
    }
    const auto declared_in = [](const Declaration& d) -> const Scope* {
        const Node* const name = ast_helpers::child_at(*d.ast_node, 1);
        return scope_pred::is_class(d.owning_scope) && name && name->kind != NodeKind::QualifiedName
            ? d.owning_scope : nullptr;
    };
    const Scope* const cls = declared_in(*a) == declared_in(*b) ? declared_in(*a) : nullptr;
    for (std::size_t i = 0; i < pa->children.size(); ++i) {
        const Node* xa = pa->children[i].get();
        const Node* xb = pb->children[i].get();
        if (!xa || !xb) return false;
        if (xa->kind == NodeKind::VariadicEllipsis && xb->kind == NodeKind::VariadicEllipsis) continue;
        if (xa->kind != NodeKind::ParamDecl
            || xb->kind != NodeKind::ParamDecl) return false;
        if (xa->children.empty() || xb->children.empty()) return false;
        // [dcl.fct]/5: a cv-qualifier on the parameter itself is not part
        // of the parameter-type-list — `f(const int)` redeclares `f(int)`.
        const Node* ta = ast_helpers::peel_cv(xa->children[0].get());
        const Node* tb = ast_helpers::peel_cv(xb->children[0].get());
        if (!ta || !tb) return false;
        if (pinned_to_distinct_entities(*ta, *tb, cls)) return false;
        // [dcl.fct]/5: `T b[2]` declares a `T* b`.
        const auto is_pointer = [](const Node& t) {
            return (t.kind == NodeKind::ArrayType || t.kind == NodeKind::PointerType) && !t.children.empty() && t.children[0];
        };
        const bool adjusted = is_pointer(*ta) && is_pointer(*tb)
            && (ta->kind == NodeKind::ArrayType || tb->kind == NodeKind::ArrayType);
        if (!types_equal_modulo_tparams(adjusted ? *ta->children[0] : *ta, adjusted ? *tb->children[0] : *tb, ma, mb)
            && !(ti && !a->is_template && !b->is_template
                 && (same_canonical_type(*ta, *tb, *ti)
                     || builtin_param_types_same(ta, tb, *ti).value_or(false))))
            return false;
    }
    return true;
}

// #2425 r3 — are two functions' parameter-type-lists PROVABLY different?
// A different arity is, and so is a pair of parameter types built from
// builtin types alone (cv, pointers, references), which no alias can
// make equal. Any other pair `function_param_lists_equal` did not prove
// equal is unknown: a type named through an alias the identity check
// could not decide may still be the same type.
bool function_param_lists_provably_differ(const Declaration* a, const Declaration* b,
                                          const target::TargetInfo& ti) {
    if (!a || !b || !a->ast_node || !b->ast_node || a->is_template || b->is_template)
        return false;
    auto get_pl = [](const Node& n) -> const Node* {
        if ((n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl)
            || n.children.size() < 3 || !n.children[2]
            || n.children[2]->kind != NodeKind::ParamList) return nullptr;
        return n.children[2].get();
    };
    const Node* pa = get_pl(*a->ast_node);
    const Node* pb = get_pl(*b->ast_node);
    if (!pa || !pb) return false;
    if (pa->children.size() != pb->children.size()) {
        for (const Node* pl : {pa, pb})
            for (const auto& p : pl->children)
                if (!p || p->kind != NodeKind::ParamDecl) return false;   // `...`, a pack
        return true;
    }
    for (std::size_t i = 0; i < pa->children.size(); ++i) {
        const Node* xa = pa->children[i].get();
        const Node* xb = pb->children[i].get();
        if (!xa || !xb || xa->kind != NodeKind::ParamDecl || xb->kind != NodeKind::ParamDecl
            || xa->children.empty() || xb->children.empty()) return false;
        const Node* ta = ast_helpers::peel_cv(xa->children[0].get());
        const Node* tb = ast_helpers::peel_cv(xb->children[0].get());
        if (!ta || !tb) return false;
        if (param_type_builtin_only(ta, false) && param_type_builtin_only(tb, false)
            && !same_canonical_type(*ta, *tb, ti))
            return true;
        // #2954 — a builtin reached through an alias: the two canonical
        // spellings differ only for different types. r2: top-level cv is
        // dropped after every alias hop too ([dcl.fct]/5), so `using CI =
        // const int;` makes `f(CI)` the list `(int)`, never a proof of
        // difference against `f(int)`.
        if (builtin_param_types_same(ta, tb, ti) == false) return true;
    }
    return false;
}

namespace {

static bool subtree_has_lambda(const Node& n) {
    if (n.kind == NodeKind::LambdaExpr) return true;
    for (const auto& c : n.children)
        if (c && subtree_has_lambda(*c)) return true;
    return false;
}

}  // namespace

thread_local std::unordered_map<std::size_t,
                                 std::vector<DropFwdCacheEntry>>
    g_drop_fwd_cache;

// The ParamList of a function or of a constructor, null where there is none.
const Node* function_param_list_node(const Node& fn) {
    const bool constructor = fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl;
    const Node* const list = ast_helpers::child_at(fn, constructor ? 1 : 2);
    return list && list->kind == NodeKind::ParamList ? list : nullptr;
}
const Node* function_param_list_node(const Declaration& d) {
    return d.ast_node ? function_param_list_node(*d.ast_node) : nullptr;
}

// [dcl.fct.default]/4 — default arguments ACCUMULATE across the
// declarations of a function in a scope. After
//
//     int f(long, int d = 9);
//     int f(long a, int d) { return d; }
//
// the definition can be called with one argument too; the `= 9` lives
// on the declaration and belongs to both. The collapse below is about
// to throw that declaration away, and with it the only AST node that
// carries the default — so copy it across first.
//
// Without this, `param_count_min` sees a survivor that needs two
// arguments, the one-argument call has NO viable candidate, and the
// picker returns none. With a single overload in scope that was
// survivable by accident: the IR's name-based fallback found the only
// candidate and `default_arg_for_param` recovered the default from the
// sibling. With two overloads it silently ran the FIRST definition's
// body — a different function, no diagnostic (#891).
//
// Idempotent by construction: a ParamDecl that already carries an init
// is left alone. That matters because the caller memoises its whole
// result, so this runs on the first occurrence of a given candidate
// vector and is skipped on every repeat — a non-idempotent mutation
// here would make the AST depend on how often lookup happened to be
// asked.
void carry_default_args_forward(const Declaration* from,
                                 const Declaration* to) {
    const Node* pl_from = from ? function_param_list_node(*from) : nullptr;
    const Node* pl_to = to ? function_param_list_node(*to) : nullptr;
    if (!pl_from || !pl_to) return;
    if (pl_from->children.size() != pl_to->children.size()) return;
    for (std::size_t k = 0; k < pl_from->children.size(); ++k) {
        const Node* src = pl_from->children[k].get();
        Node* dst = const_cast<Node*>(pl_to->children[k].get());
        if (!src || !dst) continue;
        if (src->kind != NodeKind::ParamDecl
            || dst->kind != NodeKind::ParamDecl) continue;
        // A defaulted ParamDecl is always (Type, NameRef, Init) — the
        // parser synthesizes an EMPTY NameRef for an unnamed
        // parameter, so `int = 5` and `int d = 5` have the same
        // three-child shape and `children.size() >= 3` is a sound
        // default test (it is the same one `param_count_min` uses).
        if (src->children.size() < 3 || !src->children[2]) continue;
        if (dst->children.size() >= 3) continue;   // already defaulted
        // #2211 — an unnamed, undefaulted definition parameter is
        // just (Type). Match the parser's defaulted-parameter layout
        // before appending: the initializer must remain at slot 2.
        // Use an empty NameRef, not a null tombstone that a later
        // child-container compaction could remove.
        if (dst->children.size() == 1) {
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->start_loc = dst->start_loc;
            name->end_loc = dst->end_loc;
            dst->children.push_back(std::move(name));
        }
        if (dst->children.size() != 2) continue;
        dst->children.push_back(deep_copy(*src->children[2]));
        // #3296 — a lambda declares in its body
        if (subtree_has_lambda(*dst->children[2])) bump_named_node_epoch();
    }
}

namespace {

// c6f4b r2 — [temp.alias]/2: a specialization of an alias template IS
// the type its type-id denotes after substitution, so two
// declarations of one function template may spell one return type
// once through the alias and once through what it stands for. std
// does exactly that with `declval` (std/utility:65 `typename
// add_rvalue_reference<T>::type declval();`, std/type_traits:558
// `add_rvalue_reference_t<T> declval();`) — ONE entity, two
// Declarations; the literal compare below kept both, so every lookup
// of `declval` answered an overload set of two.
//
// True when `b` is `alias<P1, …, Pn>` — a TemplateId whose head is
// pinned to an alias TEMPLATE and whose written arguments are, one to
// one, bare template parameters of `b`'s own template (map `mb`) —
// and the alias's type-id, with the alias's parameters read as those
// positions, is `a` modulo template-parameter renaming. ONE hop, no
// substitution and no lookup: the alias's parameters are renamed
// through the position map, never rewritten. Anything else (defaulted
// or pack alias parameters, a concrete argument, a nested alias in
// the type-id) declines, and the caller keeps both declarations —
// the conservative answer the literal compare already gave.
bool equal_through_alias_template_hop(
    const Node& a, const std::unordered_map<std::string_view, int>& ma,
    const Node& b, const std::unordered_map<std::string_view, int>& mb) {
    if (b.kind != NodeKind::TemplateId || b.children.size() < 2
        || !b.children[0] || !b.children[1]
        || b.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node& head = *b.children[0];
    const Declaration* ad = head.resolved_decl;
    if (!ad && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        ad = head.children.back()->resolved_decl;
    }
    if (!ad || !ad->ast_node || !ad->template_decl_node
        || ad->ast_node->kind != NodeKind::UsingAliasDecl
        || ad->ast_node->children.size() < 2
        || !ad->ast_node->children[1]) {
        return false;
    }
    const Node& td = *ad->template_decl_node;
    if (td.children.empty() || !td.children[0]
        || td.children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const auto& params = td.children[0]->children;
    const auto& args = b.children[1]->children;
    if (params.size() != args.size()) return false;
    std::unordered_map<std::string_view, int> malias;
    for (std::size_t i = 0; i < params.size(); ++i) {
        const Node* p = params[i].get();
        const Node* arg = args[i].get();
        if (!p || !arg || p->is_pack
            || p->kind != NodeKind::TemplateTypeParam
            || p->children.empty() || !p->children[0]
            || p->children[0]->kind != NodeKind::NameRef
            || arg->kind != NodeKind::NameRef) {
            return false;
        }
        auto it = mb.find(arg->text);
        if (it == mb.end()) return false;
        malias[p->children[0]->text] = it->second;
    }
    return types_equal_modulo_tparams(a, *ad->ast_node->children[1], ma,
                                      malias);
}

}  // namespace
}  // namespace overload_internal

// #1734 — exported (overload.h): lowering's entity-identity test for
// `ir::Function` asks the same question.
const Scope* function_namespace_owner(const Declaration* d) {
    const Scope* s = d ? d->owning_scope : nullptr;
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s && (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) ? s : nullptr;
}

bool external_c_function(const Declaration* d, const target::TargetInfo* ti) {
    if (!d || d->is_template || !function_namespace_owner(d) || d->has_internal_linkage)
        return false;
    bool c_linkage = d->has_c_language_linkage;
    if (const auto* family = d->owning_scope->find_direct(d->name)) {
        for (const Declaration* r : *family) {
            if (!r || r == d || !decl_visible_in_tu(r, d->ast_node ? d->ast_node->tu_index : 0)
                || r->owning_scope != d->owning_scope
                || r->kind != DeclKind::Function || r->is_template
                || !function_param_lists_equal(d, r, ti)) continue;
            if (r->has_internal_linkage) return false;
            c_linkage |= r->has_c_language_linkage;
        }
    }
    for (const Declaration* r : d->owning_scope->c_linkage_declarations) {
        if (!r || r == d || !decl_visible_in_tu(r, d->ast_node ? d->ast_node->tu_index : 0)
            || r->name != d->name
            || !function_param_lists_equal(d, r, ti)) continue;
        if (r->has_internal_linkage) return false;
        c_linkage = true;
    }
    return c_linkage;
}

// The headers define the functions of the C library in `std::__c` and bring them into `std` and,
// as <cstring> does with `strlen`, into the global namespace.
bool of_the_c_library(const Declaration* d) {
    if (!d || d->kind != DeclKind::Function) return false;
    const auto named = [](const Scope* s, std::string_view name) {
        return s && s->kind == ScopeKind::Namespace && s->ast_node && !s->ast_node->children.empty()
            && s->ast_node->children[0] && s->ast_node->children[0]->kind == NodeKind::NameRef
            && s->ast_node->children[0]->text == name;
    };
    const Scope* const s = function_namespace_owner(d);
    return named(s, "__c") && named(s->parent, "std") && s->parent->parent
        && s->parent->parent->kind == ScopeKind::Global;
}

// `size_t strlen(const char*) { ... }` in the global namespace of a program that includes
// <cstring> is the function the library declares there, not a second one ([dcl.link]/7: the
// functions of the C library have C linkage): the program's definition is the one that is
// called. A declaration of the program alone leaves the library's.
void drop_replaced_c_functions(std::vector<const Declaration*>& functions) {
    if (functions.size() < 2 || std::none_of(functions.begin(), functions.end(), of_the_c_library)) return;
    // `bool exit = false;`, `struct div { ... };`: the name may be there only because a header of std/
    // includes <cstdlib> for its own use.
    if (std::any_of(functions.begin(), functions.end(), [](const Declaration* d) {
            return d && d->kind != DeclKind::Function && d->owning_scope && d->owning_scope->kind == ScopeKind::Global; })) {
        functions.erase(std::remove_if(functions.begin(), functions.end(), of_the_c_library), functions.end());
        return;
    }
    const auto of_the_program = [](const Declaration* d) {
        return d && !d->is_template && d->owning_scope && d->owning_scope->kind == ScopeKind::Global;
    };
    if (std::none_of(functions.begin(), functions.end(), of_the_program)) return;
    const auto same = [](const Declaration* own, const Declaration* library) {
        return function_param_lists_equal(own, library, own->owning_scope->target_info, /*returns_too=*/false);
    };
    const std::vector<const Declaration*> all = functions;
    const auto replaced = [&](const Declaration* library) {
        return std::any_of(all.begin(), all.end(), [&](const Declaration* own) {
            return of_the_program(own) && function_has_body(own) && same(own, library); });
    };
    functions.erase(std::remove_if(functions.begin(), functions.end(), [&](const Declaration* d) {
        if (of_the_c_library(d)) return replaced(d);
        return of_the_program(d) && std::any_of(all.begin(), all.end(), [&](const Declaration* library) {
            return of_the_c_library(library) && same(d, library) && !replaced(library); });
    }), functions.end());
}

namespace overload_internal {
namespace {

bool distinct_function_namespaces(const Declaration* a, const Declaration* b,
                                  const target::TargetInfo* ti = nullptr) {
    const Scope* sa = function_namespace_owner(a);
    const Scope* sb = function_namespace_owner(b);
    if (!sa || !sb || sa == sb) return false;
    // External C names denote one function even in distinct namespaces.
    return !(external_c_function(a, ti) && external_c_function(b, ti));
}

}  // namespace

// Two function declarations spell the same RETURN type — literally,
// modulo template-parameter renaming, or through one alias-template
// hop ([temp.alias]/2); `ti` non-null also compares non-template
// return types by canonical identity. [temp.over.link]/4: the return
// type is part of a function template's signature, so two templates
// whose parameter lists agree but whose return types differ (a SFINAE
// `enable_if<C, R>::type` on each arm) are DIFFERENT templates.
bool function_return_types_equal(const Declaration* a, const Declaration* b,
                                 const target::TargetInfo* ti) {
    if (!a || !b || !a->ast_node || !b->ast_node) return false;
    if (a->ast_node->children.empty()
        || b->ast_node->children.empty()) return false;
    const Node* ra = a->ast_node->children[0].get();
    const Node* rb = b->ast_node->children[0].get();
    if ((ra == nullptr) != (rb == nullptr)) return false;
    if (!ra) return true;
    const auto ma = tparam_index_map(a);
    const auto mb = tparam_index_map(b);
    return (ti && !a->is_template && !b->is_template
            && same_canonical_type(*ra, *rb, *ti))
        || types_equal_modulo_tparams(*ra, *rb, ma, mb)
        || equal_through_alias_template_hop(*ra, ma, *rb, mb)
        || equal_through_alias_template_hop(*rb, mb, *ra, ma);
}

// [temp.over.link]/4,/6: the associated constraints are part of a
// function template's signature, so two declarations are of ONE template
// only when each root — the template-head requires-clause (with the
// type-constraint atoms the scope builder folds into it) and the trailing
// requires-clause — is absent on both sides or the same expression
// modulo template-parameter renaming (`types_equal_modulo_tparams`, the
// structural compare the return-type and parameter checks already use).
// One-sided: a pair this compare cannot prove equivalent — a trailing
// clause naming differently-spelled function parameters, say — answers
// false, i.e. "not shown to be one template".
bool function_constraints_equivalent(const Declaration* a,
                                     const Declaration* b) {
    if (!a || !b) return false;
    const AssociatedConstraints ca = a->associated_constraints();
    const AssociatedConstraints cb = b->associated_constraints();
    if (!ca && !cb) return true;
    const auto ma = tparam_index_map(a);
    const auto mb = tparam_index_map(b);
    auto same_root = [&](const Node* ra, const Node* rb) {
        if ((ra == nullptr) != (rb == nullptr)) return false;
        return !ra || types_equal_modulo_tparams(*ra, *rb, ma, mb);
    };
    return same_root(ca.head, cb.head) && same_root(ca.trailing, cb.trailing);
}

// [namespace.udecl]/14 — `using B::f;` brings the base's functions into the class, and
// one with the parameter-type-list (top-level cv dropped), the cv and the constraints of a
// member the class declares itself is hidden: no candidate, whatever its return type. A
// ref-qualifier keeps two members apart only when both have one ([basic.scope.scope]/4).
void drop_members_hidden_by_derived(std::vector<const Declaration*>& functions, SymbolTable& st) {
    auto owner = [](const Declaration* d) -> const Declaration* {
        const Scope* s = d ? d->owning_scope : nullptr;
        while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
        return s && s->kind == ScopeKind::Class ? s->owning_decl : nullptr;
    };
    const Declaration* first = functions.empty() ? nullptr : owner(functions.front());
    if (std::all_of(functions.begin(), functions.end(),
                    [&](const Declaration* d) { return owner(d) == first; })) return;
    auto derives = [&st](auto&& self, const Declaration* c, const Declaration* base, int depth) -> bool {
        if (!c || depth > 16) return false;
        for (const Declaration* b : concrete_member_bases(c, st, st.instance_registry()))
            if (b && (b == base || self(self, b, base, depth + 1))) return true;
        return false;
    };
    auto hides = [&](const Declaration* own, const Declaration* d) {
        const Declaration *co = owner(own), *cd = owner(d);
        if (!co || !cd || co == cd || !own->ast_node || !d->ast_node
            || own->is_template != d->is_template || own->name != d->name
            || own->is_const_method != d->is_const_method
            || own->ast_node->is_volatile_method != d->ast_node->is_volatile_method) return false;
        const MemberRefQual ro = member_ref_qual(own), rd = member_ref_qual(d);
        return (ro == rd || ro == MemberRefQual::None || rd == MemberRefQual::None)
            && function_param_lists_equal(own, d, &st.target_info(), /*returns_too=*/false)
            && function_constraints_equivalent(own, d) && derives(derives, co, cd, 0);
    };
    const std::vector<const Declaration*> all = functions;
    functions.erase(std::remove_if(functions.begin(), functions.end(), [&](const Declaration* d) {
        return std::any_of(all.begin(), all.end(),
                           [&](const Declaration* own) { return own && d && hides(own, d); });
    }), functions.end());
}

void drop_forward_redeclarations(
    std::vector<const Declaration*>& functions,
    const target::TargetInfo* ti) {
    if (functions.size() < 2) return;
    std::size_t cache_h = functions.size();
    for (const Declaration* d : functions) {
        cache_h = (cache_h * 1099511628211ull)
                  ^ reinterpret_cast<std::uintptr_t>(d);
    }
    auto& cache_bucket = g_drop_fwd_cache[cache_h];
    for (const DropFwdCacheEntry& e : cache_bucket) {
        if (e.canonical_types == (ti != nullptr) && e.in == functions) {
            functions = e.out;
            return;
        }
    }
    std::vector<const Declaration*> cache_input = functions;
    auto identity_target = [ti](const Declaration* a, const Declaration* b) {
        const Scope* sa = function_namespace_owner(a);
        const Scope* sb = function_namespace_owner(b);
        // Namespace aliases and type aliases may spell a redeclaration's
        // parameter differently. Compare their shared canonical identity
        // within one namespace, or across namespaces for an external C
        // function. Distinct C++ namespace entities must remain separate.
        return ti && ((sa && sa == sb)
                      || (external_c_function(a, ti) && external_c_function(b, ti)))
            ? ti : nullptr;
    };
    auto same_parameters = [&identity_target](const Declaration* a, const Declaration* b) {
        // `hook(X)` with an `X` of its own in two files: two functions.
        if (a->tu_local_index && b->tu_local_index && a->tu_local_index != b->tu_local_index) return false;
        // [over.load]/2.3: members that differ in the cv or the reference
        // qualifier of `*this` are two functions.
        if (a->is_const_method != b->is_const_method || member_ref_qual(a) != member_ref_qual(b)
            || (a->ast_node && b->ast_node
                && a->ast_node->is_volatile_method != b->ast_node->is_volatile_method)) return false;
        return function_param_lists_equal(a, b, identity_target(a, b));
    };
    // [temp.over.link]/7: `f(T)` and `template <class T> requires C<T> f(T)` are two functions. (A member
    // defined outside of its class has the constraints of this one as well.)
    auto constrained_alone = [](const Declaration* a, const Declaration* b) {
        const auto qualified = [](const Declaration* d) {
            const Node* const name = d->ast_node ? ast_helpers::child_at(*d->ast_node, 1) : nullptr;
            return !name || name->kind == NodeKind::QualifiedName;
        };
        return static_cast<bool>(a->associated_constraints()) != static_cast<bool>(b->associated_constraints())
            && !qualified(a) && !qualified(b);
    };
    // For each candidate, find a sibling that:
    //   - has the same name (already true by lookup)
    //   - is also a function template (or both non-template)
    //   - has the same parameter-type list
    //   - the OTHER side is a FuncDef while this is a FuncDecl.
    // When found, mark the FuncDecl for removal.
    std::vector<bool> drop(functions.size(), false);
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (function_has_body(functions[i])) continue;
        for (std::size_t j = 0; j < functions.size(); ++j) {
            if (i == j) continue;
            if (!function_has_body(functions[j])) continue;
            if (functions[i]->is_template
                != functions[j]->is_template) continue;
            if (functions[i]->name != functions[j]->name) continue;
            if (distinct_function_namespaces(functions[i], functions[j], ti)
                || constrained_alone(functions[i], functions[j])
                || !same_parameters(functions[i], functions[j])) {
                continue;
            }
            // Before the declaration disappears, move its default
            // arguments onto the definition — see the note on
            // `carry_default_args_forward`. This is the only place
            // that knows the two are the same function.
            carry_default_args_forward(functions[i], functions[j]);
            drop[i] = true;
            break;
        }
    }
    // Same-name + same-signature FuncDef redeclarations: cpplet's
    // `#include` mechanism is one-TU; std headers (`<memory>` and
    // `<utility>` both ship the canonical
    // `addressof<T>(T&)` + the deleted const-rvalue overload) end
    // up with two FuncDef entries of identical shape in the same
    // namespace. The picker would tie them and return ambiguous;
    // dedup to the first occurrence so lookup pins a single
    // candidate per signature.
    //
    // Constraints are part of a template's signature
    // ([temp.over]/1.2): two templates with the same param list
    // but DIFFERENT `requires` clauses are distinct candidates
    // (concepts subsumption picks the more-constrained one).
    // Skip dedup when either side carries a constraint, so the
    // concepts overload set survives intact.
    auto same_signature = [ti, &same_parameters](const Declaration* a,
                              const Declaration* b) -> bool {
        if (distinct_function_namespaces(a, b, ti)) return false;
        if (a->is_template != b->is_template) return false;
        if (a->name != b->name) return false;
        if (a->associated_constraints() || b->associated_constraints()) return false;
        return same_parameters(a, b);
    };
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (drop[i] || !function_has_body(functions[i])) continue;
        for (std::size_t j = i + 1; j < functions.size(); ++j) {
            if (drop[j] || !function_has_body(functions[j])) continue;
            if (same_signature(functions[i], functions[j])) {
                drop[j] = true;
            }
        }
    }
    // C6 family M — the third case, the one the two loops above left
    // open: same-name, same-signature declarations NEITHER of which
    // has a body, and with no body-bearing sibling to collapse onto.
    // [basic.def]/1 — a redeclaration declares the SAME entity, so
    // this is ONE candidate however many times it was written; the
    // picker instead tied them, partial ordering found them
    // mutually equivalent, and the call was left UNPINNED — no
    // diagnostic, and every `auto` deduced from it stayed untyped.
    //
    // cpplet's own `src/ir/lower_call.cpp` is the worked example:
    // `ir::detail::require_typed` is declared at namespace scope in
    // require_typed.h and re-declared as a `friend` inside
    // `class Lowerer` (lower_internal.h), with the definition in
    // ANOTHER TU — so all three `if (auto ph = require_typed(…))`
    // call sites went unpinned and `ph` was untyped at eight census
    // positions. Two plain `int f(X&);` lines in one header do it
    // just as well; the `friend` form is only the commonest way to
    // write the second one. (A friend declaration should not be
    // found by ordinary unqualified lookup at all,
    // [namespace.memdef]/3 — but that is a lookup-visibility bug in
    // its own right, and fixing only it would leave the plain
    // redeclaration pair still ambiguous. This is the general root.)
    //
    // Tighter than the body-bearing arm above, because a pair of
    // bodyless declarations has none of a definition's evidence that
    // they are the same entity: the receiver's constness must agree
    // (`iterator begin(); const_iterator begin() const;` are two
    // overloads, and `same_signature` does not look at cv) and so
    // must the RETURN TYPE — two declarations of one function in one
    // scope spell it identically, so a difference means they are not
    // a redeclaration pair (or the tree is not what it claims) and
    // the safe answer is to keep both. Default arguments accumulate
    // across declarations ([dcl.fct.default]/4), so they move to the
    // survivor before the loser goes, exactly as the forward-
    // declaration arm does.
    auto same_return_type = [&identity_target](const Declaration* a,
                                const Declaration* b) -> bool {
        return function_return_types_equal(a, b, identity_target(a, b));
    };
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (drop[i] || function_has_body(functions[i])) continue;
        for (std::size_t j = i + 1; j < functions.size(); ++j) {
            if (drop[j] || function_has_body(functions[j])) continue;
            if (functions[i]->is_const_method
                != functions[j]->is_const_method) continue;
            if (!same_signature(functions[i], functions[j])) continue;
            // Two instances made from one declaration are two functions, and to compare `declval<A>`
            // with `declval<B>` would ask for `A` while its own `decltype` is being read.
            if (functions[i]->specialization_of
                && functions[i]->specialization_of == functions[j]->specialization_of
                && functions[i]->ast_node && functions[j]->ast_node
                && functions[i]->ast_node->start_loc.line == functions[j]->ast_node->start_loc.line
                && functions[i]->ast_node->start_loc.column == functions[j]->ast_node->start_loc.column) continue;
            if (!same_return_type(functions[i], functions[j])) continue;
            carry_default_args_forward(functions[j], functions[i]);
            drop[j] = true;
        }
    }
    std::vector<const Declaration*> kept;
    kept.reserve(functions.size());
    for (std::size_t i = 0; i < functions.size(); ++i) {
        if (!drop[i]) kept.push_back(functions[i]);
    }
    functions.swap(kept);
    cache_bucket.push_back({ti != nullptr, std::move(cache_input), functions});
}

// Every function declaration of `res`, deduped by AST node, in lookup
// order — the raw set `filter_functions` narrows (no position filter,
// no forward-redeclaration collapse).
std::vector<const Declaration*> function_decls_of(const LookupResult& res) {
    std::vector<const Declaration*> out;
    // The AST nodes already kept are exactly `out`'s non-null
    // `ast_node`s, so a short list is deduplicated by scanning `out`;
    // only a long one pays for the hash set (it cost one node
    // allocation per candidate on every overloaded call).
    constexpr std::size_t kScanLimit = 32;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node) {
            if (out.size() < kScanLimit) {
                bool dup = false;
                for (const Declaration* o : out) {
                    if (o->ast_node == d->ast_node) { dup = true; break; }
                }
                if (dup) continue;
            } else {
                if (seen.empty()) {
                    for (const Declaration* o : out)
                        if (o->ast_node) seen.insert(o->ast_node);
                }
                if (!seen.insert(d->ast_node).second) continue;
            }
        }
        out.push_back(d);
    }
    return out;
}

// `using namespace std;` beside the program's own `int terminate()`: no choice is possible between two functions with
// the same parameters, and whether a header of `std` declares the other one depends on the library. The program means
// its own, as `drop_names_of_std` in lookup.cpp decides for the names of other things.
static void drop_repeated_in_std(std::vector<const Declaration*>& functions, const target::TargetInfo* ti) {
    if (functions.size() < 2 || std::all_of(functions.begin(), functions.end(), [&](const Declaration* d) {
            return d->owning_scope == functions[0]->owning_scope; })) return;
    std::vector<const Declaration*> own;
    for (const Declaration* d : functions)
        if (!is_of_std(d->owning_scope) && !d->has_c_language_linkage) own.push_back(d);
    if (own.empty()) return;
    functions.erase(std::remove_if(functions.begin(), functions.end(), [&](const Declaration* d) {
        return is_of_std(d->owning_scope) && std::any_of(own.begin(), own.end(), [&](const Declaration* o) {
            return function_param_lists_equal(o, d, ti, /*returns_too=*/false); });
    }), functions.end());
}

// `call_site` non-null asks for #682 point-of-declaration filtering: a
// call's ordinary lookup, a qualified one included (`N::g(x)` sees what
// `N` declares before it, whatever a later reopening adds). It runs before the
// forward-redeclaration collapse on purpose: the collapse throws away
// the early declaration of a function defined further down, which is
// exactly the evidence "declared before the call" rests on.
std::vector<const Declaration*> filter_functions(const LookupResult& res,
                                                  const Node* call_site,
                                                  const target::TargetInfo* ti) {
    std::vector<const Declaration*> out = function_decls_of(res);
    if (call_site) {
        drop_declarations_after(out, *call_site);
        drop_repeated_in_std(out, ti);
    }
    drop_forward_redeclarations(out, ti);
    return out;
}

}  // namespace overload_internal

// Shared with validate_ambiguous_calls.cpp (overload.h): the validator
// ranks the SAME candidate set the picker does (#2573 review).
// #682 — point-of-declaration filtering for ordinary unqualified
// lookup. A namespace-scope function declared AFTER the call is not
// visible to it ([basic.lookup.unqual]/1); inside a template
// definition the relevant point is the DEFINITION context
// ([temp.dep.candidate]: only ADL, which runs at the point of
// instantiation, may contribute later declarations — which is why
// this filter deliberately runs before the ADL merge). An
// instantiated body is a copy of the primary's body, so its nodes
// carry the definition's `tu_order` and the same comparison serves
// both phases.
//
// Deliberately one-sided, in the spirit of the validate_* passes:
//   - class members are exempt — a member function body is a
//     complete-class context, where members declared later ARE
//     visible ([class.mem.general]/7);
//   - a candidate that is merely DEFINED later but was declared
//     before the call stays (the forward declaration is the visible
//     one, and `drop_forward_redeclarations` keeps the definition);
//   - if NOTHING is visible at the call, the whole set is kept
//     (`NoneVisible::KeepAll`). cpplet accepts "call a function
//     declared only later" today; turning that into an unresolved
//     call is a diagnostics change, not this fix. The bug being
//     closed is a later declaration WINNING over a visible one.
//     An OPERATOR expression asks `NoneVisible::DropLate` instead:
//     there "no user candidate" is not an unresolved call but the
//     built-in reading (the comma always has one; an enum operand
//     promotes), so keeping a later-only operator changed a VALID
//     program (c2-r2, resolve_operator);
//   - a candidate whose AST node is in `exempt` has no position
//     (resolve_operator passes the ADL half inside a template: ADL
//     there runs at the point of instantiation, [temp.dep.candidate]).
void drop_declarations_after(std::vector<const Declaration*>& functions,
                              const Node& call_site,
                              NoneVisible none_visible,
                              const std::unordered_set<const Node*>*
                                  exempt) {
    if (call_site.tu_order == 0 || functions.empty()) return;
    if (none_visible == NoneVisible::KeepAll && functions.size() < 2) {
        return;
    }
    const std::uint32_t unit = call_site.tu_index;
    auto position_of = [exempt, unit](const Declaration* d) -> std::uint32_t {
        if (!d->ast_node || d->is_compiler_builtin) return 0;
        if (exempt && exempt->count(d->ast_node)) return 0;
        if (!d->owning_scope) return 0;
        const ScopeKind k = d->owning_scope->kind;
        if (k != ScopeKind::Global && k != ScopeKind::Namespace) return 0;
        // `--program`: where the unit of the call declares it. (Never, if it was found all the same.)
        if (d->units && unit && d->ast_node->tu_index != unit) {
            const std::uint32_t here = d->units->order_in(unit);
            return here ? here : std::numeric_limits<std::uint32_t>::max();
        }
        return d->ast_node->tu_order;
    };
    std::vector<std::uint32_t> pos(functions.size());
    std::size_t late = 0, visible = 0;
    for (std::size_t i = 0; i < functions.size(); ++i) {
        pos[i] = position_of(functions[i]);
        if (pos[i] == 0) continue;                  // exempt / unknown
        if (pos[i] < call_site.tu_order) ++visible;
        else ++late;
    }
    if (late == 0) return;
    if (visible == 0 && none_visible == NoneVisible::KeepAll) return;
    std::vector<const Declaration*> kept;
    kept.reserve(functions.size());
    for (std::size_t i = 0; i < functions.size(); ++i) {
        bool keep = pos[i] == 0 || pos[i] < call_site.tu_order;
        // Rescue a late DEFINITION of an earlier-declared function.
        for (std::size_t j = 0; !keep && j < functions.size(); ++j) {
            if (i == j || pos[j] == 0 || pos[j] >= call_site.tu_order) {
                continue;
            }
            // An instance (`g<long>(long)`) declares no plain `g(long)`.
            if (functions[i]->is_template != functions[j]->is_template
                || functions[i]->is_specialization != functions[j]->is_specialization) {
                continue;
            }
            if (functions[i]->name != functions[j]->name) continue;
            keep = function_param_lists_equal(functions[i], functions[j]);
        }
        if (keep) kept.push_back(functions[i]);
    }
    functions.swap(kept);
}

namespace overload_internal {

// The nodes are numbered in pre-order, so the last one is in the child with the largest number. That need not be the
// last child: the comparisons made for an `operator<=>` stand behind the members, without a number.
std::uint32_t last_written_in(const Node& tree) {
    std::uint32_t last = 0;
    for (const Node* n = &tree; n;) {
        last = std::max(last, n->tu_order);
        const Node* next = nullptr;
        for (const auto& c : n->children)
            if (c && c->tu_order && (!next || c->tu_order >= next->tu_order)) next = c.get();
        n = next;
    }
    return last;
}

// The child of `n` that `place` is written in, and its index.
static std::pair<const Node*, std::size_t> child_around(const Node& n, const Node& place) {
    std::pair<const Node*, std::size_t> out{nullptr, 0};
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* const c = n.children[i].get();
        if (c && c->tu_order && c->tu_order <= place.tu_order && (!out.first || c->tu_order > out.first->tu_order)) out = {c, i};
    }
    return out;
}

// Is `place` in a function body, a default argument, an exception specification or a default member initializer
// of the class `cls` that it is written in, or of a class nested there ([class.mem.general]/7)?
static bool in_complete_class_context(const Node& cls, const Node& place) {
    const Node* const body = child_around(cls, place).first;
    if (!body || body->kind != NodeKind::ClassBody) return false;
    const Node* member = child_around(*body, place).first;
    while (member && (member->kind == NodeKind::DeclModifierList || member->kind == NodeKind::TemplateDecl)) {
        const auto [part, at] = child_around(*member, place);
        if (!part || at + 1 != member->children.size()) return false;   // `explicit(a | b)`
        if (part->kind == NodeKind::VarDecl
            && std::any_of(member->children.begin(), member->children.end(), [](const NodePtr& m) {
                   return m && m->kind == NodeKind::TokenKw && m->keyword_id == KeywordId::Static; })) return false;
        member = part;
    }
    if (!member) return false;
    const auto [part, at] = child_around(*member, place);
    if (!part) return false;
    switch (member->kind) {
    case NodeKind::ClassDecl: return in_complete_class_context(*member, place);
    case NodeKind::VarDecl: return at >= 2;        // after the type and the name
    case NodeKind::BitFieldDecl: return at >= 3;   // and the width
    case NodeKind::FuncDef: case NodeKind::FuncDecl: if (at == 0) return false; break;
    case NodeKind::CtorDef: case NodeKind::CtorDecl: case NodeKind::DtorDef: case NodeKind::DtorDecl: break;
    default: return false;
    }
    if (part->kind != NodeKind::ParamList) return part->kind != NodeKind::RequiresClause;
    const Node* const param = child_around(*part, place).first;
    return param && child_around(*param, place).second > 0;
}

// Contract in overload_internal.h.
Node place_that_sees_friends(const Node& place, const Scope* scope, const std::vector<const Declaration*>& functions) {
    Node out;
    out.tu_order = place.tu_order;
    if (!place.tu_order || std::none_of(functions.begin(), functions.end(), [&](const Declaration* d) {
            return d && d->declared_as_friend && d->ast_node && d->ast_node->tu_order > place.tu_order; })) return out;
    for (const Scope* s = scope; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->kind != ScopeKind::Class || s->lambda_enclosing || !s->ast_node || s->ast_node->kind != NodeKind::ClassDecl
            || !s->ast_node->tu_order || s->ast_node->tu_order > place.tu_order) continue;
        const std::uint32_t last = last_written_in(*s->ast_node);
        if (last > place.tu_order && in_complete_class_context(*s->ast_node, place)) out.tu_order = std::max(out.tu_order, last + 1);
    }
    return out;
}

// Dedupe a function-decl list by `ast_node` while preserving order.
// Used to merge ordinary-lookup and ADL-lookup candidate sets.
std::vector<const Declaration*> dedupe_by_ast_node(
    const std::vector<const Declaration*>& a,
    const std::vector<const Declaration*>& b) {
    std::vector<const Declaration*> out;
    std::unordered_set<const Node*> seen;
    auto push = [&](const Declaration* d) {
        if (d->ast_node && !seen.insert(d->ast_node).second) return;
        out.push_back(d);
    };
    for (const Declaration* d : a) push(d);
    for (const Declaration* d : b) push(d);
    return out;
}

// True if ADL should fire for an unqualified call. Suppressed when
// ordinary lookup found a block-scope variable / type / nested-class
// member that hides namespace-scope functions (then the user clearly
// meant the local entity, not an ADL-found function).
bool adl_allowed(const LookupResult& ordinary) {
    for (const Declaration* d : ordinary.candidates) {
        if (d->kind == DeclKind::Function) continue;
        if (!d->owning_scope) continue;
        ScopeKind k = d->owning_scope->kind;
        if (k == ScopeKind::Block || k == ScopeKind::Function
            || k == ScopeKind::Class) {
            return false;
        }
    }
    return true;
}

// The same for a call `f(...)`, whose ordinary lookup finds member
// functions too: a class member, or a function declared at block scope
// (no using-declaration), leaves the associated namespaces out
// ([basic.lookup.argdep]/1). An operator's operands do not
// ([over.match.oper]/3.2: member functions are ignored there). Hidden
// friends are in no scope's name table, so a function a class owns is a
// member.
bool call_adl_allowed(const LookupResult& ordinary) {
    for (const Declaration* d : ordinary.candidates) {
        if (d->kind != DeclKind::Function || !d->owning_scope) continue;
        const ScopeKind k = d->owning_scope->kind;
        if (k == ScopeKind::Class || k == ScopeKind::Block || k == ScopeKind::Function) return false;
    }
    return adl_allowed(ordinary);
}

namespace w73_over_over {

// w73 (#1342 / #1733) — [over.over] + [temp.deduct.funcaddr]: select
// ONE function (template specialisation) out of the set a function
// name denotes, by the TARGET function type the context supplies.
//
// Before this, the only target-type selection lived in the IR
// (`Lowerer::select_overload_by_target`, #690), which can compare only
// functions that ALREADY exist — a function template has no
// specialisation to compare until something deduces and requests it,
// and instantiation is this phase's business. So `int (*p)(int) =
// twice;`, `&f<int>` with a pack left to the target, `o << endl_t` and
// a using-declaration set of a non-template and a template all ended
// in the "ambiguous or unresolved name" Placeholder (or, for an
// operator, in NO operator at all).
//
// The rule, [over.over]/1–4:
//   * a NON-template candidate is selected when its function type is
//     the target's (compared structurally, return type included);
//   * a function TEMPLATE takes part through [temp.deduct.funcaddr]:
//     the explicit arguments of a TemplateId are bound first, then P =
//     the template's function type is deduced against A = the target
//     function type ([temp.deduct.type] — no decay, no reference
//     stripping), a trailing function-parameter pack absorbing the
//     target's remaining parameters; every template parameter must end
//     bound (a pack not otherwise deduced is empty, [temp.arg.explicit]/4);
//     the specialisation is then requested and its signature is checked
//     against the target;
//   * [over.over]/4: any selected non-template eliminates every
//     specialisation; among specialisations the most specialised
//     template wins ([temp.func.order], `is_more_specialized`); anything
//     still tied is AMBIGUOUS and nothing is selected, so the existing
//     loud path stays.
// Returns the selected Declaration or null.

// The bare function type a target denotes: peels one pointer or
// reference (and cv on the pointer itself) and alias spellings.
const Node* target_function_type(const Node* t, SymbolTable& st,
                                 const Scope* scope,
                                 const InstanceRegistry* registry,
                                 bool* of_member) {
    for (int guard = 0; t && guard < 8; ++guard) {
        const Node* peeled = peel_type_alias_chain(t, st, scope, registry);
        if (peeled) t = peeled;
        if (!t) return nullptr;
        if (t->kind == NodeKind::FunctionType) return t;
        if ((t->kind == NodeKind::PointerType
             || t->kind == NodeKind::ReferenceType
             || t->kind == NodeKind::QualifiedType)
            && !t->children.empty() && t->children[0]) {
            t = t->children[0].get();
            continue;
        }
        // A pointer to a member FUNCTION, for the caller that asks.
        if (of_member && t->kind == NodeKind::MemberPointerType
            && !t->children.empty() && t->children[0]
            && t->children[0]->kind == NodeKind::FunctionType) {
            *of_member = true;
            return t->children[0].get();
        }
        return nullptr;
    }
    return nullptr;
}

// [dcl.fct]/3 — does the parameter list of a FunctionType
// (`children[1]`) or of a FuncDef / FuncDecl (`children[2]`) carry
// the C-style `...`? It is part of the function's type, so `int
// vf(...)` is never the target `int (*)()` and `int ef()` never
// `int (*)(...)`. The parser files it as a `VariadicEllipsis`
// sibling of the ParamDecls, which the two splitters below skip.
bool has_c_ellipsis(const Node& fn, std::size_t pl_idx) {
    if (fn.children.size() <= pl_idx || !fn.children[pl_idx]) return false;
    const Node& pl = *fn.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return false;
    for (const auto& c : pl.children) {
        if (c && c->kind == NodeKind::VariadicEllipsis) return true;
    }
    return false;
}

// FunctionType = (ret, ParamList(ParamDecl(type)…)).
bool split_function_type(const Node& ft, const Node*& ret,
                         std::vector<const Node*>& params) {
    if (ft.kind != NodeKind::FunctionType || ft.children.size() < 2)
        return false;
    ret = ft.children[0].get();
    const Node* pl = ft.children[1].get();
    if (!pl || pl->kind != NodeKind::ParamList) return false;
    for (const auto& pd : pl->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (pd->is_pack || pd->children.empty() || !pd->children[0])
            return false;
        // `int (*)(void)` — a lone unnamed `void` is no parameter.
        if (pl->children.size() == 1 && pd->children.size() == 1
            && pd->children[0]->kind == NodeKind::BuiltinType
            && pd->children[0]->text == "void") {
            break;
        }
        params.push_back(pd->children[0].get());
    }
    return ret != nullptr;
}

namespace {

// The function declaration's own (ret, params) — FuncDef / FuncDecl
// `(ret, name, ParamList, …)`.
bool split_function_decl(const Node& fd, const Node*& ret,
                         std::vector<const Node*>& params,
                         const Node** pack_pattern) {
    if ((fd.kind != NodeKind::FuncDef && fd.kind != NodeKind::FuncDecl)
        || fd.children.size() < 3 || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList) {
        return false;
    }
    ret = fd.children[0].get();
    const Node& pl = *fd.children[2];
    for (std::size_t i = 0; i < pl.children.size(); ++i) {
        const auto& pd = pl.children[i];
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (pd->children.empty() || !pd->children[0]) return false;
        if (pl.children.size() == 1 && pd->children[0]->kind
                == NodeKind::BuiltinType
            && pd->children[0]->text == "void"
            && pd->children.size() == 1) {
            break;
        }
        if (pd->is_pack) {
            if (!pack_pattern || i + 1 != pl.children.size()) return false;
            *pack_pattern = pd->children[0].get();
            break;
        }
        params.push_back(pd->children[0].get());
    }
    return ret != nullptr;
}

}  // namespace

// One type, two spellings: structural identity after peeling alias
// spellings at every level (`std::ostream&` and the specialisation's
// `basic_ostream<char, char_traits<char>>&`), or one canonical registry
// spelling (`std::char_traits<char>` written by the user and
// `char_traits<char>` in a deduced specialisation are one type).
bool same_type(const Node& a_in, const Node& b_in, SymbolTable& st) {
    if (types_equal_with_identity(a_in, b_in, st.target_info())) return true;
    const Node* a = peel_type_alias_chain(&a_in, st, nullptr, nullptr);
    const Node* b = peel_type_alias_chain(&b_in, st, nullptr, nullptr);
    if (!a || !b) return false;
    if (a->kind == b->kind
        && (a->kind == NodeKind::ReferenceType
            || a->kind == NodeKind::PointerType)
        && a->punct_id == b->punct_id
        && a->children.size() == 1 && b->children.size() == 1
        && a->children[0] && b->children[0]) {
        return same_type(*a->children[0], *b->children[0], st);
    }
    // `std::char_traits<char>` / `char_traits<char>`: one template (the
    // head's pinned primary, or one leaf name), argument by argument.
    if (a->kind == NodeKind::TemplateId && b->kind == NodeKind::TemplateId
        && a->children.size() == 2 && b->children.size() == 2
        && a->children[0] && b->children[0] && a->children[1]
        && b->children[1]
        && a->children[1]->children.size()
               == b->children[1]->children.size()) {
        auto leaf = [](const Node& h) -> const Node& {
            if (h.kind == NodeKind::QualifiedName && !h.children.empty()
                && h.children.back()) {
                return *h.children.back();
            }
            return h;
        };
        const Node& ha = leaf(*a->children[0]);
        const Node& hb = leaf(*b->children[0]);
        const Declaration* da = ha.resolved_decl
            ? ha.resolved_decl : a->children[0]->resolved_decl;
        const Declaration* db = hb.resolved_decl
            ? hb.resolved_decl : b->children[0]->resolved_decl;
        const bool same_head = (da && db) ? da == db : ha.text == hb.text;
        if (same_head) {
            bool all = true;
            for (std::size_t i = 0; all && i < a->children[1]->children.size();
                 ++i) {
                const Node* x = a->children[1]->children[i].get();
                const Node* y = b->children[1]->children[i].get();
                all = x && y && same_type(*x, *y, st);
            }
            if (all) return true;
        }
    }
    if (types_equal_with_identity(*a, *b, st.target_info())) return true;
    std::string sa, sb;
    return canonical::spell(*a, sa, st.target_info()) && canonical::spell(*b, sb, st.target_info()) && sa == sb;
}

namespace {

bool signature_is(const Declaration& f, const Node& target_ft, SymbolTable& st) {
    const Node& fd = *f.ast_node;
    const Node* fr = nullptr; const Node* tr = nullptr;
    std::vector<const Node*> fp, tp;
    if (!split_function_decl(fd, fr, fp, nullptr)) return false;
    if (!split_function_type(target_ft, tr, tp)) return false;
    if (fp.size() != tp.size()) return false;
    if (has_c_ellipsis(fd, 2) != has_c_ellipsis(target_ft, 1)) return false;
    // [over.over]/1 + [conv.fctptr]: a `noexcept` function converts to
    // a pointer to a potentially-throwing one, never the reverse.
    if (target_ft.is_noexcept && !fd.is_noexcept) return false;
    for (std::size_t i = 0; i < fp.size(); ++i) {
        if (!same_type(*fp[i], *tp[i], st)) return false;
    }
    if (!type_contains_auto_anchor(*fr)) return same_type(*fr, *tr, st);
    // `auto f(T x) { … }`: what its body returns.
    const NodePtr deduced = infer_auto_return_type(fd, st, f.owning_scope, st.instance_registry());
    return deduced && same_type(*deduced, *tr, st);
}

}  // namespace

// [temp.deduct.funcaddr] for ONE function template. `target_ft` null
// is the NO-target form of [temp.arg.explicit]/4: the explicit
// arguments, the defaults and empty trailing packs must identify the
// specialisation on their own (then a template-id is an lvalue for
// it); `allow_deducible_pack` says whether a function-parameter pack
// may be left EMPTY that way — only where no later context could
// still extend it (#992: a call extends it by deduction).
const Declaration* deduce_from_target(const Declaration& cand,
                                      const Node* explicit_args,
                                      const Node* target_ft,
                                      SymbolTable& st,
                                      InstanceRegistry* registry,
                                      Diagnostics* diagnostics,
                                      bool allow_deducible_pack,
                                      NodePtr* signature,
                                      bool* waits) {
    const Node* td = cand.template_decl_node;
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
        || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    const Node* wrapped = template_wrapped_decl(*td);
    if (!wrapped) return nullptr;
    const Node* fr = nullptr;
    const Node* pack_pattern = nullptr;
    std::vector<const Node*> fp;
    if (!split_function_decl(*wrapped, fr, fp, &pack_pattern)) return nullptr;
    const Node* tr = nullptr;
    std::vector<const Node*> tp;
    if (target_ft) {
        if (!split_function_type(*target_ft, tr, tp)) return nullptr;
        if (has_c_ellipsis(*wrapped, 2) != has_c_ellipsis(*target_ft, 1)) {
            return nullptr;
        }
        if (tp.size() < fp.size()) return nullptr;
        if (!pack_pattern && tp.size() != fp.size()) return nullptr;
    } else if (pack_pattern && !allow_deducible_pack) {
        return nullptr;
    }

    const Node& tps = *td->children[0];
    std::unordered_set<std::string_view> names;
    std::unordered_set<std::string_view> pack_names;
    std::vector<std::string_view> order;
    for (const auto& p : tps.children) {
        if (!p) continue;
        if (p->kind == NodeKind::TemplateTemplateParam) return nullptr;
        const Node* const nm = ast_helpers::template_param_name_node(*p);
        if (!nm && !p->is_pack && ast_helpers::template_param_default(*p)) {   // `class = R`
            order.push_back({});
            continue;
        }
        if (!nm) return nullptr;
        names.insert(nm->text);
        order.push_back(nm->text);
        if (p->is_pack) pack_names.insert(nm->text);
    }

    SubstitutionMap mapping;
    SubstitutionPackMap pack_mapping;
    std::vector<NodePtr> storage;
    // Explicit arguments bind first, in declared order; a pack takes
    // every remaining one.
    std::size_t explicit_pack_len = 0;
    if (explicit_args) {
        std::size_t k = 0;
        for (std::string_view nm : order) {
            if (k >= explicit_args->children.size()) break;
            if (nm.empty()) return nullptr;
            if (pack_names.count(nm)) {
                auto& v = pack_mapping[nm];
                for (; k < explicit_args->children.size(); ++k)
                    v.push_back(explicit_args->children[k].get());
                explicit_pack_len = v.size();
                break;
            }
            mapping[nm] = explicit_args->children[k].get();
            ++k;
        }
        if (k < explicit_args->children.size()) return nullptr;
    }
    // The names still to deduce: an explicitly bound one is a fixed
    // value in the pattern from here on (substituted below by the
    // deduction helper's consistency check).
    std::unordered_set<std::string_view> deducible;
    for (std::string_view nm : names) {
        if (!mapping.count(nm)) deducible.insert(nm);
    }
    auto deduce_one = [&](const Node& pattern, const Node& arg) -> bool {
        // An explicitly bound parameter is compared, not deduced.
        SubstitutionMap local = mapping;
        if (!deduce_pattern_public(pattern, arg, names, local, storage, st.target_info(),
                                   /*strict_partial_spec=*/false,
                                   /*out_pack_mapping=*/nullptr)) {
            return false;
        }
        for (auto& [k, v] : local) {
            auto it = mapping.find(k);
            if (it == mapping.end()) { mapping[k] = v; continue; }
            if (it->second && v && !types_equal_with_identity(*it->second, *v, st.target_info()))
                return false;
        }
        return true;
    };
    for (std::size_t i = 0; target_ft && i < fp.size(); ++i) {
        if (!deduce_one(*fp[i], *tp[i])) return nullptr;
    }
    if (pack_pattern && target_ft) {
        // The trailing function-parameter pack absorbs the rest. Its
        // pattern names the pack(s); each element deduces separately.
        std::vector<std::string_view> in_pattern;
        for (std::string_view pn : pack_names) in_pattern.push_back(pn);
        const std::size_t rest = tp.size() - fp.size();
        if (explicit_pack_len > rest) return nullptr;
        for (std::size_t i = fp.size(); i < tp.size(); ++i) {
            SubstitutionMap elem;
            for (auto& [k, v] : mapping) {
                if (!pack_names.count(k)) elem[k] = v;
            }
            if (!deduce_pattern_public(*pack_pattern, *tp[i], names, elem,
                                       storage, st.target_info(), false, nullptr)) {
                return nullptr;
            }
            const std::size_t idx = i - fp.size();
            for (std::string_view pn : in_pattern) {
                auto it = elem.find(pn);
                if (it == elem.end()) continue;
                auto& v = pack_mapping[pn];
                if (idx < explicit_pack_len) {
                    if (idx >= v.size() || !v[idx] || !it->second
                        || !types_equal_with_identity(*v[idx], *it->second, st.target_info()))
                        return nullptr;
                } else {
                    v.push_back(it->second);
                }
            }
            for (auto& [k, v] : elem) {
                if (pack_names.count(k)) continue;
                auto m = mapping.find(k);
                if (m == mapping.end()) mapping[k] = v;
                else if (m->second && v && !types_equal_with_identity(*m->second, *v, st.target_info()))
                    return nullptr;
            }
        }
    }
    // The return type takes part: A's return type is deduced against
    // P's ([temp.deduct.funcaddr]/1 — the whole function type). A
    // placeholder return (`auto`) deduces nothing.
    if (fr && tr && !type_contains_auto_anchor(*fr)) {
        if (!deduce_one(*fr, *tr)) return nullptr;
    }
    // Every template parameter ends bound: a pack nothing deduced is
    // the empty pack, a parameter nothing deduced takes its default
    // template argument ([temp.deduct]/5 — substituted with the
    // arguments bound so far), and anything else fails deduction.
    std::size_t tp_idx = 0;
    for (const auto& p : tps.children) {
        if (!p) continue;
        const std::string_view nm = order[tp_idx++];
        if (nm.empty()) continue;   // its default was substituted, or is, for the key
        if (pack_names.count(nm)) {
            // No target and a pack a later call could still extend:
            // not identified yet (#992).
            if (!target_ft && !allow_deducible_pack) return nullptr;
            pack_mapping[nm];
            continue;
        }
        auto it = mapping.find(nm);
        if (it != mapping.end() && it->second) continue;
        const std::size_t def_idx =
            p->kind == NodeKind::TemplateTypeParam ? 1 : 2;
        if (p->children.size() <= def_idx || !p->children[def_idx]) {
            return nullptr;
        }
        SubstitutionResult sr = substitute(*p->children[def_idx], mapping, st.target_info());
        if (!sr.ok || !sr.tree) return nullptr;
        storage.push_back(std::move(sr.tree));
        mapping[nm] = storage.back().get();
    }
    // Pack names never live in the scalar map.
    for (std::string_view pn : pack_names) mapping.erase(pn);
    if (request_key_is_dependent(mapping, pack_mapping)) return nullptr;
    // [temp.deduct.general]/8, [over.over]/3: with these arguments the signature is well-formed and
    // the constraints hold.
    {
        const SubstitutionContext written_in(written_scope(cand, st));
        if (used_template_default_prunes(*td, mapping, pack_mapping, st, cand.owning_scope, explicit_args)
            || function_template_signature_prunes(*td, mapping, pack_mapping, st, cand.owning_scope)) return nullptr;
        const long waited_before = class_requests_waited_for();
        const ConstraintResult holds = cand.associated_constraints()
            ? evaluate_associated_constraints(cand.associated_constraints(), mapping, pack_mapping, st, cand.owning_scope)
            : ConstraintResult{};
        if (holds.undecided && waits && class_requests_waited_for() != waited_before) *waits = true;
        if (!holds.satisfied && !holds.undecided) return nullptr;
    }
    if (target_ft && !registry) {
        // What the arguments tell of the type is the target's: a return type that names no
        // parameter was not compared.
        const auto differs = [&](const Node& written, const Node& wanted) {
            const SubstitutionResult made = substitute(written, mapping, pack_mapping, st.target_info());
            return made.ok && made.tree && type_fully_read(made.tree.get()) && type_fully_read(&wanted)
                && !type_contains_auto_anchor(*made.tree) && !same_type(*made.tree, wanted, st);
        };
        if (fr && tr && differs(*fr, *tr)) return nullptr;
        for (std::size_t i = 0; i < fp.size(); ++i) if (differs(*fp[i], *tp[i])) return nullptr;
        if (target_ft->is_noexcept && !wrapped->is_noexcept
            && std::none_of(wrapped->children.begin(), wrapped->children.end(),
                            [](const NodePtr& c) { return c && c->kind == NodeKind::NoexceptSpec; })) return nullptr;
    }
    // A PROBE (overload resolution ranking an argument, no registry)
    // stops at "deduction succeeds": it must not file instances for
    // candidates that may lose.
    if (!registry || !diagnostics) {
        // The type alone, for a question that comes before the instance.
        if (signature && fr && !type_contains_auto_anchor(*fr)) {
            // `noexcept(c)` is a part of the type, and `c` waits for the instance.
            if (std::any_of(wrapped->children.begin(), wrapped->children.end(), [](const NodePtr& c) {
                    return c && c->kind == NodeKind::NoexceptSpec && !c->children.empty()
                        && c->keyword_id == KeywordId::Invalid;
                })) return nullptr;
            Declaration pattern;
            pattern.kind = DeclKind::Function;
            pattern.ast_node = const_cast<Node*>(wrapped);
            const NodePtr type = function_type_of(pattern, *wrapped);
            if (type) pin_type_names(st, *type, cand.owning_scope);      // it is read elsewhere
            SubstitutionResult sr = type
                ? substitute(*type, mapping, pack_mapping, st.target_info()) : SubstitutionResult{};
            if (!sr.ok || !sr.tree || tree_has_dependent_name_ref(*sr.tree)) return nullptr;
            // `typename P<C>::t` is what the instance `P<char>` says it is.
            const auto of_instance = [](auto&& self, const Node& n) -> bool {
                return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
                    return c && ((n.kind == NodeKind::QualifiedName && c != n.children.back()
                                  && c->kind == NodeKind::TemplateId) || self(self, *c));
                });
            };
            if (of_instance(of_instance, *sr.tree)) return nullptr;
            *signature = std::move(sr.tree);
        }
        return &cand;
    }
    OperandTypeMemoSuspend operand_memo_off;
    const Declaration* inst = instantiate_on_demand(
        *td, mapping, pack_mapping, st, *registry, *diagnostics);
    if (!inst || !inst->ast_node) return nullptr;
    // [over.over]/1 — the specialisation's type must BE the target.
    if (target_ft && !signature_is(*inst, *target_ft, st)) {
        return nullptr;
    }
    return inst;
}

// The function-name operand under `&` / parentheses, or null.
Node* function_name_operand(Node& e) {
    Node* x = &e;
    for (int g = 0; x && g < 4; ++g) {
        if (x->kind == NodeKind::ParenExpr && x->children.size() == 1) {
            x = x->children[0].get();
            continue;
        }
        if (x->kind == NodeKind::UnaryOp && x->punct_id == PunctuatorId::Amp
            && x->children.size() == 1) {
            x = x->children[0].get();
            continue;
        }
        break;
    }
    if (!x) return nullptr;
    if (x->kind == NodeKind::NameRef || x->kind == NodeKind::TemplateId
        || x->kind == NodeKind::QualifiedName) {
        return x;
    }
    return nullptr;
}

bool is_function_like(const Declaration* d) {
    if (!d) return false;
    if (d->template_decl_node) {
        const Node* w = template_wrapped_decl(*d->template_decl_node);
        return w && (w->kind == NodeKind::FuncDef
                     || w->kind == NodeKind::FuncDecl);
    }
    return d->kind == DeclKind::Function && d->ast_node
        && (d->ast_node->kind == NodeKind::FuncDef
            || d->ast_node->kind == NodeKind::FuncDecl);
}

}  // namespace w73_over_over

// #2215: redeclarations of one ordinary function do not form an
// overload set. Without a target type (notably auto), collapse them
// through the same read-only query used by expression type inference.
bool pin_single_non_template_function(SymbolTable& st, Node& operand,
                                      const Scope* scope) {
    using namespace w73_over_over;
    Node* name = function_name_operand(operand);
    if (!name || name->resolved_decl || name->kind == NodeKind::TemplateId
        || name->is_dependent)
        return false;
    LookupRequest req;
    if (name->kind == NodeKind::NameRef) req.path = {name->text};
    else {
        for (const auto& child : name->children) {
            if (!child || child->kind != NodeKind::NameRef) return false;
            req.path.push_back(child->text);
        }
    }
    req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    apply_global_qualifier(st, *name, req);
    LookupResult res = lookup_declared_before(st, req, name->tu_order);   // #2612
    if (res.is_ambiguous || res.candidates.size() < 2) return false;
    const Declaration* function = single_ordinary_function(res.candidates, *name, st.target_info());
    if (!function || name->resolved_decl == function) return false;
    name->resolved_decl = function;
    if (name->kind == NodeKind::QualifiedName && !name->children.empty())
        name->children.back()->resolved_decl = function;
    ++resolve_overloads_change_count;
    return true;
}

namespace {

// Select by target and PIN. `operand` is the expression (`&f<int>`,
// `twice`, `(g)`); `target_type` any spelling of a pointer / reference
// to function, or a function type. Returns true when it pinned
// something new.
// The core. `registry == nullptr` is the PROBE: answers whether the
// set has a viable member for the target without instantiating (the
// returned Declaration is then the template, not a specialisation).
// `*applies` (optional) is set when the operand is a function-name set
// this rule owns — one that contains a function template, or more
// than one function.
const Declaration* select_by_target_core(SymbolTable& st,
                                         InstanceRegistry* registry,
                                         Diagnostics* diagnostics,
                                         Node* x, const Node& target_type,
                                         const Scope* target_scope,
                                         const Scope* name_scope,
                                         bool* applies,
                                         bool* ambiguous = nullptr) {
    using namespace w73_over_over;
    if (applies) *applies = false;
    if (!x) return nullptr;
    // TWO scopes (w73 r2). The TARGET type is spelled where it was
    // declared — a parameter in its callee's scope — while the operand
    // NAMES the overload set visible at the point of use ([over.over]/1:
    // "the set of functions named"): a callee namespace's own set of
    // the same name is not the argument's set.
    bool member_target = false;
    const Node* ft = target_function_type(&target_type, st, target_scope,
                                          registry, &member_target);
    if (!ft && name_scope != target_scope) {
        ft = target_function_type(&target_type, st, name_scope, registry,
                                  &member_target);
    }
    if (!ft) return nullptr;
    // A template-id already identified is that one function: ranking asks for
    // its type, `f<long>` is no `void (*)(int)`. Dropping `noexcept` is a
    // conversion, which the type-based ranking orders.
    if (const Declaration* d = x->resolved_decl;
        !registry && !member_target && x->kind == NodeKind::TemplateId && d && d->ast_node
        && d->kind == DeclKind::Function && !d->template_decl_node
        && (d->ast_node->kind == NodeKind::FuncDef || d->ast_node->kind == NodeKind::FuncDecl)) {
        if (d->ast_node->is_noexcept != ft->is_noexcept) return nullptr;
        if (applies) *applies = true;
        return signature_is(*d, *ft, st) ? d : nullptr;
    }
    // The name, the explicit arguments, the set.
    const Node* explicit_args = explicit_template_args_of(*x);
    Node* name = x;
    if (x->kind == NodeKind::TemplateId) {
        if (x->children.empty() || !x->children[0]) return nullptr;
        name = x->children[0].get();
    }
    if (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName)
        return nullptr;
    LookupRequest req;
    req.path = callee_path(*name, st);
    if (req.path.empty()) return nullptr;
    req.from_scope =
        const_cast<Scope*>(name_scope ? name_scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    apply_global_qualifier(st, *name, req);
    LookupResult res = lookup_declared_before(st, req, name->tu_order);   // #2612
    std::vector<const Declaration*> cands;
    bool any_template = false;
    for (const Declaration* d : res.candidates) {
        if (!is_function_like(d)) {
            // A variable, a type, a member — not a function name.
            return nullptr;
        }
        if (d->is_specialization) continue;
        // [over.over]/3 — a non-static member function matches a target of
        // pointer-to-member-function type, any other one a pointer or a
        // reference to function.
        if (member_target
            != (d->owning_scope && d->owning_scope->kind == ScopeKind::Class
                && !d->is_static_member))
            continue;
        if (std::find(cands.begin(), cands.end(), d) != cands.end()) continue;
        if (d->template_decl_node) any_template = true;
        cands.push_back(d);
    }
    if (cands.empty()) return nullptr;
    // A set of ordinary member functions is the lowering's (#690).
    if (member_target && !any_template) return nullptr;
    // A lone non-template with no explicit arguments already decays
    // ([conv.func]); a non-template set is the IR's #690 route. Only a
    // set this phase must DEDUCE into is ours — plus a mixed set, where
    // [over.over]/4 decides.
    if (!any_template && cands.size() < 2) {
        // w73 r2 — the PROBE also owns a lone non-template whose
        // signature IS the target after alias reduction ([over.over]/1's
        // simplest case: `tab` at `basic_ostream& (*)(basic_ostream&)`
        // spelled through an alias, which the type-based ranking does
        // not see through). A mismatch stays with ordinary ranking —
        // the probe never rejects a lone function (a conversion the
        // structural compare misses must not turn viable into not).
        if (registry || explicit_args || cands.empty()
            || cands.front()->template_decl_node
            || !cands.front()->ast_node
            // A `noexcept` function at a potentially-throwing target is
            // the [conv.fctptr] conversion, not the identity — ranked by
            // the type-based path, which already orders it below an
            // exact `noexcept` candidate (overload_fn_ptr_noexcept).
            || cands.front()->ast_node->is_noexcept != ft->is_noexcept
            || !signature_is(*cands.front(), *ft, st)) {
            return nullptr;
        }
        if (applies) *applies = true;
        return cands.front();
    }
    if (applies) *applies = true;
    std::vector<const Declaration*> plain, specs, spec_tpl;
    bool waits = false;   // for the instance of a class that a constraint names
    for (const Declaration* d : cands) {
        if (!d->template_decl_node) {
            if (explicit_args) continue;  // f<…> names templates only
            if (signature_is(*d, *ft, st)) plain.push_back(d);
            continue;
        }
        // #3327 — a forward declaration and the definition declare ONE
        // template ([basic.def]/1); the definition answers for both.
        if (std::any_of(cands.begin(), cands.end(),
                        [&](const Declaration* other) {
                            return other->owning_scope == d->owning_scope
                                && function_template_definition_of(d, other);
                        })) {
            continue;
        }
        if (const Declaration* inst = deduce_from_target(
                *d, explicit_args, ft, st, registry, diagnostics, false, nullptr, &waits)) {
            // The probe (no registry) gets the TEMPLATE back; it is
            // ordered below exactly like the pick, so a set that is
            // ambiguous for THIS target is not viable here (w73 r2,
            // [over.over]/4) instead of reading the first deduction.
            if (std::find(specs.begin(), specs.end(), inst) == specs.end()) {
                specs.push_back(inst);
                spec_tpl.push_back(d);
            }
        }
    }
    const Declaration* pick = nullptr;
    if (registry && waits && plain.empty()) return nullptr;
    if (!registry && !plain.empty()) {
        // The same [over.over]/4 as the pick below: two distinct
        // entities of one signature tie.
        for (const Declaration* d : plain) {
            if (d != plain.front()
                && d->owning_scope != plain.front()->owning_scope) {
                return nullptr;
            }
        }
        return plain.front();
    }
    if (!plain.empty()) {
        // [over.over]/4. Redeclarations of one function collapse; two
        // distinct entities stay ambiguous.
        pick = plain.front();
        for (const Declaration* d : plain) {
            if (d->ast_node && d->ast_node->kind == NodeKind::FuncDef)
                pick = d;
        }
        for (const Declaration* d : plain) {
            if (d != pick && d->owning_scope != pick->owning_scope) {
                return nullptr;
            }
        }
    } else if (specs.size() == 1) {
        pick = specs.front();
    } else if (specs.size() > 1) {
        // [temp.func.order]: a unique most specialised template; of equally specialised ones the
        // more constrained (/6.2.2).
        const auto more_specialized = [&](const Declaration& a, const Declaration& b) {
            return is_more_specialized(*a.template_decl_node, *b.template_decl_node, st.target_info());
        };
        const auto wins = [&](const Declaration& a, const Declaration& b) {
            if (more_specialized(a, b)) return true;
            const Node& ta = *a.template_decl_node;
            const Node& tb = *b.template_decl_node;
            return !more_specialized(b, a) && constraints_may_order(ta, tb)
                && is_more_constrained(a.associated_constraints(), {}, {}, b.associated_constraints(), {}, {},
                                       st, a.owning_scope, ta.children[0].get(), tb.children[0].get());
        };
        for (std::size_t i = 0; i < specs.size() && !pick; ++i) {
            bool best = true;
            for (std::size_t j = 0; j < specs.size() && best; ++j) best = i == j || wins(*spec_tpl[i], *spec_tpl[j]);
            if (best) pick = specs[i];
        }
        if (!pick && ambiguous) *ambiguous = true;
    }
    return pick;
}

bool select_function_by_target(SymbolTable& st, InstanceRegistry& registry,
                               Diagnostics& diagnostics, Node& operand,
                               const Node& target_type,
                               const Scope* target_scope,
                               const Scope* name_scope) {
    Node* x = w73_over_over::function_name_operand(operand);
    if (!x) return false;
    const bool unique = pin_single_non_template_function(st, operand, name_scope);
    bool ambiguous = false;
    const Declaration* pick = select_by_target_core(
        st, &registry, &diagnostics, x, target_type, target_scope,
        name_scope, nullptr, &ambiguous);
    if (!pick && ambiguous && g_record_unviable
        && g_template_body_depth == 0) {
        // [over.over]/4 — two or more specialisations and no unique
        // most specialised template: ill-formed, never a pick. Recorded
        // like a non-viable call, so it is reported only once the
        // resolve fixpoint has converged (`report_unviable_calls`).
        UnviableCall rec;
        rec.loc.line = static_cast<std::uint32_t>(x->start_loc.line);
        rec.loc.column = static_cast<std::uint32_t>(x->start_loc.column);
        const Node* nm = x->kind == NodeKind::TemplateId
            ? x->children[0].get() : x;
        std::string text = nm && nm->kind == NodeKind::QualifiedName
                               && !nm->children.empty()
                               && nm->children.back()
            ? std::string(nm->children.back()->text)
            : std::string(nm ? nm->text : std::string_view{});
        rec.message = "address of overloaded function '" + text
                      + "' is ambiguous";
        g_unviable_calls.push_back(std::move(rec));
    }
    if (!pick) return unique;
    bool changed = x->resolved_decl != pick;
    x->resolved_decl = pick;
    if (x->kind == NodeKind::TemplateId && x->children[0]
        && x->children[0]->kind == NodeKind::NameRef) {
        x->children[0]->resolved_decl = pick;
    }
    if (x->kind == NodeKind::QualifiedName && !x->children.empty()
        && x->children.back()) {
        x->children.back()->resolved_decl = pick;
    }
    if (changed) ++resolve_overloads_change_count;
    return changed;
}

// [dcl.init.ref]/5: the pointer that a function name converts to is a prvalue,
// which no `F&` binds; `&f` is no function, which no `R (&)(A)` binds.
bool function_argument_binds(const Node& arg, const Node& param_type, SymbolTable& st,
                             const Scope* param_scope) {
    const auto peeled = [&](const Node* t) {
        return peel_type_alias_chain(ast_helpers::peel_cv(t), st, param_scope,
                                     st.instance_registry());
    };
    const Node* const p = ast_helpers::peel_cv(peeled(&param_type));
    if (!p || p->kind != NodeKind::ReferenceType || p->children.empty() || !p->children[0])
        return true;
    if (const NodePtr collapsed = collapsed_reference(*p, st, param_scope))
        return function_argument_binds(arg, *collapsed, st, param_scope);
    unsigned cv = 0;
    const Node* t = p->children[0].get();
    for (int hop = 0; t && hop < 64; ++hop) {
        cv |= top_cv_quals(*t);
        t = ast_helpers::peel_cv(t);
        const Node* const next = peeled(t);
        if (next == t) break;
        t = next;
    }
    if (!t) return true;
    if (t->kind == NodeKind::PointerType)
        return p->punct_id != PunctuatorId::Amp
            || ((cv & kCvConst) != 0 && (cv & kCvVolatile) == 0);
    const Node* const e = ast_helpers::peel_parens(&arg);
    return t->kind != NodeKind::FunctionType || !e || e->kind != NodeKind::UnaryOp;
}

}  // namespace

// w73 — [over.match.funcs] + [over.over]/1: an argument that names an
// overload set containing a function TEMPLATE (or several functions)
// has no type of its own; at a parameter of pointer / reference to
// function type its conversion is the identity when the set has a
// member for that target, and it is not viable otherwise. Returns
// kRankExact / kRankIncompat, or kRankNotASet (-2) when the rule does
// not apply and ordinary ranking decides.
// `f<int>`, `&n::f`: is the operand a function template that no target has chosen from yet?
bool names_function_template(const Node* operand) {
    const Node* const x = w73_over_over::function_name_operand(const_cast<Node&>(*operand));
    if (!x) return false;
    if (x->resolved_decl && !x->resolved_decl->template_decl_node) return false;
    const Node* const head = x->kind == NodeKind::TemplateId && !x->children.empty() ? x->children[0].get() : x;
    return head->resolved_decl && head->resolved_decl->template_decl_node && w73_over_over::is_function_like(head->resolved_decl);
}

namespace {

// Is `name`, written at `at`, the name of a class template whose template is around it?
static bool is_current_instantiation(const Node& name, const Scope* at) {
    if (name.kind != NodeKind::NameRef) return false;
    for (const Scope* s = at; s; s = s->parent)
        if (s->kind == ScopeKind::Class && s->owning_decl && s->owning_decl->template_decl_node
            && s->owning_decl->name == name.text) return true;
    return false;
}

// Is `type` the type `param`, written at `at` in the template of a class that has no instance yet,
// where the name of the class, `named` when it occurs, stands for any `O<...>`?
static bool same_in_some_instance(const Node& type, const Node& param, const Scope* at, bool& named) {
    if (is_current_instantiation(param, at)) {
        named = true;
        const Node* id = &type;
        if (id->kind == NodeKind::QualifiedName && !id->children.empty()) id = id->children.back().get();
        if (id && id->kind == NodeKind::TemplateId && !id->children.empty()) id = id->children[0].get();
        if (id && id->kind == NodeKind::QualifiedName && !id->children.empty()) id = id->children.back().get();
        return id && id->text == param.text;
    }
    return type.kind == param.kind && type.text == param.text && type.keyword_id == param.keyword_id
        && type.punct_id == param.punct_id && type.type_modifiers == param.type_modifiers
        && (type.is_noexcept || !param.is_noexcept)
        && type.children.size() == param.children.size()
        && std::equal(type.children.begin(), type.children.end(), param.children.begin(),
                      [&](const NodePtr& a, const NodePtr& b) {
                          return a && b ? same_in_some_instance(*a, *b, at, named) : !a && !b;
                      });
}

}  // namespace

int rank_function_set_argument(const Node& arg, const Node& param_type,
                               SymbolTable& st, const Scope* param_scope,
                               const Scope* call_scope) {
    Node* x = w73_over_over::function_name_operand(const_cast<Node&>(arg));
    if (!x) return -2;
    bool applies = false;
    const Declaration* d = select_by_target_core(
        st, nullptr, nullptr, x, param_type, param_scope, call_scope,
        &applies);
    if (d) return function_argument_binds(arg, param_type, st, param_scope) ? kRankExact : kRankIncompat;
    // `O& operator<<(O& (*)(O&))` of a class template `O`.
    bool of_template = false;
    if (const Node* const to = w73_over_over::target_function_type(&param_type, st, param_scope,
                                                                   st.instance_registry()))
        if (const NodePtr type = infer_operand_type(arg, st, call_scope))
            if (type->kind == NodeKind::FunctionType && !tree_has_dependent_name_ref(*type)
                && !names_function_template(&arg)
                && same_in_some_instance(*type, *to, param_scope, of_template) && of_template
                && function_argument_binds(arg, param_type, st, param_scope)) return kRankExact;
    return applies ? kRankIncompat : -2;
}

// w73 — [temp.arg.explicit]/4 with NO target: a template-id whose
// explicit arguments (plus defaults, plus empty trailing packs where
// `allow_empty_pack`) identify a single function template
// specialisation is an lvalue for that specialisation — its type is
// the specialisation's, so an argument `print<int>` at a DEDUCED
// parameter (`std::for_each`'s `F`) deduces `void (*)(int)`, and
// `auto p = &f<int>;` is `int (*)(int)` with the pack empty.
bool pin_single_specialization(SymbolTable& st, InstanceRegistry& registry,
                               Diagnostics& diagnostics, Node& operand,
                               const Scope* scope, bool allow_empty_pack) {
    using namespace w73_over_over;
    Node* x = function_name_operand(operand);
    if (!x) return false;
    if (x->kind != NodeKind::TemplateId)
        return pin_single_non_template_function(st, operand, scope);
    const Node* explicit_args = explicit_template_args_of(*x);
    if (!explicit_args || x->children.empty() || !x->children[0]) {
        return false;
    }
    // Already a specialisation: nothing to identify.
    if (x->resolved_decl && !x->resolved_decl->template_decl_node
        && x->resolved_decl->kind == DeclKind::Function) {
        return false;
    }
    const Node* name = x->children[0].get();
    if (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName)
        return false;
    LookupRequest req;
    req.path = callee_path(*name, st);
    if (req.path.empty()) return false;
    req.from_scope = const_cast<Scope*>(scope ? scope : &st.root());
    req.kind = LookupKind::Ordinary;
    req.tu = name->tu_index;
    apply_global_qualifier(st, *name, req);
    LookupResult res = lookup_declared_before(st, req, name->tu_order);   // #2612
    const Declaration* pick = nullptr;
    for (const Declaration* d : res.candidates) {
        if (!is_function_like(d)) return false;
        if (!d->template_decl_node || d->is_specialization) continue;
        const Declaration* inst = deduce_from_target(
            *d, explicit_args, nullptr, st, &registry, &diagnostics,
            allow_empty_pack);
        if (!inst) continue;
        if (pick && pick != inst) return false;  // not a single one
        pick = inst;
    }
    if (!pick) return false;
    const bool changed = x->resolved_decl != pick;
    x->resolved_decl = pick;
    if (x->children[0]->kind == NodeKind::NameRef) {
        x->children[0]->resolved_decl = pick;
    }
    if (changed) ++resolve_overloads_change_count;
    return changed;
}

// `auto`, `auto*`, `const auto&`, …: a declared type to deduce.
bool declares_placeholder_type(const Node& type) {
    const Node* t = &type;
    while ((t->kind == NodeKind::QualifiedType || t->kind == NodeKind::PointerType
            || t->kind == NodeKind::ReferenceType)
           && !t->children.empty() && t->children[0])
        t = t->children[0].get();
    return t->kind == NodeKind::ConstrainedAutoType
        || (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Auto);
}

namespace {

// A generic lambda without captures converts to a pointer to function by a template, whose arguments
// the type of the pointer gives ([expr.prim.lambda.closure]/11): makes that call operator.
void make_call_operator_for_target(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics,
                                   const Node& operand, const Node& target, const Scope* target_scope,
                                   const Scope* here) {
    bool of_member = false;
    const Node* const function = w73_over_over::target_function_type(&target, st, target_scope, &registry, &of_member);
    if (!function || of_member || tree_has_dependent_name_ref(*function)) return;
    const NodePtr type = infer_operand_type(operand, st, here, &registry);
    const Declaration* const closure = type ? class_instance_for_type(strip_cv_ref(*type), st, here, &registry) : nullptr;
    if (!closure || !closure->ast_node || !closure->introduced_scope
        || closure->ast_node->lambda_pointer_conversion != LambdaPointerConversion::Available) return;
    const auto* const operators = closure->introduced_scope->find_direct("operator()");
    for (std::size_t i = 0; operators && i < operators->size(); ++i)
        if (const Declaration* const d = (*operators)[i]; d && d->template_decl_node && !d->is_specialization)
            (void)w73_over_over::deduce_from_target(*d, nullptr, function, st, &registry, &diagnostics);
}

bool is_generic_lambda(const Node& operand) {
    const Node* const e = ast_helpers::peel_parens(&operand);
    if (!e || e->kind != NodeKind::LambdaExpr) return false;
    return std::any_of(e->children.begin(), e->children.end(), [](const NodePtr& part) {
        return part && (part->kind == NodeKind::TemplateParamList
            || (part->kind == NodeKind::ParamList && std::any_of(part->children.begin(), part->children.end(),
                    [](const NodePtr& p) {
                        return p && !p->children.empty() && p->children[0] && type_contains_auto_anchor(*p->children[0]); }))); });
}

// The function names in an initializer, each by the type of what it initializes ([over.over]/1.1,
// [dcl.init.list], [dcl.init.aggr]), or by the parameter of the constructor that takes it (/1.3).
struct NamesInInitializer {
    SymbolTable& st;
    InstanceRegistry& registry;
    Diagnostics& diagnostics;
    const Scope* here;

    bool takes_function(const Node& type, const Scope* scope) const {
        return w73_over_over::target_function_type(&type, st, scope, &registry) != nullptr;
    }

    void select(Node& init, const Node& type, const Scope* scope) const {
        if (init.kind == NodeKind::ParenGroup && init.children.size() == 1 && init.children[0]
            && init.children[0]->kind == NodeKind::ArgList) return select(*init.children[0], type, scope);   // `S s(f, 1);`
        const bool list = init.kind == NodeKind::InitList;
        if (!list && init.kind != NodeKind::ArgList) {
            const bool chosen =   // `S s(f);`
                for_constructor({&init}, nullptr, type, scope, /*direct=*/init.kind == NodeKind::ParenExpr);
            if (!chosen && (w73_over_over::function_name_operand(init) || is_generic_lambda(init)))
                select_function_by_target(st, registry, diagnostics, init, type, scope, here);
            make_call_operator_for_target(st, registry, diagnostics, init, type, scope, here);
            return;
        }
        if (init.children.empty() || !init.children[0]) return;
        if (takes_function(type, scope)) {
            if (init.children.size() == 1) select(*init.children[0], type, scope);
            return;
        }
        std::vector<Node*> clauses;
        for (const NodePtr& c : init.children) if (c) clauses.push_back(c.get());
        if (const Node* const element = list ? initializer_list_element(type, st, scope, &registry) : nullptr) {
            for (Node* const c : clauses) select(*c, *element, scope);
            return;
        }
        if (for_constructor(clauses, &init, type, scope, /*direct=*/true)) return;
        if (init.children[0]->kind == NodeKind::DesignatedInit) {
            const Node* const core = list_type_core(&type, st, scope, &registry);
            const Declaration* const cls = core ? class_instance_for_type(*core, st, scope, &registry) : nullptr;
            for (const Declaration* const m : semantics::own_data_members(cls, st)) for (NodePtr& c : init.children) {
                if (c && c->kind == NodeKind::DesignatedInit && c->children.size() == 2 && c->children[0] && c->children[1]
                    && c->children[0]->text == m->name && m->ast_node && !m->ast_node->children.empty() && m->ast_node->children[0])
                    select(*c->children[1], *m->ast_node->children[0], m->owning_scope);
            }
            return;
        }
        std::size_t pos = 0;
        (void)parts(init, pos, type, scope, true);
    }

    // A function name or a generic lambda, or a list with one.
    bool waits_for_a_target(const Node& clause) const {
        if (clause.kind == NodeKind::InitList)
            return std::any_of(clause.children.begin(), clause.children.end(),
                               [&](const NodePtr& c) { return c && waits_for_a_target(*c); });
        return names_overload_set(clause, st, here) || is_generic_lambda(clause);
    }

    // Has a constructor of `cls` a pointer to a function, `S(int (*)(int))`, as a parameter?
    bool some_constructor_takes_function(const Declaration& cls) const {
        const auto constructors = class_constructor_candidates(cls, &st);
        return std::any_of(constructors.begin(), constructors.end(), [&](const Declaration* d) {
            return d && d->ast_node && std::any_of(d->ast_node->children.begin(), d->ast_node->children.end(),
                                                   [&](const NodePtr& list) {
                return list && list->kind == NodeKind::ParamList
                    && std::any_of(list->children.begin(), list->children.end(), [&](const NodePtr& p) {
                           return p && p->kind == NodeKind::ParamDecl && !p->children.empty() && p->children[0]
                               && takes_function(*p->children[0], d->owning_scope); }); });
        });
    }

    // An object whose class is the one of a generic lambda, `l` or `static_cast<U&&>(u)`.
    bool is_generic_closure(const Node& clause) const {
        if (clause.kind == NodeKind::InitList || clause.kind == NodeKind::PackExpansion) return false;
        const NodePtr type = infer_operand_type(clause, st, here, &registry);
        const Declaration* const cls = type ? class_instance_for_type(strip_cv_ref(*type), st, here, &registry) : nullptr;
        const Declaration* const op = cls && cls->ast_node
            && cls->ast_node->lambda_pointer_conversion == LambdaPointerConversion::Available
            ? closure_call_operator(*cls) : nullptr;
        return op && op->is_template;
    }

    // `S(f)`, `S{f}`, or `S s = f` without a `list`, for a class with constructors: the best one
    // says what its arguments are. False: `type` is no such class, or no clause names a function
    // or is the object of a generic lambda.
    // `direct`: an explicit constructor counts.
    bool for_constructor(const std::vector<Node*>& clauses, const Node* list, const Node& type, const Scope* scope,
                         bool direct) const {
        const bool waits = std::any_of(clauses.begin(), clauses.end(), [&](const Node* c) { return waits_for_a_target(*c); });
        if (!waits && !st.has_generic_closures_as_pointers()) return false;
        const Node* const core = list_type_core(&type, st, scope, &registry);
        if (!core || core->kind == NodeKind::ArrayType || core->kind == NodeKind::BuiltinType
            || core->kind == NodeKind::PointerType) return false;
        const Declaration* const cls = class_instance_for_type(*core, st, scope, &registry);
        if (!cls || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl || !cls->introduced_scope
            || semantics::is_aggregate_class(cls)) return false;
        if (!waits && (!some_constructor_takes_function(*cls)
            || std::none_of(clauses.begin(), clauses.end(), [&](const Node* c) { return is_generic_closure(*c); }))) return false;
        const auto written_in = [&](const PickResult& pick) -> const Scope* {   // an inherited one: in the base
            const Declaration* const d = pick.template_decl ? pick.template_decl : pick.concrete;
            return d && d->owning_scope ? d->owning_scope : cls->introduced_scope;
        };
        NodePtr signature;
        if (list && list->kind == NodeKind::InitList) {   // [over.match.list]/1.1
            const PickResult pick = best_constructor(*cls, {list}, st, here, &registry);
            const Node* const whole = chosen_param_type(pick, 0, st, signature);
            if (const Node* const element = whole ? initializer_list_element(*whole, st, written_in(pick), &registry)
                                                  : nullptr) {
                for (Node* const c : clauses) select(*c, *element, written_in(pick));
                return true;
            }
            signature.reset();
        }
        const PickResult pick = best_constructor(*cls, {clauses.begin(), clauses.end()}, st, here, &registry,
                                                 /*allow_explicit=*/direct);
        for (std::size_t i = 0; i < clauses.size(); ++i) {
            const Node* const p = chosen_param_type(pick, i, st, signature);
            // A constructor that converts its argument is the one user-defined conversion ([over.best.ics]/4).
            if (p && (direct || takes_function(*p, written_in(pick)))) select(*clauses[i], *p, written_in(pick));
        }
        return true;
    }

    // The clauses from `pos` on for the parts of an array or of an aggregate, `whole` when the
    // list is its own. False: which part the next clause initializes is not known.
    bool parts(Node& list, std::size_t& pos, const Node& type, const Scope* scope, bool whole) const {
        const Node* const core = list_type_core(&type, st, scope, &registry);
        if (!core) return false;
        if (core->kind == NodeKind::ArrayType) {
            const Node* const bound = core->children.size() > 1 ? core->children[1].get() : nullptr;
            if (core->children.empty() || !core->children[0] || (!whole && (!bound || bound->kind != NodeKind::IntegerLit)))
                return false;
            for (long long i = 0; pos < list.children.size() && (whole || i < bound->int_value); ++i) {
                const std::size_t before = pos;
                if (!part(list, pos, *core->children[0], scope)) return false;
                if (whole && pos == before) return false;   // an element without parts takes no clause
            }
            return true;
        }
        const Declaration* const cls = class_instance_for_type(*core, st, scope, &registry);
        if (!cls || !cls->ast_node || !semantics::is_aggregate_class(cls)) return false;
        const std::vector<const Declaration*> bases = concrete_member_bases(cls, st, &registry);
        if (!verdict_bases_known(*cls, &bases)) return false;
        for (const Declaration* const b : bases) {
            Node name;
            name.kind = NodeKind::NameRef;
            name.text = b->name;
            name.resolved_decl = b;
            if (pos < list.children.size() && !part(list, pos, name, b->owning_scope)) return false;
        }
        for (const Declaration* const m : semantics::own_data_members(cls, st)) {
            if (pos >= list.children.size()) return true;
            if (!m->ast_node || m->ast_node->children.empty() || !m->ast_node->children[0]
                || !part(list, pos, *m->ast_node->children[0], m->owning_scope)) return false;
            if (cls->ast_node->keyword_id == KeywordId::Union) break;
        }
        return true;
    }

    bool part(Node& list, std::size_t& pos, const Node& type, const Scope* scope) const {
        Node* const clause = list.children[pos].get();
        if (!clause || clause->kind == NodeKind::PackExpansion || clause->kind == NodeKind::DesignatedInit) return false;
        // Between parentheses the braces of a part are not left out ([dcl.init.general]/16.6.2.2).
        if (clause->kind != NodeKind::InitList && list.kind != NodeKind::ArgList && !takes_function(type, scope)) {
            const Node* const core = list_type_core(&type, st, scope, &registry);
            if (!core) return false;
            const bool array = core->kind == NodeKind::ArrayType;
            const Declaration* const cls = array ? nullptr : class_instance_for_type(*core, st, scope, &registry);
            if (cls && for_constructor({clause}, nullptr, type, scope, /*direct=*/false)) {
                ++pos;
                return true;
            }
            if ((array && clause->kind != NodeKind::StringLit) || (cls && cls->introduced_scope)) {
                // An object of a class for the whole part, or the first of its parts
                // ([dcl.init.aggr]/14).
                // An array is no parameter of a conversion, and a lambda converts to no class.
                if (!array && !waits_for_a_target(*clause)
                    && !operand_provably_non_class(*clause, st, here, &registry)) {
                    const NodePtr from = infer_operand_type(*clause, st, here, &registry);
                    const Declaration* const object = from
                        ? class_instance_for_type(strip_cv_ref(*from), st, here, &registry) : nullptr;
                    if (!object || (object != cls && !is_derived_from(object, cls))) return false;
                    ++pos;
                    return true;
                }
                return parts(list, pos, type, scope, false);
            }
        }
        select(*clause, type, scope);
        ++pos;
        return true;
    }
};

}  // namespace

// w73 — the contexts that supply an [over.over] target.
void select_by_target_sites(SymbolTable& st, InstanceRegistry& registry,
                            Diagnostics& diagnostics, Node& node,
                            const Scope* here) {
    const NamesInInitializer names{st, registry, diagnostics, here};
    if (node.kind == NodeKind::VarDecl && node.children.size() >= 3
        && node.children[0] && node.children[2]) {
        names.select(*node.children[2], *node.children[0], here);
        return;
    }
    // `new P(f)`, `P(f)`, `P{f}`, and `p(f)` for the member `p`.
    if (node.kind == NodeKind::NewExpr && node.is_pack && node.children.size() == 3 && node.children[1] && node.children[2]) {
        names.select(*node.children[2], *node.children[1], here);   // `new (p) P(f)`
        return;
    }
    if ((node.kind == NodeKind::NewExpr || node.kind == NodeKind::CallExpr || node.kind == NodeKind::MemInit)
        && node.children.size() == 2 && node.children[0] && node.children[1]
        && (node.children[1]->kind == NodeKind::ArgList || node.children[1]->kind == NodeKind::InitList)) {
        const Declaration* const d = node.children[0]->resolved_decl;
        if (node.kind == NodeKind::MemInit) {
            if (d && d->kind == DeclKind::Variable && d->ast_node && !d->ast_node->children.empty() && d->ast_node->children[0])
                names.select(*node.children[1], *d->ast_node->children[0], d->owning_scope);
            else if (d && d->kind == DeclKind::Type)   // a base, or the class itself
                names.select(*node.children[1], *node.children[0], here);
            return;
        }
        if (node.kind == NodeKind::NewExpr || (d && d->kind == DeclKind::Type)) {
            names.select(*node.children[1], *node.children[0], here);
            return;
        }
    }
    // `return e;` copy-initialises the result object of the function's
    // declared return type ([stmt.return]/2). Visited from the FuncDef
    // (post-order: the body is already resolved), not descending into a
    // nested lambda or local class, whose returns have their own type.
    if (node.kind == NodeKind::FuncDef && node.children.size() >= 4
        && node.children[0]) {
        const Node& ret_t = *node.children[0];
        if (ret_t.kind == NodeKind::BuiltinType) return;
        std::vector<std::pair<Node*, const Scope*>> work;   // with the innermost block around it
        for (std::size_t i = 3; i < node.children.size(); ++i) {
            if (node.children[i]) work.push_back({node.children[i].get(), here});
        }
        while (!work.empty()) {
            auto [n, at] = work.back();
            work.pop_back();
            if (const Scope* const own = st.scope_for(n)) at = own;
            if (n->kind == NodeKind::LambdaExpr
                || n->kind == NodeKind::ClassDecl
                || n->kind == NodeKind::FuncDef) {
                continue;
            }
            if (n->kind == NodeKind::ReturnStmt && !n->children.empty()
                && n->children[0]) {
                NamesInInitializer{st, registry, diagnostics, at}.select(*n->children[0], ret_t, here);
                continue;
            }
            for (auto& c : n->children) {
                if (c) work.push_back({c.get(), at});
            }
        }
        return;
    }
    // A default argument initialises its parameter ([dcl.fct.default]).
    if (node.kind == NodeKind::ParamDecl && node.children.size() >= 3
        && node.children[0] && node.children.back()) {
        names.select(*node.children.back(), *node.children[0], here);
        return;
    }
    // [over.over]/1 — the target of an explicit type conversion
    // (`static_cast<T>(e)` and the cast notation `(T)e`, one kind).
    if ((node.kind == NodeKind::NamedCast || node.kind == NodeKind::CastExpr) && node.children.size() >= 2
        && node.children[0]
        && node.children[1]) {
        if (!names.for_constructor({node.children[1].get()}, nullptr, *node.children[0], here, /*direct=*/true))
            select_function_by_target(st, registry, diagnostics,
                                      *node.children[1], *node.children[0],
                                      here, here);
        make_call_operator_for_target(st, registry, diagnostics, *node.children[1], *node.children[0], here, here);
        return;
    }
    if (node.kind == NodeKind::BinaryOp && node.children.size() == 2
        && node.punct_id == PunctuatorId::Assign && node.children[1]
        && (w73_over_over::function_name_operand(*node.children[1])
            || ast_helpers::peel_parens(node.children[1].get())->kind == NodeKind::LambdaExpr)) {
        if (NodePtr lt = infer_type(*node.children[0], st, here)) {
            select_function_by_target(st, registry, diagnostics,
                                      *node.children[1], *lt, here, here);
            make_call_operator_for_target(st, registry, diagnostics, *node.children[1], *lt, here, here);
        }
        return;
    }
    if (node.kind == NodeKind::BinaryOp && node.children.size() == 2
        && node.resolved_decl && node.resolved_decl->ast_node
        && !node.is_reversed_operands) {
        // An overloaded operator: a member takes the right operand as
        // its one parameter, a free function both operands in order.
        const Node& fd = *node.resolved_decl->ast_node;
        if ((fd.kind != NodeKind::FuncDef && fd.kind != NodeKind::FuncDecl)
            || fd.children.size() < 3 || !fd.children[2]
            || fd.children[2]->kind != NodeKind::ParamList) {
            return;
        }
        std::vector<const Node*> ptypes;
        for (const auto& pd : fd.children[2]->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.empty()) return;
            ptypes.push_back(pd->children[0].get());
        }
        // The parameter types are spelled in the operator's own scope;
        // the operand names its set at the use (w73 r2).
        const Scope* callee_scope = node.resolved_decl->owning_scope
            ? node.resolved_decl->owning_scope : here;
        const std::size_t first = ptypes.size() == 1 ? 1 : 0;
        for (std::size_t i = 0; i < ptypes.size() && first + i < 2; ++i) {
            Node* opnd = node.children[first + i].get();
            if (!opnd || !ptypes[i]
                || !w73_over_over::function_name_operand(*opnd)) {
                continue;
            }
            select_function_by_target(st, registry, diagnostics, *opnd,
                                      *ptypes[i], callee_scope, here);
        }
        return;
    }
    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2
        && node.children[1]
        && node.children[1]->kind == NodeKind::ArgList) {
        const Declaration* d = node.resolved_decl;
        if (!d || !d->ast_node) return;
        const Node& fd = *d->ast_node;
        if ((fd.kind != NodeKind::FuncDef && fd.kind != NodeKind::FuncDecl)
            || fd.children.size() < 3 || !fd.children[2]
            || fd.children[2]->kind != NodeKind::ParamList) {
            return;
        }
        // A member call's receiver is not in the ArgList.
        const Node& pl = *fd.children[2];
        std::vector<const Node*> ptypes;
        for (const auto& pd : pl.children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->is_pack || pd->children.empty()) break;
            ptypes.push_back(pd->children[0].get());
        }
        // As for an operator: the target through the callee's scope,
        // the argument's name through the call site's (w73 r2).
        const Scope* callee_scope = d->owning_scope ? d->owning_scope : here;
        Node& args = *node.children[1];
        for (std::size_t i = 0; i < args.children.size() && i < ptypes.size();
             ++i) {
            if (!args.children[i] || !ptypes[i]) continue;
            names.select(*args.children[i], *ptypes[i], callee_scope);
        }
    }
}

}  // namespace overload_internal

const Declaration* function_of_type(SymbolTable& st, const Node& operand, const Node& type,
                                    const Scope* type_scope, const Scope* scope) {
    Node* const x = overload_internal::w73_over_over::function_name_operand(const_cast<Node&>(operand));
    return x ? overload_internal::select_by_target_core(st, nullptr, nullptr, x, type, type_scope, scope, nullptr) : nullptr;
}
