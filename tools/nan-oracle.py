#!/usr/bin/env python3
"""nan-oracle.py ORACLE SUBJECT [label]   (#2300 T6 S2)

Compares two outputs of tools/nan-oracle-probe.cpp line by line: ORACLE
from the target's real toolchain, run on the target (or its emulator);
SUBJECT from cpplet (`--target=<t> --execute`) or from the engine model
(tools/nan-oracle.cpp). Bit for bit, with exactly two documented
allowances:

  accuracy   a transcendental (exp … lgamma, pow, hypot, atan2, cbrt) whose
             oracle and subject results are both finite and non-zero: the
             VALUE is not a NaN-rule question, and glibc is not correctly
             rounded where the engine is; tools/softmath-oracle.sh holds
             the engine to its 0.501-ulp bound against mpmath. A special
             result (NaN, infinity, zero) is still bit for bit.
  two-NaN    a <cmath> function (fma included) with TWO OR MORE NaN
             operands: the result must be one of those NaNs, sign and
             payload, quieted. Which one is not a fact of the target:
             glibc picks it per function, per build and per CPU (x86_64's
             fma is an ifunc: the FMA3 instruction's operand order on a
             CPU that has it, the soft path's on one that does not;
             fmod returns the first NaN on glibc 2.39 and the second on
             the build the softmath oracle first measured) — IEEE 754
             leaves it open (6.2.3). The OPERATORS have no allowance: two
             NaN operands of `+ - * /` follow the target's rule exactly.

Exit 0 when every line agrees; 1 otherwise (the first mismatches printed).
"""
import sys

NANS = {'qn+5', '-qn+7', 'sn+3', '-sn+9'}
TRANSCENDENTAL = {'exp', 'exp2', 'expm1', 'log', 'log10', 'log2', 'log1p', 'cbrt', 'sin',
                  'cos', 'tan', 'asin', 'acos', 'atan', 'sinh', 'cosh', 'tanh', 'asinh',
                  'acosh', 'atanh', 'erf', 'erfc', 'tgamma', 'lgamma', 'pow', 'hypot', 'atan2'}
OPERATORS = {'+', '-', '*', '/', 'cvt', 'cvtl'}


def decode(fmt, text):
    """(cls, sign, payload-without-quiet-bit, quiet) of a value; cls in
    nan / inf / zero / finite."""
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


NAN_IN = {'qn+5': (0, 5), '-qn+7': (1, 7), 'sn+3': (0, 3), '-sn+9': (1, 9)}


def main(argv):
    oracle, subject = argv[1], argv[2]
    label = argv[3] if len(argv) > 3 else subject
    a = open(oracle).read().split('\n')
    b = open(subject).read().split('\n')
    a = [l for l in a if l]
    b = [l for l in b if l]
    bad = []
    allowed = {'accuracy': 0, 'two-NaN': 0}
    if len(a) != len(b):
        print('  FAIL %s: %d lines, the oracle has %d' % (label, len(b), len(a)))
        return 1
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
        if op in TRANSCENDENTAL and cx[0] == 'finite' and cy[0] == 'finite':
            allowed['accuracy'] += 1
            continue
        nan_args = [s for s in args if s in NANS]
        if op not in OPERATORS and len(nan_args) >= 2 and cy[0] == 'nan' and cx[0] == 'nan' \
                and cy[3] and any(NAN_IN[s] == (cy[1], cy[2]) for s in nan_args):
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
    print('  ok — %s: %d results bit for bit (allowed: %d accuracy, %d two-NaN)'
          % (label, len(a), allowed['accuracy'], allowed['two-NaN']))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
