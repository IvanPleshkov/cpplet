## Open compiler blockers (CB-141+)

Active tracker for tree-interp / resolver limitations the std-
implementation session is currently working around. Companion
files:
- [`compiler-blockers.md`](compiler-blockers.md) — archived
  CB-1..CB-111 log.
- [`open-blockers-cb112-cb140.md`](open-blockers-cb112-cb140.md) —
  archived CB-112..CB-140 log (all closed / resolved).

**Per project rules:** the std side does NOT route around these
with non-conformant hacks. Bodies stay `throw 0;` or correct-but-
blocked until the compiler session lifts the limitation. Repros
below all fail against the pinned
[`.work-std/cpplet`](../../.work-std/).

New IDs start at **CB-141**.

## Index

| ID | One-line | Severity |
|----|----------|----------|
| _(no open entries yet)_ |  |  |

---

_New CB entries will be added below this line as they are
discovered, with a corresponding row in the index._
