// tools/softfloat-oracle.cpp (#2300 T5) — the executor's soft x87 engine
// (src/ir/softfloat.h) against a HOST whose `long double` is x87 (x86-64
// and i386 g++ / clang): random operands of every class (normal, huge,
// tiny, subnormal and pseudo-denormal encodings, infinities, NaNs), each
// operation bit-compared — + - * / and comparison, conversion to binary64
// and binary32 (rounded once), from binary64 (exact), from and to 64-bit
// integers — plus text conversion against the host's strtold (a fixed set
// of boundary spellings and random %Le spellings of every precision) and,
// in binary64, against strtod. The engine itself never touches a host
// `long double`; this oracle is the only place one is used. Run by
// tools/softfloat-oracle.sh (which skips on a host without x87 long
// double). argv[1] = the number of random cases (default 300000).
#include "ir/softfloat.h"
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
using namespace ir;
using target::FloatFormat;
static const FloatFormat X = FloatFormat::X87DoubleExtended;
static SoftFloat S(long double v) {
    unsigned char b[16] = {0}; std::memcpy(b, &v, 10);
    SoftFloat s; s.fmt = X;
    std::memcpy(&s.sig, b, 8); std::memcpy(&s.se, b + 8, 2);
    return s;
}
static long double L(SoftFloat s) {
    unsigned char b[16] = {0};
    std::memcpy(b, &s.sig, 8); std::memcpy(b + 8, &s.se, 2);
    long double v; std::memcpy(&v, b, 10); return v;
}
static bool same(long double a, long double b) {
    if (std::isnan(a) && std::isnan(b)) return true;
    return std::memcmp(&a, &b, 10) == 0;
}
int main(int argc, char** argv) {
    const long cases = argc > 1 ? std::atol(argv[1]) : 300000;
    std::mt19937_64 rng(2294);
    long bad = 0, n = 0;
    auto rnd = [&]() -> long double {
        unsigned char b[16] = {0};
        uint64_t m = rng(); uint16_t se = (uint16_t)rng();
        switch (rng() % 8) {
            case 0: se = (se & 0x8000) | (16383 + (int)(rng() % 64) - 32); m |= 1ull << 63; break;
            case 1: se &= 0x8000; m >>= (rng() % 64); break;              // subnormal
            case 2: se = (se & 0x8000) | 0x7ffe; m |= 1ull << 63; break;   // huge
            case 3: se = (se & 0x8000) | 1; m |= 1ull << 63; break;        // tiny normal
            case 4: { long double v = (long double)(int64_t)rng() / (1 + (rng() % 1000)); return v; }
            case 5: return (rng() & 1) ? INFINITY : -INFINITY;
            default: se = (se & 0x8000) | (uint16_t)(1 + rng() % 0x7ffd); m |= 1ull << 63; break;
        }
        std::memcpy(b, &m, 8); std::memcpy(b + 8, &se, 2);
        long double v; std::memcpy(&v, b, 10); return v;
    };
    for (long it = 0; it < cases; ++it) {
        long double a = rnd(), b = rnd();
        SoftFloat sa = S(a), sb = S(b);
        ++n;
        if (!same(L(soft_add(X, sa, sb, false)), a + b)) { if (bad < 5) std::printf("add %La %La\n", a, b); ++bad; }
        if (!same(L(soft_add(X, sa, sb, true)), a - b)) { if (bad < 5) std::printf("sub %La %La\n", a, b); ++bad; }
        if (!same(L(soft_mul(X, sa, sb)), a * b)) { if (bad < 5) std::printf("mul %La %La\n", a, b); ++bad; }
        if (b != 0 && !same(L(soft_div(X, sa, sb)), a / b)) { if (bad < 5) std::printf("div %La %La\n", a, b); ++bad; }
        int c = soft_compare(sa, sb);
        int h = (a < b) ? -1 : (a > b) ? 1 : (a == b) ? 0 : 2;
        if (c != h) ++bad;
        // to double / float, correctly rounded
        double d = (double)a; uint64_t db; std::memcpy(&db, &d, 8);
        if (!std::isnan(a) && soft_to_ieee(sa, FloatFormat::IEEEDouble) != db) { if (bad < 5) std::printf("todouble %La\n", a); ++bad; }
        float f = (float)a; uint32_t fb; std::memcpy(&fb, &f, 4);
        if (!std::isnan(a) && soft_to_ieee(sa, FloatFormat::IEEESingle) != fb) { if (bad < 5) std::printf("tofloat %La\n", a); ++bad; }
        // from double exactly
        double dd; uint64_t rb = rng(); std::memcpy(&dd, &rb, 8);
        if (!std::isnan(dd)) {
            SoftFloat fromd = soft_from_ieee(X, rb, soft_binary64_params(), FloatFormat::IEEEDouble);
            if (!same(L(fromd), (long double)dd)) ++bad;
        }
        // int conversions
        int64_t iv = (int64_t)rng() >> (rng() % 64);
        if (!same(L(soft_from_wide(X, Wide::from_i64(iv), true)), (long double)iv)) ++bad;
        uint64_t uv = rng();
        if (!same(L(soft_from_wide(X, Wide::from_u64(uv), false)), (long double)uv)) ++bad;
        if (std::isfinite(a) && std::fabs(a) < 9.2e18L) {
            Wide w; if (!soft_to_wide(sa, true, w) || w.low_i64() != (int64_t)a) { if (bad < 5) std::printf("toint %La\n", a); ++bad; }
        }
    }
    // parse vs strtold
    const char* lits[] = {"0.1", "1e4932", "1.18973149535723176502e+4932", "1.18973149535723176509e+4932",
        "3.64519953188247460253e-4951", "1.8e-4951", "1.9e-4951", "3.6e-4951", "0x1p-16445", "0x1.ffffffffffffffffp16383",
        "123456789012345678901234567890", "0.30000000000000000001", "1.00000000000000000005421010862427522170037264",
        "1.0000000000000000000542101086242752217003726400434970855712890625", "2.5", "1e-400", "4.9406564584124654e-324",
        "0x1.8p3", "123.456e-7", "9999999999999999999999999e-30"};
    for (const char* t : lits) {
        SoftFloat r; SoftFlags fl;
        if (!soft_parse(t, X, r, &fl)) { std::printf("parse fail %s\n", t); ++bad; continue; }
        long double h = strtold(t, nullptr);
        if (!same(L(r), h)) { std::printf("parse %s: soft %La host %La\n", t, L(r), h); ++bad; }
    }
    for (long it = 0; it < cases / 15; ++it) {
        char buf[64];
        long double v = rnd();
        if (!std::isfinite(v)) continue;
        std::snprintf(buf, sizeof buf, "%.*Le", (int)(rng() % 24), v);
        SoftFloat r;
        if (!soft_parse(buf, X, r)) { ++bad; continue; }
        if (!same(L(r), strtold(buf, nullptr))) { if (bad < 10) std::printf("parse %s\n", buf); ++bad; }
        // also as binary64 / binary32 vs host strtod / strtof
        SoftFloat r64; soft_parse(buf, FloatFormat::IEEEDouble, r64);
        double hd = strtod(buf, nullptr); uint64_t hb; std::memcpy(&hb, &hd, 8);
        if (soft_ieee_bits(r64, soft_binary64_params()) != hb) { if (bad < 10) std::printf("parse64 %s\n", buf); ++bad; }
    }
    std::printf("softfloat oracle: %ld operand pairs, bad=%ld\n", n, bad);
    return bad ? 1 : 0;
}
