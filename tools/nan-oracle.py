#!/usr/bin/env python3
"""nan-oracle.py ORACLE SUBJECT LABEL PROBE x87|q128|nox87   (#2300 T6 S2)

Compares two outputs of tools/nan-oracle-probe.cpp (PROBE, its source)
line by line: ORACLE from the target's real toolchain, run on the target
(or its emulator); SUBJECT from cpplet (`--target=<t> --execute`) or from
the engine model (tools/nan-oracle.cpp).

Both outputs must be COMPLETE before anything is compared: exactly the
number of lines the probe's source says it prints (counted here from its
tables and its ONE / TWO lists, and from the target's `long double` — x87
(lines `l`), binary128 (lines `q`, #2300 T6 S5) or not probed: the last
argument, from the target compiler — never from either output), the last one
the probe's `end` mark. An empty, truncated or overlong output fails —
a run that died, or a runner that printed nothing, is never a pass.

Then bit for bit, with exactly two documented allowances, each bounded:

  accuracy   a transcendental (exp … lgamma, pow, hypot, atan2, cbrt) whose
             oracle and subject results are both finite and non-zero, of
             the SAME sign, at most MAX_ULPS units in the last place of
             the oracle's value apart: the last bits of a value are not a
             NaN-rule question, and glibc is not correctly rounded where
             the engine is (the worst difference measured is 2 ulps);
             tools/softmath-oracle.sh holds the engine to its 0.501-ulp
             bound against mpmath. The three-operand hypot (`hypot3`) is
             in the list as a VALUE: it is the C++ library's arithmetic,
             and on i386 glibc's sqrtf returns its x87 result unrounded to
             float, one ulp from cpplet's (one line). A special result
             (NaN, infinity, zero), a wrong sign and a wrong magnitude are
             failures.
  two-NaN    fma or fmod (TWO_NAN_VARIES) with TWO OR MORE NaN operands:
             both results must be one of those NaNs, sign and payload,
             quiet. Only these two, each because the code that runs is not
             a fact of the target (docs/design/target-abi.md §8.1 gives
             the evidence): x86_64's fma is an ifunc — the FMA3 code on a
             CPU that has it (the first NaN of b, a, c, measured), glibc's
             generic soft fma on one that does not (`x * y + z`: the
             product first); and fmod's choice moved with a glibc release
             (the second NaN on the build the softmath oracle first
             measured, the first on 2.39). Every other function — atan2,
             nextafter, nexttoward, remainder, remquo, fmin, fmax, fdim,
             pow, hypot, the eight fmaximum / fminimum ones, the
             three-operand hypot — is pinned bit for bit like the
             operators: each description models its choice per format
             (`target::NanRules::libm`). The model and cpplet still
             compute ONE choice for fma and fmod, the one measured where
             the descriptions were written, so the count of two-NaN
             allowances used, printed on success, reads 0 on such a
             machine.

The OPERATORS have no allowance: two NaN operands of `+ - * /` follow the
target's rule exactly — for the probe's code pattern (see its header: the
operand order of a commutative operator is the compiler's choice).

Exit 0 when every line agrees; 1 otherwise (the first mismatches printed).
"""
import re
import sys
from fractions import Fraction

NANS = {'qn+5', '-qn+7', 'sn+3', '-sn+9'}
TRANSCENDENTAL = {'exp', 'exp2', 'expm1', 'log', 'log10', 'log2', 'log1p', 'cbrt', 'sin',
                  'cos', 'tan', 'asin', 'acos', 'atan', 'sinh', 'cosh', 'tanh', 'asinh',
                  'acosh', 'atanh', 'erf', 'erfc', 'tgamma', 'lgamma', 'pow', 'hypot', 'atan2',
                  'hypot3'}
TWO_NAN_VARIES = {'fma', 'fmod'}
MAX_ULPS = 4
PRECISION = {'f': 24, 'd': 53, 'l': 64, 'q': 113, 'h': 11, 'b': 8}


def decode(fmt, text):
    """(cls, sign, payload-without-quiet-bit, quiet) of a value; cls in
    nan / inf / zero / finite."""
    if fmt == 'i':                       # an integer result
        return 'int', 0, 0, False
    if fmt in ('h', 'b'):
        v = int(text, 16)
        eb, fb = (5, 10) if fmt == 'h' else (8, 7)
        sign, e, frac = v >> 15, (v >> fb) & ((1 << eb) - 1), v & ((1 << fb) - 1)
        if e == (1 << eb) - 1 and frac:
            return 'nan', sign, frac & ((1 << (fb - 1)) - 1), bool(frac >> (fb - 1))
        if e == (1 << eb) - 1:
            return 'inf', sign, 0, False
        return ('zero' if e == 0 and frac == 0 else 'finite'), sign, 0, False
    if fmt == 'q':
        hi, lo = text.split(':')
        v = int(hi, 16) << 64 | int(lo, 16)
        sign, e, frac = v >> 127, (v >> 112) & 0x7fff, v & ((1 << 112) - 1)
        if e == 0x7fff and frac:
            return 'nan', sign, frac & ((1 << 111) - 1), bool(frac >> 111)
        if e == 0x7fff:
            return 'inf', sign, 0, False
        return ('zero' if e == 0 and frac == 0 else 'finite'), sign, 0, False
    if fmt == 'l':
        se, sig = text.split(':')
        se, sig = int(se, 16), int(sig, 16)
        sign, e = se >> 15, se & 0x7fff
        if e == 0x7fff and sig & ((1 << 63) - 1):
            return 'nan', sign, sig & ((1 << 62) - 1), bool(sig >> 62 & 1)
        if e == 0x7fff:
            return 'inf', sign, 0, False
        return ('zero' if sig == 0 else 'finite'), sign, 0, False
    v = int(text, 16)
    eb, fb = (8, 23) if fmt == 'f' else (11, 52)
    sign = v >> (eb + fb)
    e = (v >> fb) & ((1 << eb) - 1)
    frac = v & ((1 << fb) - 1)
    if e == (1 << eb) - 1 and frac:
        return 'nan', sign, frac & ((1 << (fb - 1)) - 1), bool(frac >> (fb - 1))
    if e == (1 << eb) - 1:
        return 'inf', sign, 0, False
    return ('zero' if e == 0 and frac == 0 else 'finite'), sign, 0, False


def value(fmt, text):
    """The exact value of a finite non-zero result, and the exponent of
    its leading bit."""
    if fmt == 'q':
        hi, lo = text.split(':')
        bits = int(hi, 16) << 64 | int(lo, 16)
        neg, e, frac = bits >> 127, (bits >> 112) & 0x7fff, bits & ((1 << 112) - 1)
        m = frac | (1 << 112) if e else frac
        v = Fraction(m) * Fraction(2) ** ((e if e else 1) - 16383 - 112)
    elif fmt == 'l':
        se, sig = text.split(':')
        se, sig = int(se, 16), int(sig, 16)
        e = se & 0x7fff
        v = Fraction(sig) * Fraction(2) ** ((e if e else 1) - 16383 - 63)
        neg = se >> 15
    else:
        bits = int(text, 16)
        eb, fb = (8, 23) if fmt == 'f' else (11, 52)
        bias = (1 << (eb - 1)) - 1
        neg = bits >> (eb + fb)
        e = (bits >> fb) & ((1 << eb) - 1)
        frac = bits & ((1 << fb) - 1)
        m = frac | (1 << fb) if e else frac
        v = Fraction(m) * Fraction(2) ** ((e if e else 1) - bias - fb)
    lead = v.numerator.bit_length() - v.denominator.bit_length()
    if Fraction(2) ** lead > v:
        lead -= 1
    return (-v if neg else v), lead


def ulps_apart(fmt, x, y):
    """|x - y| in units of the last place of x (both finite, non-zero)."""
    vx, lead = value(fmt, x)
    vy, _ = value(fmt, y)
    return abs(vx - vy) / Fraction(2) ** (lead - PRECISION[fmt] + 1)


def expected_lines(probe, has_l, has_h=False):
    """How many lines the probe prints, from its source: N operands (Z of
    them zeros, which the division skips); per format the four operators,
    the conversions, every ONE function N times, every TWO / TWOQ one N^2
    times, fma and every THREE one N^3 times; on a target whose `long
    double` is probed every TOWARD one N^2 times in each format; then the
    `end` mark."""
    src = open(probe).read()
    names = re.findall(r'"([^"]*)"', re.search(r'nm\[N\] = \{([^}]*)\}', src).group(1))
    n = len(names)
    z = sum(1 for x in names if x in ('0', '-0'))
    body = src[src.index('int main()'):]
    ones = len(re.findall(r'\bONE\(\w+\)', body))
    twos = len(re.findall(r'\bTWOQ?\(\w+\)', body))       # TWO and remquo's TWOQ
    threes = len(re.findall(r'\bTHREE\(\w+\)', body))     # hypot3
    towards = len(re.findall(r'\bTOWARD\(\w+\)', body))   # `long double` probed
    fmts = 3 if has_l else 2
    per = 3 * n * n + n * (n - z) + ones * n + twos * n * n + (1 + threes) * n ** 3
    cvt = n * fmts + (n if has_l else 0)   # `cvt` per format, plus `cvtl`
    toward = towards * 3 * n * n if has_l else 0
    # lrint / llrint / lround / llround: the operands and the NX extra
    # values per format, and one more for `long double` (rounds to 2^63)
    nx = len(re.findall(r'"([^"]*)"', re.search(r'xnm\[NX\] = \{([^}]*)\}', src).group(1)))
    lr = 4 * (n + nx) * fmts + (4 if has_l else 0)
    # binary16 / bfloat16: four operators each, a cvt each way
    h16 = 2 * (3 * n * n + n * (n - z) + 2 * n) if has_h else 0
    return fmts * per + cvt + toward + lr + h16 + 1


NAN_IN = {'qn+5': (0, 5), '-qn+7': (1, 7), 'sn+3': (0, 3), '-sn+9': (1, 9)}


def main(argv):
    shape = argv[5].split(',') if len(argv) == 6 else []
    if len(argv) != 6 or shape[0] not in ('x87', 'q128', 'nox87') \
            or any(f != 'h16' for f in shape[1:]):
        print('usage: nan-oracle.py ORACLE SUBJECT LABEL PROBE x87|q128|nox87[,h16]')
        return 2
    oracle, subject, label, probe = argv[1:5]
    a = [l for l in open(oracle).read().split('\n') if l]
    b = [l for l in open(subject).read().split('\n') if l]
    has_l = shape[0] in ('x87', 'q128')
    want = expected_lines(probe, has_l, 'h16' in shape[1:])
    for name, lines in (('the oracle', a), (label, b)):
        if len(lines) != want or lines[-1] != 'end':
            print('  FAIL %s: %s printed %d lines%s; the probe prints %d, the last `end`'
                  % (label, name, len(lines),
                     '' if lines and lines[-1] == 'end' else ' (no end mark)', want))
            return 1
    a, b = a[:-1], b[:-1]
    bad = []
    allowed = {'accuracy': 0, 'two-NaN': 0}
    worst = Fraction(0)
    for x, y in zip(a, b):
        fx, call, vx = x.split(' ')
        fy, cally, vy = y.split(' ')
        if (fx, call) != (fy, cally):
            print('  FAIL %s: line order differs: %r vs %r' % (label, x, y))
            return 1
        if vx == vy:
            continue
        op = call.split('(')[0]
        args = call[call.index('(') + 1:-1].split(',')
        cx, cy = decode(fx, vx), decode(fx, vy)
        if op in TRANSCENDENTAL and cx[0] == 'finite' and cy[0] == 'finite' \
                and cx[1] == cy[1]:
            d = ulps_apart(fx, vx, vy)
            if d <= MAX_ULPS:
                allowed['accuracy'] += 1
                worst = max(worst, d)
                continue
        nan_args = [s for s in args if s in NANS]
        if op in TWO_NAN_VARIES and len(nan_args) >= 2 and cx[0] == 'nan' and cy[0] == 'nan' \
                and cx[3] and cy[3] \
                and any(NAN_IN[s] == (cx[1], cx[2]) for s in nan_args) \
                and any(NAN_IN[s] == (cy[1], cy[2]) for s in nan_args):
            allowed['two-NaN'] += 1
            continue
        bad.append('%s %s: oracle %s, subject %s' % (fx, call, vx, vy))
    if bad:
        print('  FAIL %s: %d of %d results differ' % (label, len(bad), len(a)))
        for l in bad[:25]:
            print('      ' + l)
        if len(bad) > 25:
            print('      … %d more' % (len(bad) - 25))
        return 1
    print('  ok — %s: %d results bit for bit (allowed: %d accuracy, worst %.2f ulp;'
          ' %d two-NaN)' % (label, len(a), allowed['accuracy'], float(worst),
                            allowed['two-NaN']))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
