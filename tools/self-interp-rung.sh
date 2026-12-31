#!/bin/bash
# self-interp-rung.sh <p1|p2|p3|p4|p5|p6|p7|parser|tparser|scopes|resolve|instantiate|lower|execute|driver> [outdir]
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
# tparser / resolve / instantiate (2026-09-27): the parser on REAL tokens,
# then `resolve` (run_pipeline up to the overload/instantiation fixpoints)
# and `instantiate` (143 TUs, ~170 s on the server) — mechanism 9 = #1890.
# lower (2026-09-27, 157 TUs, ~250 s on the server): lower_to_ir over the
# whole front end — mechanism 10 = #1922 (an out-of-line definition of a
# NESTED class's member written inside a namespace was bound by a
# qualifier lookup from the GLOBAL scope and dropped silently).
# execute (2026-09-27, 160 TUs, ~270 s on the server, 711–766 s on the Mac;
# HOST=1 passes, rc=42): the CPS interpreter running a guest program under
# cpplet — the LAST pipeline segment. Mechanism 11 = #1940 (a call on a
# braced functor temporary pinned to the class, its deduction miss cached
# under the IR key so every later bool → variant site of the TU bound the
# raw scalar), then #1941 and 57fd4cc0 (class values relocated instead of
# deep-copied along the return / aggregate-element / conditional paths).
# All six rungs pass since 57fd4cc0 (2026-09-28); the server gate runs them
# all, so a rung that regresses is a landing REJECT.
# driver (2026-09-28, w57): NO probe — cpplet's OWN `main` (src/main.cpp ->
# driver::run -> run_pipeline -> the CPS interpreter), i.e. EVERY
# src/**/*.cpp (the whole-program ladder's 198-TU list, passed through an
# `@file` response file), executing a guest `int main() { return 42; }`
# written to the outdir as hello.cpp, with the inner argv
#     -- --execute -I <abs std> <abs outdir/hello.cpp>
# The outer cpplet's exit code IS the inner cpplet's (main returns
# driver::run's rc, which is the guest's), so 42 = the milestone. The HOST
# oracle for this rung is simply `./cpplet --execute hello.cpp` = 42 (there
# is no probe to link; HOST=1 runs exactly that).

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
             src/gnu_builtins.cpp
             src/lexer/source_character_mapper.cpp
             src/lexer/line_splicer.cpp
             src/lexer/preprocessing_token_lexer.cpp
             src/lexer/literal_escape_resolver.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/diagnostics/diagnostics.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp
             src/target/predefine_macros.cpp) ;;
p5)     probe=$probes/p5_literal_escape_resolver.cpp
        tus=(src/lexer/literal_escape_resolver.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/diagnostics/diagnostics.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp) ;;
p6)     probe=$probes/p6_string_literal_concatenator.cpp
        tus=(src/lexer/string_literal_concatenator.cpp
             src/diagnostics/diagnostics.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp) ;;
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
             src/semantics/apply_ctad.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/constraint_values.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce*.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate*.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/lower_coroutines.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload*.cpp
             src/semantics/operand_validity.cpp
             src/semantics/argument_values.cpp
             src/semantics/declaration_identity.cpp
             src/semantics/declared_units.cpp
             src/semantics/validate_scalar_conversions.cpp
             src/semantics/resolver.cpp
             src/semantics/scope.cpp
             src/semantics/scope_builder.cpp
             src/semantics/specialize.cpp
             src/semantics/substitute.cpp
             src/semantics/symbol_table.cpp
             src/ir/ir.cpp
             src/ir/callable_select.cpp
             src/semantics/key_id.cpp
             src/semantics/abbreviated_templates.cpp
             src/semantics/resolve_auto.cpp
             src/semantics/bind_capture_types.cpp
             src/semantics/lower_lambdas.cpp
             src/semantics/validate_const_correctness.cpp
             src/semantics/validate_pointer_init.cpp
             src/semantics/validate_narrowing.cpp
             src/semantics/validate_member_access.cpp
             src/diagnostics/diagnostics.cpp
             src/lexer/token_lexer.cpp
             src/lexer/named_character_table.cpp
             src/lexer/named_character_table_data.cpp
             src/semantics/builtin_kinds.cpp
             src/semantics/ast_layout.cpp
             src/semantics/desugar_range_for.cpp
             src/semantics/desugar_tuple_like_bindings.cpp
             src/semantics/expand_structured_binding_packs.cpp
             src/semantics/validate_ambiguous_calls.cpp
             src/ir/softtrans.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp) ;;
# The resolve segment: the scopes rung's TU set plus resolve_overloads's
# own link closure (the callable-object selector; extend from the HOST
# link's unresolved symbols, never from a wish list).
resolve) probe=$probes/resolve_overloads.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/apply_ctad.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/constraint_values.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce*.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate*.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/lower_coroutines.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload*.cpp
             src/semantics/operand_validity.cpp
             src/semantics/argument_values.cpp
             src/semantics/declaration_identity.cpp
             src/semantics/declared_units.cpp
             src/semantics/validate_scalar_conversions.cpp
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
             src/semantics/lower_lambdas.cpp
             src/semantics/validate_const_correctness.cpp
             src/semantics/validate_pointer_init.cpp
             src/semantics/validate_narrowing.cpp
             src/semantics/validate_member_access.cpp
             src/semantics/builtin_kinds.cpp
             src/semantics/ast_layout.cpp
             src/semantics/desugar_range_for.cpp
             src/semantics/desugar_tuple_like_bindings.cpp
             src/semantics/expand_structured_binding_packs.cpp
             src/semantics/validate_ambiguous_calls.cpp
             src/ir/softtrans.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp) ;;
# The instantiation segment: the resolve rung's TU set (its link closure
# is a superset of instantiate_all's).
instantiate) probe=$probes/instantiate_templates.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/apply_ctad.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/constraint_values.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce*.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate*.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/lower_coroutines.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload*.cpp
             src/semantics/operand_validity.cpp
             src/semantics/argument_values.cpp
             src/semantics/declaration_identity.cpp
             src/semantics/declared_units.cpp
             src/semantics/validate_scalar_conversions.cpp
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
             src/semantics/lower_lambdas.cpp
             src/semantics/validate_const_correctness.cpp
             src/semantics/validate_pointer_init.cpp
             src/semantics/validate_narrowing.cpp
             src/semantics/validate_member_access.cpp
             src/semantics/builtin_kinds.cpp
             src/semantics/ast_layout.cpp
             src/semantics/desugar_range_for.cpp
             src/semantics/desugar_tuple_like_bindings.cpp
             src/semantics/expand_structured_binding_packs.cpp
             src/semantics/validate_ambiguous_calls.cpp
             src/ir/softtrans.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp) ;;
# The lowering segment (AST -> Tree IR): the instantiate rung's TU set
# with src/ir/*.cpp in place of its two ir TUs (ir.cpp, callable_select.cpp
# are in the glob). The HOST link of the probe against exactly this set
# resolves every symbol (2026-09-27).
lower)  probe=$probes/lower_tree_ir.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/apply_ctad.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/constraint_values.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce*.cpp
             src/semantics/derive_comparison_ops.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate*.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/lower_coroutines.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload*.cpp
             src/semantics/operand_validity.cpp
             src/semantics/argument_values.cpp
             src/semantics/declaration_identity.cpp
             src/semantics/declared_units.cpp
             src/semantics/validate_scalar_conversions.cpp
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
             src/semantics/validate_const_correctness.cpp
             src/semantics/validate_pointer_init.cpp
             src/semantics/validate_narrowing.cpp
             src/semantics/validate_member_access.cpp
             src/semantics/validate_placeholders.cpp
             src/semantics/validate_member_types.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp
             src/semantics/builtin_kinds.cpp
             src/semantics/ast_layout.cpp
             src/semantics/desugar_range_for.cpp
             src/semantics/desugar_tuple_like_bindings.cpp
             src/semantics/expand_structured_binding_packs.cpp
             src/semantics/validate_ambiguous_calls.cpp) ;;
# The execution segment (Tree IR -> the CPS interpreter running a guest
# program): the lower rung's TU set plus the interpreter, its operator
# helpers and the default runtime host — the RUN block of run_pipeline.
# driver: see the header — no probe, the whole src/ tree, cpplet's own main.
driver) probe=
        tus=($(find src -name '*.cpp' -not -path 'src/rt/*' | sort)) ;;   # rt: generated programs' runtime
execute) probe=$probes/execute_program.cpp
        tus=(src/parser/*.cpp
             src/parser/rules/*.cpp
             src/semantics/adl.cpp
             src/semantics/aggregate.cpp
             src/semantics/apply_ctad.cpp
             src/semantics/canonical_name.cpp
             src/semantics/constraint.cpp
             src/semantics/constraint_values.cpp
             src/semantics/declaration.cpp
             src/semantics/deduce*.cpp
             src/semantics/derive_comparison_ops.cpp
             src/semantics/fold_constants.cpp
             src/semantics/fold_variable_templates.cpp
             src/semantics/instantiate*.cpp
             src/semantics/intrinsics.cpp
             src/semantics/lookup.cpp
             src/semantics/lower_coroutines.cpp
             src/semantics/merge_out_of_line_template_members.cpp
             src/semantics/object_class.cpp
             src/semantics/overload*.cpp
             src/semantics/operand_validity.cpp
             src/semantics/argument_values.cpp
             src/semantics/declaration_identity.cpp
             src/semantics/declared_units.cpp
             src/semantics/validate_scalar_conversions.cpp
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
             src/backends/cps_interp/guest_memory.cpp
             src/backends/address_space.cpp
             src/backends/interp_ops.cpp
             src/runtime/default_runtime_host.cpp
             src/semantics/validate_const_correctness.cpp
             src/semantics/validate_pointer_init.cpp
             src/semantics/validate_narrowing.cpp
             src/semantics/validate_member_access.cpp
             src/semantics/validate_placeholders.cpp
             src/semantics/validate_member_types.cpp
             src/target/target.cpp
             src/target/itanium_cxx_abi.cpp
             src/target/itanium_vtable.cpp
             src/semantics/builtin_kinds.cpp
             src/semantics/ast_layout.cpp
             src/semantics/desugar_range_for.cpp
             src/semantics/desugar_tuple_like_bindings.cpp
             src/semantics/expand_structured_binding_packs.cpp
             src/semantics/validate_ambiguous_calls.cpp) ;;
*)      echo "usage: $0 <p1|p2|p3|p4|p5|p6|p7|parser|tparser|scopes|resolve|instantiate|lower|execute|driver> [outdir]" >&2; exit 2 ;;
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
if [ "$rung" = driver ]; then
    # DRIVER_GUEST=<file> substitutes the guest program (milestone 2: a
    # program that includes std/ headers — measures the inner cpplet's
    # instantiation machinery under interpretation, and its time). The
    # guest must return 42 on the host: the HOST oracle checks it.
    if [ -n "${DRIVER_GUEST:-}" ]; then
        cp "$DRIVER_GUEST" "$outdir/hello.cpp"
    else
        printf 'int main() { return 42; }\n' > "$outdir/hello.cpp"
    fi
    printf '%s\n' "${tus[@]}" > "$outdir/driver.tus"
fi
if [ "$rung" = driver ] && { [ "${HOST:-0}" = 1 ] || [ "${HOST:-0}" = only ]; }; then
    ./cpplet -I "$root/std" --execute "$outdir/hello.cpp" > "$outdir/$rung.host.out" 2>&1
    hrc=$?
    echo "rung=$rung host rc=$hrc  (42 = ./cpplet -I std --execute hello.cpp)"
    [ "$hrc" -eq 42 ] || exit "$hrc"
    [ "$HOST" = only ] && exit 42
elif [ "${HOST:-0}" = 1 ] || [ "${HOST:-0}" = only ]; then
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
if [ "$rung" = driver ]; then
    # DRIVER_ARGS: extra INNER cpplet flags (word-split), inserted before
    # `--execute` — e.g. DRIVER_ARGS='--diag-paths -I /abs/dir'.
    # shellcheck disable=SC2206
    dargs=(${DRIVER_ARGS:-})
    cmd=(./cpplet --program --execute -I std -I src "@$outdir/driver.tus"
         -- ${dargs[@]+"${dargs[@]}"} --execute -I "$root/std" "$(cd "$outdir" && pwd)/hello.cpp")
    echo "rung=driver start=$(date '+%F %T') cmd: ${cmd[*]}"
    "${cmd[@]}" > "$outdir/$rung.out" 2> "$outdir/$rung.err"
else
    ./cpplet --program --execute -I std -I src "$probe" "${tus[@]}" \
        > "$outdir/$rung.out" 2> "$outdir/$rung.err"
fi
rc=$?
t1=$(date +%s)

echo "rung=$rung rc=$rc secs=$((t1 - t0)) tus=${#tus[@]} outdir=$outdir  (42 = passed)"
# Skip CPPLET_TRACE_CALLS noise so the real last line is visible either way.
last=$(grep -v '^\[call\]' "$outdir/$rung.err" | tail -1)
[ -n "$last" ] && echo "last stderr: $last"
exit $rc
