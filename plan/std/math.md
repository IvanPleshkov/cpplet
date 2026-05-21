# `<cmath>`

**Status:** 🟡 partial — basic arithmetic / rounding / clamping
functions have real bodies and pass behavioural tests for the
**`double`** family. `float` and `long double` overloads of the same
functions are stubbed (`throw 0;`) because of overload-set quirks
described below. Transcendental functions (`exp`, `log`, `sin`,
`cos`, `pow`, `sqrt`, …) remain stubbed — they need real numerical
implementations (CORDIC / Taylor / etc.).

## Done

- `double` overloads with real bodies and behavioural tests under
  `tests/std/cmath/`:
  - `abs` / `fabs`
  - `fmax` / `fmin` / `fdim` / `fma`
  - `fmod`
  - `floor` / `ceil` / `trunc` / `round`

## Stubbed

- `float` / `long double` overloads of every function listed above
  (see Header-local quirk 3 below).
- All transcendentals (`exp`, `exp2`, `expm1`, `log`, `log10`,
  `log2`, `log1p`, `pow`, `sqrt`, `cbrt`, `hypot`, `sin`, `cos`,
  `tan`, `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`,
  `asinh`, `acosh`, `atanh`).
- `remainder`, `remquo`, `frexp`, `ldexp`, `modf`, `scalbn`,
  `scalbln`, `ilogb`, `logb`, `nextafter`, `nexttoward`, `copysign`,
  `nan` / `nanf` / `nanl`.
- `nearbyint`, `rint`, `lrint`, `llrint`, `lround`, `llround`.
- Special functions (`tgamma`, `lgamma`, `erf`, `erfc`, …) and
  classification (`fpclassify`, `isfinite`, …).

## Header-local quirks

These are tree-interp quirks that surfaced specifically through
`<cmath>` and are routed around in the bodies / tests. **Not** filed
in [compiler-blockers.md](compiler-blockers.md) because the
work-around in this header is local and unambiguous; if the same
quirks surface elsewhere they should be promoted.

### 1. Negative-double literal loses fractional part

```cpp
double x = -3.5;
int main() { return (int)(x * 100); }   // ❌ exits 212 (so x == -3.0), not 162
```

`double x = -3.5;` parses but stores `-3.0`. Same for any other
fractional negative literal — the unary `-` on a fractional literal
truncates.

`0.0 - 3.5` works (yields `-3.5`).

Surfaced in tests as: `std::fabs(-3.5)` looking like it returns
`3.0` rather than `3.5`. Tests under `tests/std/cmath/` therefore
build their negative inputs via subtraction.

### 2. Unary `-x` on a negative double variable also loses precision

```cpp
inline double f(double x) { return -x; }
int main() { double n = 0.0 - 3.5; return (int)(f(n) * 100); }
// ❌ exit 44 (so f(n) == 3.0); expected exit 94 (3.5 * 100 mod 256)
```

`-x` where `x` carries a fractional value yields the integer part
only. Replacing with `0.0 - x` preserves precision.

This is why every `<cmath>` body that needs to flip a sign uses
`0.0 - x` instead of `-x`:

```cpp
inline double fabs(double x) { return x < 0 ? 0.0 - x : x; }
```

### 3. `float` / `long double` overload forwarders mis-route

The canonical libstdc++ pattern for the secondary overloads is:

```cpp
inline float floor(float x) { return (float)floor((double)x); }
```

In tree-interp the chained `(double)x` argument doesn't bind the
inner `floor(double)` overload — the call mis-resolves and the
member picker either picks the same `float` overload (infinite
recursion) or reports "unsupported statement kind".

Until the overload-set narrowing widens to cover same-name, same-arity,
different-arg-type forwarders, `<cmath>` exposes only the `double`
overloads with real bodies and leaves `float` / `long double` as
`throw 0;`.

### 4. Chained C-style casts break with floats

```cpp
inline double trunc(double x) { return (double)(long long)x; }
//                              ❌ "unsupported statement kind"
```

The body has to split the cast through a named local:

```cpp
inline double trunc(double x) {
    long long n = (long long)x;
    return (double)n;
}
```

### 5. `if (y == 0.0)` ambiguity in math-fn body

```cpp
inline double fmod(double x, double y) {
    if (y == 0.0) return 0.0;   // ❌ "ambiguous or unresolved name" on `y`
    ...
}
```

Renaming the parameter (`d` instead of `y`) clears it. Maybe the
single-letter name aliases against another scope. Cosmetic but
repeatable — every `<cmath>` body avoids `y` as a parameter name.

## Plan

1. Reach a point where the **header-local quirks** above can be
   audited as either fixable in tree-interp (promote to canonical
   compiler-blockers) or accepted as `<cmath>`-specific.
2. Implement transcendentals against either:
   - a `__builtin_*` intrinsic family the compiler session exposes,
     or
   - hand-rolled Taylor / CORDIC fallbacks (acceptable for `cpplet`'s
     scale).
3. Activate `float` / `long double` overloads once the forwarder
   quirk in 3 lifts.
