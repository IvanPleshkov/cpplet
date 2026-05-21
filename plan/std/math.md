# `<cmath>`

**Status:** 🟡 partial — basic arithmetic / rounding / clamping
functions have real bodies and pass behavioural tests across the
`float`, `double`, and `long double` families. Transcendental
functions (`exp`, `log`, `sin`, `cos`, `pow`, `sqrt`, …) remain
stubbed pending real numerical implementations.

## Done

Real bodies + behavioural tests under `tests/std/cmath/`:

- `abs` / `fabs`
- `fmax` / `fmin` / `fdim` / `fma`
- `fmod`
- `floor` / `ceil` / `trunc` / `round`

All three overloads (`float`, `double`, `long double`) are real —
the float / long-double versions forward to the `double` body via
the canonical `(float)floor((double)x)` adapter pattern.

## Stubbed

- Transcendentals (`exp`, `exp2`, `expm1`, `log`, `log10`, `log2`,
  `log1p`, `pow`, `sqrt`, `cbrt`, `hypot`, `sin`, `cos`, `tan`,
  `asin`, `acos`, `atan`, `atan2`, `sinh`, `cosh`, `tanh`, `asinh`,
  `acosh`, `atanh`).
- `remainder`, `remquo`, `frexp`, `ldexp`, `modf`, `scalbn`,
  `scalbln`, `ilogb`, `logb`, `nextafter`, `nexttoward`, `copysign`,
  `nan` / `nanf` / `nanl`.
- `nearbyint`, `rint`, `lrint`, `llrint`, `lround`, `llround`.
- Special functions (`tgamma`, `lgamma`, `erf`, `erfc`, …) and
  classification (`fpclassify`, `isfinite`, …).

## Resolved tree-interp quirks

These all surfaced first through `<cmath>` and are now fixed
upstream — bodies + tests use the canonical cppreference forms:

- `double x = -3.5;` stores -3.5 (previously truncated to -3.0).
- Unary `-x` on a `double` variable correctly flips the sign
  (previously also lost fractional part inside a function body).
- Float / long-double overload forwarders `(float)floor((double)x)`
  resolve through to the `double` body.
- Chained C-style casts `(double)(long long)x` work in a single
  expression.
- Param name `y` in math fn bodies doesn't trigger ambiguity.

## Plan

1. `sqrt` via Newton iteration — most-asked transcendental and
   self-contained.
2. `exp` / `log` family — Taylor / CORDIC fallbacks (acceptable for
   `cpplet`'s scale; no need to chase libm-grade ULP).
3. Trig (`sin` / `cos` / `tan`) — Taylor-on-reduced-range.
4. Fill the `nextafter` / `copysign` / classification family.
