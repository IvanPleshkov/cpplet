# Module maps

Dense per-subsystem maps (35–80 lines each) distilled from the 2026-07-06
audit and verified against the code. Purpose: an agent debugging a
subsystem reads its map INSTEAD of the sources first — entry points, data
structures, landmines, debug recipe, hotspots with file:line.

| Map | Covers | Pipeline stage |
|---|---|---|
| lexer-preprocessor.md | src/lexer/, src/preprocessor/ | lex phases 1–7 |
| parser.md | src/parser/ (fixpoint rule engine) | parse |
| scope-lookup.md | scope_builder.cpp, lookup.cpp, adl.cpp, declaration_identity.cpp, validate_redeclarations.cpp, declared_units.cpp | scopes/lookup |
| resolve.md | overload*/deduce*/instantiate*/constraint/ctad | resolve |
| coroutines-lambdas.md | lower_coroutines/lambdas, bind_capture_types | desugar |
| lowerer.md | src/ir/ (Lowerer, 9 files) | AST → Tree IR |
| driver-interp.md | compiler.cpp, main.cpp, cps_interp/, intrinsics | drive/run |
| codegen.md | src/lir/, src/backends/c/, native_runner, src/rt/ | Tree IR → LIR → C |
| std.md | std/ headers, conventions, coverage | library |

Maintenance: maps are snapshots — when a landmine listed here is defused
or a hotspot refactored, update the map in the same PR. Line numbers are verified as of the date in each header;
trust the map's structure over its exact line numbers.
