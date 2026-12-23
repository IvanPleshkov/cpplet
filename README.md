# cpplet

A C++ front end with a CPS interpreter backend, written in C++17. Target: ≤5 MB
binary, no codegen optimizations. Tracks C++23 and C++26. Self-hosting is the
**goal**, not the current state — see [Status](#status).

There is **no native or WebAssembly code generator yet** — the only way to run
a program is `--execute`, which walks the lowered Tree IR in the interpreter
([`src/backends/cps_interp/`](src/backends/cps_interp/)).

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

Pick a mode. `--execute` runs the program through the interpreter — the exit
code is the program's `int main()` return value (clamped to 0–255), so test it
with `$?`. The `--dump-*` modes stop after a pipeline phase and print it.
Without a mode cpplet only walks the preprocessing phases and exits 1 with
`pipeline incomplete`; it never writes an object file.

Common options:

| Flag | Effect |
|------|--------|
| `-I <path>` | Add include search path (use `-I std` to pull in the bundled `<vector>`, `<memory>`, etc.) |
| `-std=c++23` / `-std=c++26` | Pick language standard (default C++26; gates a few surfaces like `is_always_equal`, `indirect` / `polymorphic`) |
| `--execute` | Run the program through the CPS interpreter |
| `--dump-tree-ir`, `--dump-ast`, `--dump-instantiations`, … | Diagnostic dumps used by the unit test suite |
| `--execute --backend=c` | Generate C, build it with `cc` and run it. In progress: classes, virtual functions and exceptions work, no coroutines or threads yet ([docs/design/codegen.md](docs/design/codegen.md)) |
| `--emit-c` | Print the generated C, or write it to `-o <file>` |

`./cpplet` with no input prints the full flag list.

Quick example:

```
./cpplet --execute -I std tests/std/vector/basic_il_ctor.in
echo $?     # program's exit code
```

## Tests

```
make test         # runs both suites below
make test-unit    # tests/unit/* (golden dumps + --execute behaviour)
make test-std     # tests/std/*  (behavioural tests against <std/...>)

tests/run-one.sh <name-or-path>    # a single test, by path or unique substring
```

### Layout

`tests/unit/<kind>/<name>.in` — each `<kind>` directory selects how
[`tests/run-unit.sh`](tests/run-unit.sh) invokes cpplet, e.g. `tests/unit/parser/` runs
`--dump-ast`, `tests/unit/tree_ir/` runs `--dump-tree-ir`. Dump-kinds use a
strict golden match. `tests/unit/tree_interp/` is the one behavioural kind —
it runs `--execute` (the directory keeps its historical name). A `<kind>`
the runner has no mapping for is a FAIL, not a skip.

`tests/std/<header>/<name>.in` — behavioural tests for `<std/...>` headers, all
run through `cpplet --execute -I std`.

### Per-test files

| File | Purpose |
|------|---------|
| `<name>.in` | C++ source (required) |
| `<name>.args` | Optional extra cpplet args, one per line (e.g. `-I std`) |
| `<name>.expected` | Golden output. For `--execute` tests: combined stdout+stderr; absent ≡ assert empty output. For dump tests: full dump output — required, since a dump test without one asserts nothing; missing ⇒ FAIL |
| `<name>.exit` | Optional expected exit code for `--execute` tests. Absent ≡ 0 |
| `<name>.skip` | Present ⇒ the test is not run; first line is the reason (name the blocking issue). Reported as `SKIP`, counted separately, never as a pass |

A behavioural test that just smoke-tests "compiles and exits 0 with no output"
needs only the `.in` file.

### Adding a new std test

1. Write `tests/std/<header>/<name>.in`.
2. Run `./cpplet --execute -I std tests/std/<header>/<name>.in` to confirm
   behaviour.
3. If the program prints anything or exits non-zero, capture the goldens:
   - `./cpplet --execute -I std tests/std/<header>/<name>.in > tests/std/<header>/<name>.expected 2>&1`
   - `echo $? > tests/std/<header>/<name>.exit` (only if non-zero).

## Layout

```
src/          compiler sources (lexer, preprocessor, parser, semantics, ir, backends)
std/          bundled C++ standard library headers (cpplet-targeted)
tests/        golden tests
docs/         design notes, per-subsystem maps (docs/maps/), per-surface status
tools/        helper scripts (one-off ergonomic utilities, not in the build)
```

## Status

The only readiness numbers this repository can regenerate are its own suites:
**1516 unit golden tests + 836 std behavioural tests, all green** (`make test`,
re-measured 2026-08-20 on this checkout).

Everything else you may have heard — in particular "~90 % of the cppreference
corpus" — is a dated snapshot of an *external* corpus that is not committed
here, and it is a **compile-gate** figure: a snippet counts once it parses,
instantiates and lowers, not once it runs. When the same corpus was actually
executed (audit of 2026-06-08), the `types+utility+concepts` subset scored
42/398 ≈ 11 % — a ~9× gap against the headline. Read the methodology note in
[`docs/bugs.md`](docs/bugs.md#pass-counts) before quoting either number (#279).

The gap is visible without the corpus, because the compile gate exits 0 on
input the interpreter cannot run:

```
./cpplet --dump-tree-ir -I std -I src src/diagnostics/diagnostics.cpp | grep -c Placeholder
```

cpplet exits 0 on that file, and the count is 273 (2026-08-20) — each
`Placeholder` a construct `--execute` refuses at the moment it is reached. So
cpplet parses a fair amount of its own source and runs none of it;
"self-hosting" describes the target, not today.

For the feature-by-feature picture see [`docs/roadmap.md`](docs/roadmap.md);
per-header library status is under [`docs/std/`](docs/std/) — start with
[`docs/std/memory.md`](docs/std/memory.md) for the `<memory>` story. The active
issue list is GitHub issues (`gh issue list`), labelled `area:*`, `severity:*`
and `size:*`.
