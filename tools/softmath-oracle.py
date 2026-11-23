#!/usr/bin/env python3
"""tools/softmath-oracle.py (#2300 T5 review round 1, B1)

The soft <cmath> transcendentals (src/ir/softtrans.cpp) against mpmath,
the reference: reads the lines of `softmath-oracle dump N` on stdin —
`fn A B R`, each value an x87 encoding `sexp:significand` in hex — and
measures |R - f(A, B)| in units in the last place of the x87 format at the
exact value's binade (subnormal spacing below the normal range), with
mpmath at `--prec` bits (default 320). A result that must overflow is
checked as infinity, an exact zero as a signed zero.

Prints per function the number of cases, the maximum error and its
argument, and FAILs any function above its bound (`--bound`, default
0.501 ulp — the documented bound of docs/design/target-abi.md §6).
Needs mpmath (`pip install mpmath==1.4.1`; `PYTHONPATH` may point at it);
without it: a failure when $CI is set, a loud SKIPPED otherwise.
"""
import argparse
import sys

try:
    import mpmath
    from mpmath import mp, mpf
except ImportError:
    import os
    if os.environ.get("CI"):
        print("softmath oracle: FAIL — mpmath is not installed (pip install mpmath==1.4.1); "
              "under $CI the bound must be checked")
        sys.exit(1)
    print("softmath oracle: SKIPPED — NOT CHECKED: mpmath is not installed (pip install mpmath==1.4.1)")
    sys.exit(0)

# Per format: (p significand digits, emax, emin of the normals,
# exponent field bits, width) — the dump's tag names the format.
FORMATS = {
    "x87": (64, 16383, -16382, 15, 80),
    "f64": (53, 1023, -1022, 11, 64),
    "f32": (24, 127, -126, 8, 32),
    "q128": (113, 16383, -16382, 15, 128),   # IEEE binary128 (#2300 T6 S3)
}


def decode(h, tag):
    P, EMAX, EMIN, EB, W = FORMATS[tag]
    if tag == "x87":
        se, sig = h.split(":")
        se = int(se, 16)
        sig = int(sig, 16)
        neg = (se >> 15) & 1
        E = se & 0x7FFF
        if E == 0x7FFF:
            return ("nan" if sig & ((1 << 63) - 1) else "inf"), neg
        e = (E if E else 1) - EMAX - 63
        v = mpf(sig) * mpf(2) ** e
        return (-v if neg else v), neg
    bits = int(h, 16)
    neg = (bits >> (W - 1)) & 1
    E = (bits >> (P - 1)) & ((1 << EB) - 1)
    frac = bits & ((1 << (P - 1)) - 1)
    if E == (1 << EB) - 1:
        return ("nan" if frac else "inf"), neg
    sig = frac | ((1 << (P - 1)) if E else 0)
    e = (E if E else 1) - EMAX - (P - 1)
    v = mpf(sig) * mpf(2) ** e
    return (-v if neg else v), neg


def ulp(x, tag):
    """The format's ulp at |x|'s binade."""
    P, EMAX, EMIN, EB, W = FORMATS[tag]
    x = abs(x)
    if x == 0:
        return mpf(2) ** (EMIN - (P - 1))
    e = int(mpmath.floor(mpmath.log(x, 2)))
    # guard the floor of log2 against rounding
    if mpf(2) ** e > x:
        e -= 1
    if mpf(2) ** (e + 1) <= x:
        e += 1
    if e < EMIN:
        e = EMIN
    return mpf(2) ** (e - (P - 1))


MAXV = {}   # per format, set in setup(), at the working precision


def ref(fn, a, b):
    if fn == "exp": return mpmath.exp(a)
    if fn == "exp2": return mpmath.power(2, a)
    if fn == "expm1": return mpmath.expm1(a)
    if fn == "log": return mpmath.log(a)
    if fn == "log10": return mpmath.log10(a)
    if fn == "log2": return mpmath.log(a, 2)
    if fn == "log1p": return mpmath.log1p(a)
    if fn == "pow":
        if a < 0:
            if b != mpmath.floor(b):
                raise ValueError("pow domain")      # a NaN: checked by the glibc pass
            m = mpmath.power(-a, b)
            return -m if int(b) % 2 else m
        return mpmath.power(a, b)
    if fn == "cbrt": return mpmath.cbrt(a) if a >= 0 else -mpmath.cbrt(-a)
    if fn == "hypot": return mpmath.hypot(a, b)
    if fn == "sin": return mpmath.sin(a)
    if fn == "cos": return mpmath.cos(a)
    if fn == "tan": return mpmath.tan(a)
    if fn == "asin": return mpmath.asin(a)
    if fn == "acos": return mpmath.acos(a)
    if fn == "atan": return mpmath.atan(a)
    if fn == "atan2": return mpmath.atan2(a, b)
    if fn == "sinh": return mpmath.sinh(a)
    if fn == "cosh": return mpmath.cosh(a)
    if fn == "tanh": return mpmath.tanh(a)
    if fn == "asinh": return mpmath.asinh(a)
    if fn == "acosh": return mpmath.acosh(a)
    if fn == "atanh": return mpmath.atanh(a)
    if fn == "erf": return mpmath.erf(a)
    if fn == "erfc": return mpmath.erfc(a)
    if fn == "tgamma": return mpmath.gamma(a)
    if fn == "lgamma":
        if a > 0:
            return mpmath.loggamma(a)
        return mpmath.log(abs(mpmath.gamma(a)))
    raise ValueError(fn)


def setup(prec):
    if hasattr(sys, "set_int_max_str_digits"):
        sys.set_int_max_str_digits(0)
    mp.prec = prec
    for tag, (P, EMAX, EMIN, EB, W) in FORMATS.items():
        MAXV[tag] = (mpf(2) ** P - 1) * mpf(2) ** (EMAX - (P - 1))


def measure(line):
    """(fn/format, error in ulps or None for a skipped case, the case) of one dump line."""
    parts = line.split()
    if len(parts) != 5:
        return None
    fn, tag, ha, hb, hr = parts
    a, _ = decode(ha, tag)
    b, _ = decode(hb, tag)
    r, rneg = decode(hr, tag)
    key = "%s %s" % (tag, fn)
    case = "%s %s(%s, %s) = %s" % (tag, fn, ha, hb, hr)
    if isinstance(a, str) or isinstance(b, str) or a == 0 or (fn in ("pow", "hypot", "atan2") and b == 0):
        return (key, None, case)     # infinities, signed zeros: the glibc pass checks them bit for bit
    try:
        exact = ref(fn, a, b)
    except (ValueError, ZeroDivisionError, OverflowError, mpmath.libmp.NoConvergence):
        return (key, None, case)
    if isinstance(exact, mpmath.mpc):
        return (key, 0.0 if r == "nan" else float("inf"), case)
    mx = MAXV[tag]
    big = abs(exact) > mx + ulp(mx, tag) / 2
    if r == "nan":
        err = float("inf")
    elif r == "inf":
        err = 0.0 if big and (exact < 0) == bool(rneg) else float("inf")
    elif big:
        err = float("inf")
    else:
        err = float(abs(r - exact) / ulp(exact, tag))
    return (key, err, case + " exact " + mpmath.nstr(exact, 25))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--prec", type=int, default=320)
    ap.add_argument("--bound", type=float, default=0.501)
    ap.add_argument("-j", type=int, default=1)
    args = ap.parse_args()
    setup(args.prec)
    lines = sys.stdin.readlines()
    if args.j > 1:
        import multiprocessing
        with multiprocessing.Pool(args.j, initializer=setup, initargs=(args.prec,)) as pool:
            results = pool.map(measure, lines, chunksize=64)
    else:
        results = [measure(l) for l in lines]
    stats = {}
    for res in results:
        if res is None:
            continue
        fn, err, case = res
        st = stats.setdefault(fn, {"n": 0, "max": 0.0, "at": "", "skip": 0, "bad": 0})
        if err is None:
            st["skip"] += 1
            continue
        st["n"] += 1
        if err > st["max"]:
            st["max"] = err
            st["at"] = case
        if err > args.bound:
            st["bad"] += 1
            if st["bad"] <= 3:
                print("  over %s: err %.4g ulp" % (case, err))
    fails = 0
    for fn, st in stats.items():
        verdict = "ok" if st["bad"] == 0 else "FAIL"
        if st["bad"]:
            fails += 1
        print("%-11s %6d cases  max %.6f ulp  %s  [%s]" % (fn, st["n"], st["max"], verdict, st["at"]))
    print("softmath oracle (mpmath, bound %.3f ulp): %s" % (args.bound, "FAIL" if fails else "ok"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
