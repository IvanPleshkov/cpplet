# cpplet

A C++ compiler written in C++17 from scratch, with its own standard library.
It tracks C++23 and C++26, has no external dependencies, and compiles itself.

A program can be run in two ways:

- `--execute` walks the lowered Tree IR in an interpreter
  ([`src/backends/cps_interp/`](src/backends/cps_interp/));
- `--execute --backend=c` generates C, builds it with `cc` and runs it, with OS
  threads ([docs/design/codegen.md](docs/design/codegen.md)); `--emit-c` writes
  the C.

There is no WebAssembly backend and no object files are written.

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
| `-I <path>` | Add include search path. The bundled library, `std/` beside the binary, is searched last without it (`-nostdinc++` turns that off) |
| `-std=c++23` / `-std=c++26` | Pick language standard (default C++26; gates a few surfaces like `is_always_equal`, `indirect` / `polymorphic`) |
| `--execute` | Run the program through the CPS interpreter |
| `--dump-tree-ir`, `--dump-ast`, `--dump-instantiations`, … | Diagnostic dumps used by the unit test suite |
| `--execute --backend=c` | Generate C, build it with `cc` and run it, with OS threads ([docs/design/codegen.md](docs/design/codegen.md)) |
| `--emit-c` | Print the generated C, or write it to `-o <file>` |
| `--target=<triple>` | `x86_64-unknown-linux-gnu` (default), `i386-unknown-linux-gnu` or `aarch64-unknown-linux-gnu` |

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

The numbers that this repository can regenerate are those of its own suites:
about 7400 unit tests and 1500 tests of the library (`make test`), on x86_64,
i386 and aarch64, with both backends. CI runs the unit tests on every push and
the library tests every night.

Two more checks compare it with other compilers:

- `tests/std/everyday/` holds ordinary programs whose output was taken from g++
  and clang++;
- `tools/diff-fuzz.py` compares generated programs with g++, clang++ and an
  older cpplet ([docs/diff-fuzz.md](docs/diff-fuzz.md)).

Self-hosting: every phase of the compiler runs under its own interpreter
([docs/self-interp-recon.md](docs/self-interp-recon.md)), and cpplet built from
its own generated C passes the unit suite and writes the same C again
(`tools/self-native.sh`).

What to expect in practice:

- Green suites do not mean that every valid program compiles. Programs that
  nobody has tried still find errors, mostly in templates and in rarely used
  parts of the library. Functions of `std/` that are not written yet have the
  body `throw 0;`.
- Not every invalid program is refused: silence is no proof of validity.
- Compiling is slow. A program that includes `<iostream>` takes seconds.

For the feature-by-feature picture see [`docs/roadmap.md`](docs/roadmap.md);
the library is described in [`docs/maps/std.md`](docs/maps/std.md) and
[`docs/std/`](docs/std/). The active issue list is GitHub issues
(`gh issue list`), labelled `area:*`, `severity:*` and `size:*`.
