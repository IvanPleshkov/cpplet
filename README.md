# cpplet

A self-hosting C++ → WebAssembly compiler. Target: ≤5 MB binary, no codegen
optimizations. Tracks C++23 and C++26.

## Build

```
make            # builds ./cpplet (release flags: -O2 -std=c++17)
make clean      # wipes build/ and the binary
```

Requires a C++17 host compiler (clang or gcc). No external dependencies.

## Run

```
./cpplet [options] <input.cpp>
```

Default action compiles `<input.cpp>` to WASM. Pass `--execute` to run the
program through the tree-interpreter backend instead — exit code is the
program's `int main()` return value (clamped to 0–255), so test it with `$?`.

Common options:

| Flag | Effect |
|------|--------|
| `-I <path>` | Add include search path (use `-I std` to pull in the bundled `<vector>`, `<memory>`, etc.) |
| `-o <out.wasm>` | Override WASM output path (default `out.wasm`) |
| `-std=c++23` / `-std=c++26` | Pick language standard (default C++26; gates a few surfaces like `is_always_equal`, `indirect` / `polymorphic`) |
| `--execute` | Run via tree-interp instead of compiling to WASM |
| `--dump-tree-ir`, `--dump-ast`, `--dump-instantiations`, … | Diagnostic dumps used by the unit test suite |
| `--pure-rules` | Force the rule-rewriting parser path; bypass any hybrid skeleton fast-path. Currently a no-op (only the rule engine exists) — reserved for CI consistency checks once the hybrid skeleton lands. See [`plan/parser/hybrid-parser.md`](plan/parser/hybrid-parser.md). |

Quick example:

```
./cpplet --execute -I std tests/std/vector/basic_il_ctor.in
echo $?     # program's exit code
```

## Tests

```
make test         # runs both suites below
make test-unit    # tests/unit/* (golden dumps + tree-interp behaviour)
make test-std     # tests/std/*  (behavioural tests against <std/...>)
```

### Layout

`tests/unit/<kind>/<name>.in` — each `<kind>` directory selects how
[`tests/run-unit.sh`](tests/run-unit.sh) invokes cpplet, e.g. `tests/unit/parser/` runs
`--dump-ast`, `tests/unit/tree_ir/` runs `--dump-tree-ir`, `tests/unit/tree_interp/`
runs `--execute`. Dump-kinds use a strict golden match.

`tests/std/<header>/<name>.in` — behavioural tests for `<std/...>` headers, all
run through `cpplet --execute -I std`.

### Per-test files

| File | Purpose |
|------|---------|
| `<name>.in` | C++ source (required) |
| `<name>.args` | Optional extra cpplet args, one per line (e.g. `-I std`) |
| `<name>.expected` | Golden output. For `--execute` tests: combined stdout+stderr; absent ≡ assert empty output. For dump tests: full dump output (required) |
| `<name>.exit` | Optional expected exit code for `--execute` tests. Absent ≡ 0 |

For tests that just smoke-test "compiles and exits 0 with no output", both
`.expected` and `.exit` can be omitted — only `.in` is needed.

### Adding a new std test

1. Write `tests/std/<header>/<name>.in`.
2. Run `./cpplet --execute -I std tests/std/<header>/<name>.in` to confirm
   behaviour.
3. If the program prints anything or exits non-zero, capture the goldens:
   - `./cpplet --execute -I std tests/std/<header>/<name>.in > tests/std/<header>/<name>.expected 2>&1`
   - `echo $? > tests/std/<header>/<name>.exit` (only if non-zero).

## Layout

```
src/          compiler sources (lexer, parser, semantics, ir, backends)
std/          bundled C++ standard library headers (cpplet-targeted)
tests/        golden tests
plan/         per-surface implementation status (e.g. plan/std/memory.md)
tools/        helper scripts (one-off ergonomic utilities, not in the build)
```

## Status

cpplet self-hosts a substantial fragment of C++23/C++26. Per-surface progress
lives under [`plan/`](plan/) — start with [`plan/std/memory.md`](plan/std/memory.md)
for the `<memory>` story, or [`plan/bugs.md`](plan/bugs.md) for the active
issue list.
