#!/bin/bash
# self-interp-rung.sh <p1|p2|p3|p4|p5|p6|p7|parser|tparser|scopes|resolve|instantiate|lower|execute> [outdir]
#
# Execution ladder: run ONE of cpplet's own modules under cpplet's own CPS
# interpreter.  Each rung is a small driver program (tools/self-interp/probes/)
# that calls the module's real public entry point on in-memory data, merged
# with that module's real source TUs:
#
#     ./cpplet --program --execute -I std -I src <probe> <module TUs...>
#
# Exit-code convention (#901): 42 = the probe ran to the end and every assert
# held; 50,51,... = a numbered assert failed; 1 = a cpplet diagnostic or an
# interpreter trap.  With HOST=1 (see below) the probe is first built by the host
# compiler, linked against build/'s objects of the same TU set and run;
# it must return 42 there before the cpplet run starts, so the expected
# value is established independently of cpplet (#1938 — this header used
# to claim that step unconditionally although the script never did it).
#
# Env pass-through worth knowing: CPPLET_TRACE_CALLS=1 prints every entered
# function to stderr — keep the log, an earlier trap line can be an ADVANCE
# (count `try_apply_at` entries against the previous run).
#
# Times on an idle machine, 2026-08-26: p1/p2 ~1s, p3/p6/p7 ~7-8s,
# p4/p5 ~18-20s, parser ~270s (traced or not); scopes is the parser's TU set
# plus the semantics front's link closure, so expect several times that.
# lower (2026-09-27, Mac, 157 TUs): ~5 min. It traps on main with
# "function 'close_around' has no body" — lower_collect.cpp binds an
# out-of-line definition of a NESTED class's member written inside a
# namespace (`int O::F::g() {}` in `namespace n`, lower_byval.cpp's
# `Lowerer::FullExprFrame::*`) by a qualifier lookup from the GLOBAL
# scope, so the body is dropped silently; with that lookup started
# from the namespace the rung passes (rc=42, 263 s).
# execute (2026-09-27, Mac, 160 TUs; HOST=1 passes, rc=42): 325 s. It
# traps on main with "FieldAccess parent is not a struct value: field #0
# (__store_) of class variant<…>" in `variant::operator=` called from
# interp_ops.cpp:283 (`out.payload = cond ? (lu < ru) : (lc < rc);`):
# the bool -> ir::Value::payload conversion through variant's converting
# ctor TEMPLATE is skipped and the raw bool is bound to `const variant&`.
# Cause: an earlier site in the same TU, `std::less<Value*>{}(L, R)`
# (a call on a braced functor temporary), fails the AST-side deduction
# of the ctor template, and lower_call.cpp's `ctor_tmpl_conv_misses_`
# memoises that miss under the IR key (variant, bool) — every later
# bool site in the TU inherits it (twin: run/local/w50-twin/t34.cpp).

set -u
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
cd "$root" || exit 1

rung=${1:-}
outdir=${2:-${TMPDIR:-/tmp}/self-interp-rung}
probes=tools/self-interp/probes

case "$rung" in
p1)     probe=$probes/p1_source_character_mapper.cpp
        tus=(src/lexer/source_character_mapper.cpp) ;;
p2)     probe=$probes/p2_line_splicer.cpp
        tus=(src/lexer/line_splicer.cpp) ;;
p3)     probe=$probes/p3_preprocessing_token_lexer.cpp
        tus=(src/lexer/preprocessing_token_lexer.cpp
             src/diagnostics/diagnostics.cpp) ;;
p4)     probe=$probes/p4_preprocessor.cpp
        tus=(src/preprocessor/preprocessor.cpp
             src/preprocessor/expression_evaluator.cpp
             src/lexer/source_character_mapper.cpp
             src/lexer/line_splicer.cpp
             src/lexer/preprocessing_token_lexer.cpp
             src/diagnostics/diagnostics.cpp) ;;
p5)     probe=$probes/p5_literal_escape_resolver.cpp
        tus=(src/lexer/literal_escape_resolver.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/diagnostics/diagnostics.cpp) ;;
p6)     probe=$probes/p6_string_literal_concatenator.cpp
        tus=(src/lexer/string_literal_concatenator.cpp
             src/diagnostics/diagnostics.cpp) ;;
p7)     probe=$probes/p7_token_lexer.cpp
        tus=(src/lexer/token_lexer.cpp
             src/diagnostics/diagnostics.cpp) ;;
parser) probe=$probes/parser_rule_fixpoint.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/scope.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp) ;;
# The parser on a template declaration (the instantiate rung's trap,
# isolated to the parser's own TU set).
tparser) probe=$probes/parser_template_decl.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/scope.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/lexer/token_lexer.cpp) ;;
# The semantics front. The TU list is the LINK closure of build_scopes, not a
# wish list: every entry was added because the HOST link asked for it (see the
# probe's header comment). scope_builder reaches infer_type / the constraint
# evaluator / the instantiator, so the closure is most of src/semantics.
scopes) probe=$probes/scopes_build.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload.cpp
             src/semantics/resolver.cpp
             src/semantics/scope.cpp
             src/semantics/scope_builder.cpp
             src/semantics/specialize.cpp
             src/semantics/substitute.cpp
             src/semantics/symbol_table.cpp
             src/ir/ir.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/token_lexer.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp) ;;
# The resolve segment: the scopes rung's TU set plus resolve_overloads's
# own link closure (the callable-object selector; extend from the HOST
# link's unresolved symbols, never from a wish list).
resolve) probe=$probes/resolve_overloads.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload.cpp
             src/semantics/resolver.cpp
             src/semantics/scope.cpp
             src/semantics/scope_builder.cpp
             src/semantics/specialize.cpp
             src/semantics/substitute.cpp
             src/semantics/symbol_table.cpp
             src/ir/ir.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/token_lexer.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/ir/callable_select.cpp
             src/semantics/key_id.cpp
             src/semantics/abbreviated_templates.cpp
             src/semantics/resolve_auto.cpp
             src/semantics/bind_capture_types.cpp
             src/semantics/lower_lambdas.cpp) ;;
# The instantiation segment: the resolve rung's TU set (its link closure
# is a superset of instantiate_all's).
instantiate) probe=$probes/instantiate_templates.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload.cpp
             src/semantics/resolver.cpp
             src/semantics/scope.cpp
             src/semantics/scope_builder.cpp
             src/semantics/specialize.cpp
             src/semantics/substitute.cpp
             src/semantics/symbol_table.cpp
             src/ir/ir.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/token_lexer.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/ir/callable_select.cpp
             src/semantics/key_id.cpp
             src/semantics/abbreviated_templates.cpp
             src/semantics/resolve_auto.cpp
             src/semantics/bind_capture_types.cpp
             src/semantics/lower_lambdas.cpp) ;;
# The lowering segment (AST -> Tree IR): the instantiate rung's TU set
# with src/ir/*.cpp in place of its two ir TUs (ir.cpp, callable_select.cpp
# are in the glob). The HOST link of the probe against exactly this set
# resolves every symbol (2026-09-27).
lower)  probe=$probes/lower_tree_ir.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload.cpp
             src/semantics/resolver.cpp
             src/semantics/scope.cpp
             src/semantics/scope_builder.cpp
             src/semantics/specialize.cpp
             src/semantics/substitute.cpp
             src/semantics/symbol_table.cpp
             src/ir/*.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/token_lexer.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/semantics/key_id.cpp
             src/semantics/abbreviated_templates.cpp
             src/semantics/resolve_auto.cpp
             src/semantics/bind_capture_types.cpp
             src/semantics/lower_lambdas.cpp) ;;
# The execution segment (Tree IR -> the CPS interpreter running a guest
# program): the lower rung's TU set plus the interpreter, its operator
# helpers and the default runtime host — the RUN block of run_pipeline.
execute) probe=$probes/execute_program.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload.cpp
             src/semantics/resolver.cpp
             src/semantics/scope.cpp
             src/semantics/scope_builder.cpp
             src/semantics/specialize.cpp
             src/semantics/substitute.cpp
             src/semantics/symbol_table.cpp
             src/ir/*.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/token_lexer.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/semantics/key_id.cpp
             src/semantics/abbreviated_templates.cpp
             src/semantics/resolve_auto.cpp
             src/semantics/bind_capture_types.cpp
             src/semantics/lower_lambdas.cpp
             src/backends/cps_interp/cps_interp.cpp
             src/backends/interp_ops.cpp
             src/runtime/default_runtime_host.cpp) ;;
*)      echo "usage: $0 <p1|p2|p3|p4|p5|p6|p7|parser|tparser|scopes|resolve|instantiate|lower|execute> [outdir]" >&2; exit 2 ;;
esac

[ -x ./cpplet ] || { echo "no ./cpplet — run make first" >&2; exit 2; }
mkdir -p "$outdir" || exit 1

# HOST=1 (#1938) — the host oracle: compile the probe with the host compiler
# and link it against build/'s objects of EXACTLY the rung's TU set (the
# probe is its own `main`, so build/main.o is never linked), then run it.
# It must print rc=42 — the probe's asserts hold on the real compiler — or
# the rung's verdict under cpplet means nothing; a link error here also
# means the TU list is not the link closure; HOST=only stops after it.
# Opt-in because it needs a
# current `make` (build/ must match src/) and adds a link.
if [ "${HOST:-0}" = 1 ] || [ "${HOST:-0}" = only ]; then
    objs=()
    for tu in "${tus[@]}"; do
        o=build/${tu#src/}; o=${o%.cpp}.o
        [ -f "$o" ] || { echo "HOST=1: missing $o — run make first" >&2; exit 2; }
        objs+=("$o")
    done
    ${CXX:-c++} -std=c++17 -O1 -Isrc -c "$probe" -o "$outdir/$rung.host.o" \
        && ${CXX:-c++} -o "$outdir/$rung.host" "$outdir/$rung.host.o" "${objs[@]}" \
        || { echo "rung=$rung HOST build FAILED" >&2; exit 2; }
    "$outdir/$rung.host" > "$outdir/$rung.host.out" 2>&1
    hrc=$?
    echo "rung=$rung host rc=$hrc  (42 = the probe holds on the host)"
    [ "$hrc" -eq 42 ] || exit "$hrc"
    [ "$HOST" = only ] && exit 42
fi

t0=$(date +%s)
./cpplet --program --execute -I std -I src "$probe" "${tus[@]}" \
    > "$outdir/$rung.out" 2> "$outdir/$rung.err"
rc=$?
t1=$(date +%s)

echo "rung=$rung rc=$rc secs=$((t1 - t0)) tus=${#tus[@]} outdir=$outdir  (42 = passed)"
# Skip CPPLET_TRACE_CALLS noise so the real last line is visible either way.
last=$(grep -v '^\[call\]' "$outdir/$rung.err" | tail -1)
[ -n "$last" ] && echo "last stderr: $last"
exit $rc
