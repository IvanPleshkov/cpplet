# `<chrono>`

**Status:** 🚧 declarations + same-period arithmetic implemented;
behavioural tests blocked on a `<chrono>`-local member-method
lookup gap.

## Done

- `duration<Rep, Period>` class with real bodies for: default ctor,
  by-value `Rep` ctor, copy ctor / assignment, `count()`, unary `+` /
  `-`, `operator+=` / `-=` / `*=` / `/=` / `%=`, `++` / `--`,
  `zero()` / `min()` / `max()` static factories.
- Free `operator+` / `-` / `*` / `/` / `%` and the comparison family
  (`==` / `!=` / `<` / `>` / `<=` / `>=`) all implemented for the
  **same-`Period`** path.
- `duration_cast<ToDuration>(d)` — converts via raw
  `Period::num`/`den` access (sidesteps `ratio_divide`'s CB-40-blocked
  consumer code).
- `floor` / `ceil` / `round` / `abs` for durations.

## Stubbed

- Cross-`Period` arithmetic (`hours{1} + seconds{30}`). Requires a
  `common_type<duration, duration>` specialisation that computes
  `ratio<gcd(num1, num2), lcm(den1, den2)>` per
  [time.duration.common]/1.
- `time_point` arithmetic / casts.
- All clocks (`system_clock`, `steady_clock`, `high_resolution_clock`,
  `file_clock`, `utc_clock`, …) — need OS time source plumbing.
- Calendar types (`year_month_day`, etc.) — large standalone surface.
- Formatting / parsing.

## Blocked tests

Test files exist under `tests/std/chrono/` but are pinned by `.skip`
files. The only one that passes is `duration_compare.in` — it
exercises the comparison operators which read `count()` indirectly
through the free function templates rather than through user-side
method calls.

### Header-local quirk: `s.count()` member lookup misses on `seconds`

```cpp
#include <chrono>
int main() {
    std::chrono::seconds s(42);
    return (int)s.count();   // ❌ "method not found"
}
```

Equivalent stripped-down code (`duration` class extracted verbatim
into a tmp file, same template params) works:

```cpp
namespace std::chrono {
template<class Rep, class Period = ratio<1>>
class duration {
    Rep rep_;
public:
    constexpr explicit duration(Rep r) : rep_(r) {}
    constexpr Rep count() const { return rep_; }
};
using seconds = duration<long long>;
}
int main() {
    std::chrono::seconds s(42);
    return (int)s.count();    // ✅ returns 42
}
```

The difference is whatever comes after `class duration` in the full
header — the clock classes (`system_clock`, `steady_clock`, …) each
have `using duration = chrono::duration<rep, period>;` aliases.
Something in that chain confuses the member-method lookup at the
call site, even though the operator== free function (which reads
`a.count()` from inside its template body) resolves fine.

Note: tests build their negatives via `0 - n` rather than `-n` per
the [`<cmath>` note in math.md](math.md), and consume the same
quirks documented there for shared headers.

## Plan

1. Narrow the `count()`-lookup gap to a numbered CB once it
   reproduces in a smaller test.
2. Activate the existing `tests/std/chrono/duration_*.in` files
   once the lookup gap lifts.
3. Once `common_type<duration, duration>` lands, implement
   cross-`Period` arithmetic.
4. Tackle `time_point`, clocks, calendar — large independent
   chunks.
