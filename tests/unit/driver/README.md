# `driver/` — the surface that only the real binary has

These tests exist because of what the linked harness **cannot** see.

`cpplet-test` (#906/#907) runs a test by calling `driver::run` in a forked
child instead of spawning `./cpplet`. That is what lets it read the
interpreter's own step counter and tell "passed" from "never executed"
(#901). The cost is that everything in `main.cpp` — and everything that
only happens at a real process boundary — stops being exercised.

So this one kind always **forks and execs the real binary**, in both
runners. It is the only kind where "the test spawned a process" is the
point rather than an implementation detail.

## Protocol

Same as every behavioural kind — `.expected` (combined stdout+stderr,
absent ≡ assert empty) plus `.exit` (absent ≡ 0) — with one difference it
shares with `build/`: **the whole invocation lives in `.args`** and the
`.in` is never appended. A test that needs an input names it in `.args`,
usually its own `.in`. Paths are repo-root-relative; the runners always
run from the repo root.

Helper sources that are not tests of their own live in `fixtures/`, one
directory level deeper than the `<kind>/*.in` glob reaches.

## What is pinned

| test | contract |
|---|---|
| `usage_no_input` | no arguments → exit 2 and the usage text. The usage text is a golden **on purpose**: it is the only place the flag list is written for users, and it rots silently otherwise. |
| `unknown_option` | an unrecognised flag → exit 2, `cpplet: unknown option …` |
| `bad_std_value` | `-std=` outside c++23/c++26 → exit 2 |
| `bad_contracts_value` | `-fcontracts=` outside the four semantics → exit 2 |
| `program_needs_pipeline_mode` | `--program` with a per-TU dump → exit 2 |
| `guest_argv_after_separator` | #843 — everything after `--` becomes the guest's `argv[1..]`, `argv[0]` the input path |
| `sequential_inputs_in_argv_order` | N inputs behave as N sequential processes, in argv order, with the flush boundary keeping the concatenation byte-identical |
| `exit_code_clamped_to_byte` | `return 300` is observed as 44 — the reason CLAUDE.md's exit-code budget is a rule |
| `constexpr_trap_reports_and_exits_one` | an interpreter failure during constant folding surfaces as `cpplet: <what>` and exit 1 |
| `target_default_dump` / `target_i386_dump` | #2300 — `--dump-target` prints the selected description as C++ static_asserts; no `--target` means x86_64-unknown-linux-gnu. The goldens are the text `tools/target-oracle.sh` checks against clang++ and g++ — re-run it before re-blessing either |
| `target_alias_*_dump` | the aliases `x86_64-linux-gnu`, `x86_64-pc-linux-gnu`, `i686-linux-gnu` select a description whose dump header names the canonical triple |
| `target_i386_execute_runs` / `target_i386_program_execute_runs` / `target_alias_i686_execute_runs` / `target_i386_build_runs` / `target_i386_no_mode_stub` | #2300 T7e stage 4 — every mode runs for i386 (the driver's refusal is gone): `--execute`, `--program --execute` and the `i686-linux-gnu` alias return 44 (`sizeof(long) + 10 * sizeof(void*)` on ILP32; 88 on x86_64), `cpplet build` runs tests/unit/build/proj_target_sizes for i386 (188, both TUs; 120 on x86_64), and the no-mode stub answers as for the default target |
| `target_unknown_triple` / `target_empty_triple` | an unknown (or empty) `--target=` triple → exit 2, one `cpplet:` line |
| `dump_target_takes_no_input` / `dump_target_rejects_other_modes` / `dump_target_rejects_guest_tail` | `--dump-target` with an input, another mode or a `--` tail → exit 2, never silently ignored |
| `predefined_macros_default_dump` / `predefined_macros_i386_dump` | #2300 (T1) — `--dump-predefined-macros` prints the predefined macros of an empty TU, sorted (`-dM -E` style), for any target. The goldens are what `tools/target-macro-oracle.py` (run by `tools/target-oracle.sh`) checks macro by macro against clang++ and g++ — re-run it before re-blessing either |
| `dump_predefined_macros_takes_no_input` / `dump_predefined_macros_rejects_dump_target` / `dump_predefined_macros_rejects_dump_after` | `--dump-predefined-macros` with an input, another mode (`--dump-target` included) or a `--dump-after=` → exit 2, never one silently dropped |
| `terminate_convention_single_line` | C2 / P2900 — a contract violation prints exactly ONE `cpplet:` line; the empty-`what()` rethrow must not make a second |
| `implicit_std_execute` / `implicit_std_after_user_include` / `nostdinc_drops_implicit_std` | #2858 — with no `-I`, `<string>` is found in the std/ next to the binary; a user `-I` (fixtures/std_shadow) still shadows a std header because the implicit directory is searched last; `-nostdinc++` turns it off (exit 1, file not found). Run from the repo root, where the binary and std/ live |

## What is deliberately NOT pinned, and why

**`main()`'s top-level catch.** Rebuilding cpplet with that handler
deleted leaves every test here green: no input was found that reaches it.
Interpreter throws are absorbed further in (constant folding converts them
to diagnostics; `run_pipeline` wraps the execute block), and the parser,
preprocessor, lexer, file system and driver contain no `throw` of their
own. The handler is a backstop for `std::bad_alloc` and for future
unwrapped paths, with no reachable trigger today.

Do not read the green suite as covering it. If you make a phase throw,
this is the gap that will not tell you.

**The `& 0xff` in `compiler.cpp`.** `exit_code_clamped_to_byte` pins that
a >255 return is observed as one byte, but that truncation is the
operating system's; removing the C++ clamp changes nothing observable.
What the test would catch is the day something starts reporting main's
value unclamped.

## Adding a kind

Three places, and the self-test will catch you if you miss one:
`run-unit.sh` (`dump_flag_for` plus the behavioural-kind list),
`run-one.sh` (its case table), and `cpplet-test`'s `build_spec`.
