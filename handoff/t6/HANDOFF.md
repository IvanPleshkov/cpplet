# #2300 handoff: T6 S6 → S7 → #2048 → close, plus the open bugs

Written 2026-11-24 for a session on a bigger machine. This branch (`wip/t6-handoff`) is **never landed**. It is `wip/t6-s6` plus this directory, which carries the review artefacts the old container held under the gitignored `run/local/`. Read CLAUDE.md first. Then read docs/design/target-abi.md §8 and §8.1, which hold the whole T6 history and the per-slice "as landed" notes.

## Ground rules (from the owner, still in force)
- **Abstractions must not leak.** No half-measures, and no 32/64-bit assumption baked into an ABI abstraction. Every target fact is passed explicitly.
- **The UB model is Miri-like.**
  - Traps are loud.
  - Never a silent wrong answer.
  - Never a false trap or a false refusal on valid code.
  - Never paper over a compiler bug in std/ or in a test.
  - An unmeasured fact that user code can reach is not allowed: measure it or refuse loudly.
- **Workflow that has worked:** an author agent implements, an independent adversarial reviewer probes against g++, clang and aarch64 g++ under qemu, and you repeat until the verdict is LANDABLE. Then gate it yourself, land it as a fast-forward on main, and post on #2300.
- **Landing authority** is the owner's call in the new session. Ask if it is unclear.
- **Never `git stash`** (CLAUDE.md).
- **CI is down.** GitHub Actions has failed since 2026-10-28 because of billing, so every gate is run locally.

## 1. Land S6 (aarch64 corpora green)
**State:**
- `origin/wip/t6-s6` is at **6f568000**, 18 commits on main **af552848**. main has moved to b1eaf649 or later, through the parallel session.
- `git merge-tree` reports no textual conflict.
- **Semantic overlap to check:**
  - main's **5e920bc4** (#2283) changes constructor-tie ranking.
  - S6's **feefd4c7 / 2aab3d8b** change `validate_ambiguous_calls`: the picker's candidate set via `drop_declarations_after`, now in overload.h; stand-downs for ref-qualified, volatile and `::f` callees and for later-declared variables; and numeric→bool no longer ranked worse.

**What S6 contains** (the full list is in target-abi.md §8.1 "S6 as landed"):
- #2573 fixed;
- `ilogb` zero / NaN as a per-target fact, `NanRules::libm_ilogb_int_min`;
- `FP_ILOGB0` / `FP_ILOGBNAN` from that fact;
- about 25 tests with measured aarch64 arms;
- 3 per-target overrides and 0 skips.

**Reviews:**
- **Round 1** (`review7/NOTES.txt`, top) was NOT LANDABLE: false refusals from #2573, reproducers in `review7/repro/2573_*`. All of them are fixed now.
- **Round 2** (`review7/NOTES.txt`, section "ROUND 2") ran all five checks and found no new false refusal or wrong pick:
  - the batteries `review7/amb*` show 0 problems, 2052 + 2112 programs × x86_64 / aarch64;
  - complete-class context, using-declarations and using-directives, friends, templates, default arguments, lambdas and block-scope declarations all match g++;
  - #2611 is not widened.
  - It was stopped before writing a formal verdict.

**Author's gates on the S6 head (all STRICT):**

| Gate | x86_64 | i386 | aarch64 |
|---|---|---|---|
| unit, both runners | 4385/0/11 | 4384/0/12 | 4385/0/11 |
| full std | 1062/0/4 | 1062/0/4 | 1062/0/4 |

- The self-test, target-oracle and self-interp sweep are clean.
- ladder-judge against af552848 shows 0 gains.
- The rung last passed on 18f8c520.

**To do:**
1. Rebase wip/t6-s6 onto the current main.
2. Rebuild.
3. Run every gate:
   - self-test;
   - unit STRICT through both runners × 3 targets;
   - full std STRICT × 3 targets;
   - `tools/target-oracle.sh`;
   - `tools/self-interp-sweep.sh`, re-running any timed-out TU alone;
   - ladder + `tools/ladder-judge.py` against the new main;
   - the execute rung.
4. Re-run the review7 batteries (`amb/gen.py`, `amb/one.sh`; the generated cases are in the tarballs) with the rebased binary.
5. Run a short adversarial review of the #2283 × S6 intersection: constructor overload sets with arithmetic arguments, the `bool` band, and constructors declared after use.
6. In CLAUDE.md, replace "Still open for aarch64 (T6 S6, not gated yet): the unit and std failures §8.1 lists by cause." with the S6-landed state.
7. Land, then post on #2300.

## 2. S7: CI matrix per target, docs
- **CI:** in `.github/workflows/ci.yml`, add aarch64 exactly as i386 is run: the whole unit suite through both runners on every push, and std nightly, all STRICT with `CPPLET_TARGET` / `--target`. `tools/target-oracle.sh` already runs all three triples (ci.yml:69); check that the runner image has the aarch64 cross g++ and qemu it needs, or document the leg it skips. Measure the step's wall time.
- **Docs:**
  - target-abi.md: mark T6 ✓ in the §8 status table, and write "S7 as landed" in §8.1.
  - CLAUDE.md: the per-target paragraph says CI runs i386; it must say aarch64 too.
- CI can't be watched green until billing is fixed. Validate the YAML locally (`act`, or at least a YAML lint plus running each step's command by hand), and say so in the landing note.

## 3. #2048: re-measure cpplet-under-cpplet memory
- **The issue's numbers**, from 2026-09-29 before the byte heap (T7):
  - hello guest: 3.4 GB and 357 s;
  - the `<vector>/<string>/<algorithm>` guest: OOM at 63 GB after 2485 s.
- T7 replaced the interpreter's Value-per-cell heap with byte objects in target layout (docs/design/interp-byte-heap.md), which was #2048's whole premise.
- **Measure** with `tools/self-interp-rung.sh`, the driver/execute rung, the guest of #2048's `m2_guest_std.cpp`; recover it from the issue history if its body is empty. Record:
  - max RSS (`/usr/bin/time -v`);
  - wall time;
  - the inner `CPPLET_PHASE_TIMING=1`;
  for the hello guest, a vector-only guest, and the full m2 guest. Record the machine in the comment.
- **Outcome:** post the numbers on #2048, then close it if milestone 2 now fits, or re-scope it with the measured per-phase peak.

## 4. Close #2300
Close it once S6 and S7 have landed and #2048 has been measured. Check every "Open:" line in target-abi.md §8's table: each remaining item must be an issue of its own (#2548, #2539, #2572, …).

## 5. Open bugs found during T6 (priority: silent first)
**Silent wrong answers:**
- **#2638:** a using-declaration or using-directive **after** a call contributes to that call (review7 `r2/u4,u6,u8,u9.cpp`).
- **#2604:** a floating NTTP is keyed by value and format, not by type. `get<0.5>()` returns `float`.
- **#2611:** the picker ranks numeric→bool below other conversions for argument shapes the validator doesn't type; `f(x+1u)` against `f(int)`/`f(bool)` silently picks `f(int)`.
- **#2574:** `__builtin_{inf,huge_val,nan,nans}{f,l}` are `double`, so `numeric_limits<long double>::signaling_NaN()` is quiet.
- **#2575:** `__builtin_bit_cast` from a class reference reads 0.
- **#2576:** `atomic::is_lock_free()` is always true.
- **#2578:** a cast floating array bound folds to `int[0]`.
- **#2571, #2600, #2601, #2602, #2603:** `_Float32`/`_Float64` are treated as `float`/`double` in arithmetic, `catch`, overriding and typeid; `numeric_limits` reports zeros.
- **#2579:** `float f{1e39L}` is not diagnosed.

**Loud:**
- **#2612:** a later block-scope variable captures an earlier use of its name; this one traps.
- **#2605:** a floating NTTP expression.
- **#2442:** a member-pointer call inside `<<`.
- **#2572:** no `<cmath>` for `_Float128`.
- **#2577:** `hash<long double>` is a stub.

**Older, still open:** #2548 (an enum and its underlying type share one IR type) and #2539.

## Artefacts in this directory
- `review7/`: S6 reviews, rounds 1 and 2.
  - NOTES.txt;
  - `repro/` and `r2/` (with `res.txt`, g++ / clang / head / base verdicts);
  - the ambiguity batteries `amb/` (gen.py, one.sh, results*.txt; the cases are in `amb-cases.tar.gz`) and `ambm.tar.gz`;
  - `ilogb/`.
- `review6/` (S4+S5 round 2, NOTES and `p/`) and `review5/NOTES.txt` (S4+S5 round 1): the qemu / aarch64 cross toolchain recipes are in them.
