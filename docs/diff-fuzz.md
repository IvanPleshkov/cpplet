# tools/diff-fuzz.py: the differential tester

It writes small C++ programs, asks g++, clang++ and cpplet for their output, and
reports where cpplet differs. With an older cpplet as the base it separates a new
regression from an old defect. Wave d23 is the reason it exists: a reviewer found
about ten regressions that way in series whose unit and std suites were green.

It needs python3 (standard library only), g++ and clang++.

```
# before a landing: is the tip worse than main?
tools/diff-fuzz.py run --tip ./cpplet --base OLD/cpplet --minutes 10 -j 6

# the same, and which commit of the series did it
tools/diff-fuzz.py run --tip ./cpplet --base OLD/cpplet --bisect BINARIES --minutes 20

# a night: new programs, old findings left out
tools/diff-fuzz.py run --tip ./cpplet --minutes 480 --seed today --known known.txt --save-known known.txt

# programs you already have
tools/diff-fuzz.py judge  --tip ./cpplet --base OLD/cpplet a.cpp b.cpp
tools/diff-fuzz.py reduce --tip ./cpplet --base OLD/cpplet a.cpp

# look at what a family writes
tools/diff-fuzz.py gen --family life --seed 7 [--valid]
```

A binary is used with the `std/` beside it, so OLD/ holds `cpplet` and `std/`
(and `build/rt/` for `--backend c`).

## Options of `run`

| option | meaning |
|---|---|
| `--tip`, `--base` | the cpplet under test, an older one |
| `--minutes N`, `--count N` | stop after N minutes, or after N batches; the last part of the minutes, at most a quarter, is kept for the findings |
| `-j N` | jobs, default all cores |
| `--backend interp,c` | the interpreter, generated C, or both |
| `--target i386` | also `aarch64` (needs `aarch64-linux-gnu-g++` and `qemu-aarch64`); i386 needs a g++ with `-m32` |
| `--families a,b` | default: all |
| `--seed S` | the first seed; `today` makes one from the date |
| `--bisect DIR` | binaries `<number>-<sha>/cpplet`, oldest first: names the first bad one and groups the report by it; for `--backend c` they need `build/rt/` too |
| `--known FILE`, `--save-known FILE` | signatures not to report; append the ones of this run (one file may be both) |
| `--out DIR` | default `run/diff-fuzz/<time>` |
| `--cache FILE` | the answers of g++ and clang++, default `~/.cache/cpplet-diff-fuzz/answers.db`, `''` for none |
| `--reduce-seconds N` | at most this long per reduction, default 60 |
| `--reduce-old`, `--no-reduce-old` | a run of an hour or more, or without a base, reduces old defects too; ask for it, or against it |
| `--per-group N` | old defects: reduce at most N findings of one group, default 3 |

Exit code: **0** nothing is worse than the base; **1** a REGRESSION or a
LOUD->SILENT (one that was not reduced in time counts too); **2** the call or the
set-up is wrong, a missing binary for example; **3** nothing was compared. A run
that compared nothing is never green. Ctrl-C or `kill` ends a run early with its
report.

## Verdicts

| verdict | base | tip |
|---|---|---|
| REGRESSION | right | wrong, refused or dead |
| LOUD->SILENT | refuses the program | gives a wrong answer without a message |
| CRASH | not right | cpplet itself dies, hangs or reports an internal error |
| BACKENDS | not right | the interpreter is right, the generated C is not |
| SILENT | not right, or no base | a wrong answer without a message |
| LOUD | not right, or no base | refuses a valid program, or stops with a message |

Without `--base` there is no REGRESSION and no LOUD->SILENT: the exit code is 0
whatever is found, and the report is what counts.

## How it works

**Programs.** A batch is a function of (family, seed): 12 cases (6 for `coro`), each
in a namespace of its own with declarations and about ten checks, one line each.
A check prints behind a marker `@case.check`. One compilation so answers about a
hundred checks. Measured on one batch each of init, concept, life and expr (441 valid
checks): one program per batch costs 3.6 s in g++, clang++ and cpplet together, one
program per case 14 s, one per check about 130 s.

**Valid programs only.** g++ and clang++ compile the batch. The line of an error
message names the check, or the declaration, that is dropped; then they are asked
again. What stays is run: a check on which they differ is dropped, and one that
g++'s undefined-behaviour sanitizer names. The report counts all of this. So a
generator may write nonsense now and then.

**Finding.** cpplet runs the batch. When a batch fails, its cases are run one by
one. Every check that is worse than the base is then judged again as a program of
its own, against what g++ and clang++ say about that very program, and must survive
`-fsanitize=address,undefined` and `-O2`. The answers in a file of the report belong
to the program in it.

**Neighbours.** A check may be wrong only beside others: an instance was made earlier,
an answer was kept, a name was found in another namespace. Then the other checks stay
in the program and do not run, tip and base are asked this same program, and first
the cases, then the checks that are not needed go. The report marks such a finding
("right alone, wrong beside other declarations") and lists them after its index. The
table of the batches is a first guess: there the base saw other neighbours than the
tip did, and only the column "judged as a program" is a verdict.

**Order.** All that is worse than the base is judged and reduced before any old
defect; a run of less than an hour with a base often reduces no old one. With
`--bisect` the commits take turns, else the families and the groups (verdict, message,
form of the check). Half of the jobs reduce while the others generate. A finding gets
10 to 20 seconds at first; the reductions that were cut short go on when no new kind
of finding waits. A family that found a REGRESSION gets three turns, one that found a
LOUD->SILENT two. What the time did not allow is listed at the end of the report; it
was judged, not reduced.

**The guilty commit.** `--bisect` halves the series for every finding, and runs the
whole series on the reduced program. A program may break, be repaired and break
again: the commit named is the last one that made it bad, and the report lists the
changes.

**Reduction** (`tools/diff_fuzz/reduce.py`) drops includes, statements, list
elements, parameters and short runs of tokens. The program must keep the verdict,
the message and the validity; with `--bisect` also the first bad commit. It never
takes the definition of a class away or the bound of an array.

**Signatures.** Findings with the same verdict, family, refusing phase, message
(names and numbers removed) and language features of the reduced program are one
section of `report.md`, with the smallest program and all answers. `<id>.cpp` is the
reduced program, `<id>.orig.cpp` the generated one, `findings.json` the list for
other tools. One cause may still have several signatures, and two causes one.

## The families

| family | what it varies |
|---|---|
| overload | ranking, conversions, references, cv, templates against functions, deleted and explicit rivals; free, member, constructor, operator, ADL, inherited |
| init | list, copy, `new`, base and member initializers, `initializer_list` rivals, aggregates with every leaf printed |
| special | partial and explicit specialisations, member aliases, computed arguments, default arguments, partial ordering, packs |
| concept | requires-expressions and other ways to detect a call, ADL, friends, deleted templates, `noexcept`, the construction traits |
| life | count and order of constructor and destructor calls |
| lambda | captures by copy, reference and init, nesting, generic lambdas, `decltype` of captures, `this` |
| coro | suspension between operands and in declarations, loops, handlers; early destruction |
| expr | integer conversions, bit-fields, the order of evaluation C++17 fixes, casts next to parentheses, `<` |

A new family is a module `tools/diff_fuzz/gen_<name>.py` with
`generate(R) -> Case(decls, checks, includes)` and a line in `families.py`. `R` is the
only source of chance. Keep every declaration and check on one line, print with `pf`,
and leave out what the implementation may choose: the order of function arguments,
copies of a returned local, the end of a parameter's life. A check must not depend
on the checks before it: reset what it counts.
`tools/diff_fuzz/vocab.py` has types, values and random classes to build on.

## What it cannot find

- An invalid program that cpplet accepts. Only programs both compilers accept are
  compared; a `requires`-expression that must be false is the one way in.
- What g++ 13 and clang++ 18 disagree on or refuse, however right cpplet is. 44% of
  the checks of `coro` and 21% of `life` are lost because the two answer differently,
  62% of `overload` and 50% of `init` because one refuses them.
- Most of std/. The programs use a few headers (`initializer_list`, `new`,
  `type_traits`, `utility`, `coroutine`).
- Anything between translation units, modules of the build, threads, files, the
  driver's own behaviour, wrong positions or words of a message.
- Slowness, except a hang (20 seconds, `--timeout`).

- A rare combination in a short run: a shape that one program in ten thousand has
  needs a night, not ten minutes.

## Answers where cpplet follows the standard against both compilers

The tool takes an answer on which g++ 13 and clang++ 18 agree for the right one. In
these programs it is not, and the finding is no defect (wave d24):

- **A temporary that a default member initializer binds, in an element of an array.**
  `struct A { int n; const S& r = S(10); }; A v[2] = {{1}, {2}};` keeps both `S(10)`
  until `v` ends: the initializer is used by the aggregate initialization of `v`, so the
  temporary lives as long as the reference ([dcl.init.aggr]/5.1, [class.temporary]/6,
  CWG 1815), and behind `new` until the end of the full-expression (/6.12). Both
  compilers end it with its element, and clang++ warns that it does not support the
  extension yet. Signatures 97799afd49, 37018e34aa, b2b44cae37.
- **A temporary bound inside the prvalue that initialises an object.**
  `A3 b = {A1{S(10), A0{make(14), S(15)}}};` ends the member 14 first, then 15 and 10.
  The prvalue is the object itself ([dcl.init.general]/16.6.1), so `S(10)` and `S(15)`
  live as long as `b`, and they end after `b`, which was complete after them
  ([class.temporary]/7). g++ keeps them but ends them before `b`; clang++ ends them with
  the full-expression. Where the program prints nothing in between, both print
  `15 10 14` for different reasons. Signature 94ab39841e. To see it, print something
  behind the declaration: then the two compilers disagree.

- **`__is_trivial` and `__is_trivially_copyable` of a class with a deleted special
  member**, its own or one deleted because of a base or a member. A deleted function is
  not eligible, and the destructor of a trivially copyable class is not deleted
  ([class.prop]/1-2); both compilers ask only whether what is there is trivial.

The generators make none of the three any more: an element whose initializer binds a
temporary is always given, one of such a type is a list without the name of the type,
and `kept<T>` stands before the two traits. A finding of an older report, or of a program
of your own, is to be compared with them.

A template whose body no compiler accepts may be refused or not while nothing
instantiates it. A declaration goes with the last check that named it.

## What it finds, measured

The base is main before wave d23 (7bcef323), 5 jobs on a busy machine, no answers in
the cache.

- The state of d23 that its reviewer refused, 10 minutes, all families: about 230
  batches and 26000 valid checks, 300 of them worse than the base, 110 signatures
  reduced. Of the 8 causes the reviewer had found by hand the report has 6 with
  `--seed 1` and 3 with `--seed 5000`. Six of the 8 come from `concept` alone in 40
  of its batches: **name the families that the change touches.**
- What d23 landed (ed2ffed76), 15 minutes with `--bisect`: 137 checks worse than the
  base, traced to 9 commits; about an hour more of runs, half of it with generated C,
  made it 16.

## Self-test

`tools/diff-fuzz-selftest.sh` (under a minute, no cpplet needed) runs the tool on a
fake compiler with known defects and expects exactly their verdicts, and expects a
missing binary, a program that is no cpplet and an empty run to fail. Run it after
every change of the tool.
