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
#include "target/target.h"
#include <cfloat>
#include <charconv>
#include <string>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

// #2300 T6 S2 — the NaN rules of the description this host IS (the
// oracle runs on x86_64 and compares with its own hardware).
static const target::NanRules& host_nan(target::FloatFormat f) {
    static const target::TargetInfo& ti = target::default_target().info;
    static target::NanRules r[target::kFloatFormatCount];
    r[static_cast<int>(f)] = ti.nan_rules(f);
    return r[static_cast<int>(f)];
}
// How a conversion from the host's x87 format reads its source (#2300
// T6 S4): the host description's fact, which this oracle measures.
static target::X87Reading host_reading(target::FloatFormat to) {
    return target::default_target().info.x87_conversion_reading(to);
}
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
// Bit-exact, NaNs included: a NaN's sign and payload are results too.
static bool same(long double a, long double b) {
    return std::memcmp(&a, &b, 10) == 0;
}
int main(int argc, char** argv) {
    const long cases = argc > 1 ? std::atol(argv[1]) : 300000;
    std::mt19937_64 rng(2294);
    long bad = 0, n = 0;
    auto rnd = [&]() -> long double {
        unsigned char b[16] = {0};
        uint64_t m = rng(); uint16_t se = (uint16_t)rng();
        switch (rng() % 11) {
            case 8: {                                                   // NaN
                se = (se & 0x8000) | 0x7fff;
                const bool quiet = rng() & 1;
                const uint64_t payload = (rng() & 1) ? (rng() % 16) : (rng() & ((1ull << 62) - 1));
                m = (1ull << 63) | (quiet ? (1ull << 62) : 0) | payload;
                if (!quiet && (m & ((1ull << 62) - 1)) == 0) m |= 1;      // an SNaN needs a payload
                break;
            }
            case 9: {                                                   // invalid encodings
                switch (rng() % 4) {
                    case 0: se = (se & 0x8000) | (uint16_t)(1 + rng() % 0x7ffe); m &= ~(1ull << 63); break; // unnormal
                    case 1: se = (se & 0x8000) | 0x7fff; m &= ~(1ull << 63); break;        // pseudo-NaN / -inf
                    case 2: se = (se & 0x8000) | (uint16_t)(1 + rng() % 0x7ffe); m = 0; break; // pseudo-zero
                    default: se &= 0x8000; m |= 1ull << 63; break;                         // pseudo-denormal (valid)
                }
                break;
            }
            case 10: return (rng() & 1) ? 0.0L : -0.0L;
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
        if (!same(L(soft_add(X, host_nan(X), sa, sb, false)), a + b)) { if (bad < 5) std::printf("add %La %La\n", a, b); ++bad; }
        if (!same(L(soft_add(X, host_nan(X), sa, sb, true)), a - b)) { if (bad < 5) std::printf("sub %La %La\n", a, b); ++bad; }
        if (!same(L(soft_mul(X, host_nan(X), sa, sb)), a * b)) { if (bad < 5) std::printf("mul %La %La\n", a, b); ++bad; }
        if (!same(L(soft_div(X, host_nan(X), sa, sb)), a / b)) { if (bad < 5) std::printf("div %La %La\n", a, b); ++bad; }
        if (!same(L(soft_neg(sa)), -a)) ++bad;
        int c = soft_compare(sa, sb);
        int h = (a < b) ? -1 : (a > b) ? 1 : (a == b) ? 0 : 2;
        if (c != h) ++bad;
        // to double / float, correctly rounded
        double d = (double)a; uint64_t db; std::memcpy(&db, &d, 8);
        if (soft_to_ieee(sa, FloatFormat::IEEEDouble, host_reading(FloatFormat::IEEEDouble)) != db) { if (bad < 5) std::printf("todouble %La\n", a); ++bad; }
        float f = (float)a; uint32_t fb; std::memcpy(&fb, &f, 4);
        if (soft_to_ieee(sa, FloatFormat::IEEESingle, host_reading(FloatFormat::IEEESingle)) != fb) { if (bad < 5) std::printf("tofloat %La\n", a); ++bad; }
        // to binary16 / bfloat16: libgcc's __truncxfhf2 / __truncxfbf2,
        // which read J differently from the unit — every encoding class,
        // the invalid ones included, through the host description's
        // reading (#2300 T6 S4).
        {
            const _Float16 h = (_Float16)a; std::uint16_t hb; std::memcpy(&hb, &h, 2);
            if (soft_to_ieee(sa, FloatFormat::IEEEHalf, host_reading(FloatFormat::IEEEHalf)) != hb) { if (bad < 5) std::printf("tohalf %La\n", a); ++bad; }
            const __bf16 g = (__bf16)a; std::uint16_t gb; std::memcpy(&gb, &g, 2);
            if (soft_to_ieee(sa, FloatFormat::BFloat16, host_reading(FloatFormat::BFloat16)) != gb) { if (bad < 5) std::printf("tobf16 %La\n", a); ++bad; }
        }
        // from double exactly
        double dd; uint64_t rb = rng(); std::memcpy(&dd, &rb, 8);
        {
            SoftFloat fromd = soft_from_ieee(X, rb, soft_binary64_params(), FloatFormat::IEEEDouble);
            if (!same(L(fromd), (long double)dd)) { if (bad < 5) std::printf("fromdouble %016llx\n", (unsigned long long)rb); ++bad; }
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
    // Text: soft_format against glibc's printf (%.*Le / %.*Lf / %.*Lg /
    // %La / %.*La, flags #, +) and libstdc++'s to_chars (shortest plain,
    // fixed, scientific, general, hex; with a precision).
    for (long it = 0; it < cases / 30; ++it) {
        long double v = rnd();
        if (rng() % 4 == 0) v = (long double)(int64_t)(rng() % 2000000) / (1 + (rng() % 1000));
        if (rng() % 8 == 0) v = std::ldexp((long double)(rng() % 1000), (int)(rng() % 200) - 100);
        const SoftFloat sv = S(v);
        // Canonical encodings only: glibc's printf and libstdc++'s
        // to_chars disagree with each other on a pseudo-denormal, and an
        // invalid encoding has no value to print.
        {
            const bool lead = (sv.sig.lo >> 63) != 0, e0 = (sv.se & 0x7fff) == 0;
            if (e0 == lead && !sv.sig.is_zero()) continue;
        }
        char buf[6000];
        const int p = (int)(rng() % 25);
        auto chk = [&](const std::string& mine, const char* host, const char* what) {
            if (mine != host) {
                if (bad < 12) std::printf("fmt %s %La: soft [%.80s] host [%.80s]\n", what, v, mine.c_str(), host);
                ++bad;
            }
        };
        std::snprintf(buf, sizeof buf, "%.*Le", p, v); chk(soft_format(sv, 'e', p, 0), buf, "%Le");
        std::snprintf(buf, sizeof buf, "%#+.*Lg", p, v); chk(soft_format(sv, 'g', p, kSoftFmtAlt | kSoftFmtPlus), buf, "%#+Lg");
        std::snprintf(buf, sizeof buf, "%.*Lg", p, v); chk(soft_format(sv, 'g', p, 0), buf, "%Lg");
        std::snprintf(buf, sizeof buf, "%La", v); chk(soft_format(sv, 'a', -1, kSoftFmtHexPrefix | kSoftFmtHexRaw), buf, "%La");
        std::snprintf(buf, sizeof buf, "%.*LA", p % 17, v); chk(soft_format(sv, 'a', p % 17, kSoftFmtHexPrefix | kSoftFmtHexRaw | kSoftFmtUpper), buf, "%LA");
        if (std::fabs(v) < 1e30L || !std::isfinite(v)) {
            std::snprintf(buf, sizeof buf, "%.*Lf", p, v); chk(soft_format(sv, 'f', p, 0), buf, "%Lf");
        }
        auto tc = [&](std::to_chars_result r, const std::string& mine, const char* what) {
            if (r.ec != std::errc()) return;
            *r.ptr = 0; chk(mine, buf, what);
        };
        tc(std::to_chars(buf, buf + sizeof buf, v), soft_format(sv, 's', -1, 0), "to_chars");
        tc(std::to_chars(buf, buf + sizeof buf, v, std::chars_format::scientific), soft_format(sv, 'e', -1, 0), "to_chars sci");
        tc(std::to_chars(buf, buf + sizeof buf, v, std::chars_format::fixed), soft_format(sv, 'f', -1, 0), "to_chars fixed");
        tc(std::to_chars(buf, buf + sizeof buf, v, std::chars_format::general), soft_format(sv, 'g', -1, 0), "to_chars general");
        tc(std::to_chars(buf, buf + sizeof buf, v, std::chars_format::hex), soft_format(sv, 'a', -1, 0), "to_chars hex");
        tc(std::to_chars(buf, buf + sizeof buf, v, std::chars_format::hex, p % 17), soft_format(sv, 'a', p % 17, kSoftFmtHexRaw), "to_chars hex p");
        tc(std::to_chars(buf, buf + sizeof buf, v, std::chars_format::general, p), soft_format(sv, 'g', p, 0), "to_chars general p");
    }
    // The same text engine in binary64 and binary32 (#2300 T5 review round
    // 2, B5 — std/'s float / double text uses it too): printf of a double
    // (%e %#+g %g %a %A %f) and libstdc++'s to_chars of a double and of a
    // float (whose shortest forms are binary32's), random bit patterns of
    // every class plus short decimals.
    {
        const FloatFormat D = FloatFormat::IEEEDouble, F32 = FloatFormat::IEEESingle;
        const SoftParams PD = soft_params(D), PF = soft_params(F32);
        for (long it = 0; it < cases / 30; ++it) {
            uint64_t db = rng();
            if (rng() % 8 == 0) db = (db & 0x800fffffffffffffull) | (rng() % 4 == 0 ? 0 : 0x7ff0000000000000ull);
            double d; std::memcpy(&d, &db, 8);
            if (rng() % 4 == 0) d = (double)(int64_t)(rng() % 2000000) / (double)(1 + (rng() % 1000));
            std::memcpy(&db, &d, 8);
            const SoftFloat sd = soft_from_ieee_bits(D, PD, db);
            char buf[2000];
            const int p = (int)(rng() % 25);
            auto chk = [&](const std::string& mine, const char* host, const char* what) {
                if (mine != host) {
                    if (bad < 24) std::printf("fmt f64 %s %a: soft [%.80s] host [%.80s]\n", what, d, mine.c_str(), host);
                    ++bad;
                }
            };
            std::snprintf(buf, sizeof buf, "%.*e", p, d); chk(soft_format(sd, 'e', p, 0), buf, "%e");
            std::snprintf(buf, sizeof buf, "%#+.*g", p, d); chk(soft_format(sd, 'g', p, kSoftFmtAlt | kSoftFmtPlus), buf, "%#+g");
            std::snprintf(buf, sizeof buf, "%.*g", p, d); chk(soft_format(sd, 'g', p, 0), buf, "%g");
            std::snprintf(buf, sizeof buf, "%a", d); chk(soft_format(sd, 'a', -1, kSoftFmtHexPrefix | kSoftFmtHexRaw), buf, "%a");
            std::snprintf(buf, sizeof buf, "%.*A", p % 15, d); chk(soft_format(sd, 'a', p % 15, kSoftFmtHexPrefix | kSoftFmtHexRaw | kSoftFmtUpper), buf, "%A");
            if (std::fabs(d) < 1e30 || !std::isfinite(d)) {
                std::snprintf(buf, sizeof buf, "%.*f", p, d); chk(soft_format(sd, 'f', p, 0), buf, "%f");
            }
            auto tc = [&](std::to_chars_result r, const std::string& mine, const char* what) {
                if (r.ec != std::errc()) return;
                *r.ptr = 0; chk(mine, buf, what);
            };
            tc(std::to_chars(buf, buf + sizeof buf, d), soft_format(sd, 's', -1, 0), "to_chars");
            tc(std::to_chars(buf, buf + sizeof buf, d, std::chars_format::scientific), soft_format(sd, 'e', -1, 0), "to_chars sci");
            tc(std::to_chars(buf, buf + sizeof buf, d, std::chars_format::fixed), soft_format(sd, 'f', -1, 0), "to_chars fixed");
            tc(std::to_chars(buf, buf + sizeof buf, d, std::chars_format::general), soft_format(sd, 'g', -1, 0), "to_chars general");
            tc(std::to_chars(buf, buf + sizeof buf, d, std::chars_format::hex), soft_format(sd, 'a', -1, 0), "to_chars hex");
            tc(std::to_chars(buf, buf + sizeof buf, d, std::chars_format::hex, p % 15), soft_format(sd, 'a', p % 15, kSoftFmtHexRaw), "to_chars hex p");
            tc(std::to_chars(buf, buf + sizeof buf, d, std::chars_format::general, p), soft_format(sd, 'g', p, 0), "to_chars general p");
            // binary32
            uint32_t fb = (uint32_t)rng();
            if (rng() % 8 == 0) fb = (fb & 0x807fffffu) | (rng() % 4 == 0 ? 0 : 0x7f800000u);
            float f; std::memcpy(&f, &fb, 4);
            if (rng() % 4 == 0) f = (float)(int64_t)(rng() % 20000) / (float)(1 + (rng() % 100));
            std::memcpy(&fb, &f, 4);
            const SoftFloat sf = soft_from_ieee_bits(F32, PF, fb);
            auto tcf = [&](std::to_chars_result r, const std::string& mine, const char* what) {
                if (r.ec != std::errc()) return;
                *r.ptr = 0;
                if (mine != buf) {
                    if (bad < 24) std::printf("fmt f32 %s %a: soft [%.80s] host [%.80s]\n", what, (double)f, mine.c_str(), buf);
                    ++bad;
                }
            };
            tcf(std::to_chars(buf, buf + sizeof buf, f), soft_format(sf, 's', -1, 0), "to_chars");
            tcf(std::to_chars(buf, buf + sizeof buf, f, std::chars_format::scientific), soft_format(sf, 'e', -1, 0), "to_chars sci");
            tcf(std::to_chars(buf, buf + sizeof buf, f, std::chars_format::fixed), soft_format(sf, 'f', -1, 0), "to_chars fixed");
            tcf(std::to_chars(buf, buf + sizeof buf, f, std::chars_format::general), soft_format(sf, 'g', -1, 0), "to_chars general");
            tcf(std::to_chars(buf, buf + sizeof buf, f, std::chars_format::hex), soft_format(sf, 'a', -1, 0), "to_chars hex");
            tcf(std::to_chars(buf, buf + sizeof buf, f, std::chars_format::hex, p % 7), soft_format(sf, 'a', p % 7, kSoftFmtHexRaw), "to_chars hex p");
            tcf(std::to_chars(buf, buf + sizeof buf, f, std::chars_format::general, p), soft_format(sf, 'g', p, 0), "to_chars general p");
        }
    }
    // binary16 / bfloat16 NaN rules: on x86 their operations are SSE
    // `float` operations (the first NaN operand, quieted, its sign never
    // flipped by a subtraction), converted back. Checked where an operand
    // is a NaN; the finite results are not compared (the host computes
    // them in float, i.e. with a double rounding the format need not
    // have).
#if defined(__FLT16_MANT_DIG__)
    for (long it = 0; it < cases / 10; ++it) {
        for (int k = 0; k < 2; ++k) {
            const FloatFormat F = k ? FloatFormat::BFloat16 : FloatFormat::IEEEHalf;
            const SoftParams P = soft_params(F);
            uint16_t ab = (uint16_t)rng(), bb = (uint16_t)rng();
            if (rng() & 1) ab |= k ? 0x7f80 : 0x7c00;                    // NaN / inf exponent
            if (rng() & 1) bb |= k ? 0x7f80 : 0x7c00;
            auto to_f = [&](uint16_t h) -> float {
                if (k) { uint32_t u = (uint32_t)h << 16; float f; std::memcpy(&f, &u, 4); return f; }
                _Float16 x; std::memcpy(&x, &h, 2); return (float)x;
            };
            auto from_f = [&](float f) -> uint16_t {
                if (k) { __bf16 x = (__bf16)f; uint16_t h; std::memcpy(&h, &x, 2); return h; }
                _Float16 x = (_Float16)f; uint16_t h; std::memcpy(&h, &x, 2); return h;
            };
            const float fa = to_f(ab), fb = to_f(bb);
            if (!(fa != fa) && !(fb != fb)) continue;
            const SoftFloat sa = soft_from_ieee_bits(F, P, ab), sb = soft_from_ieee_bits(F, P, bb);
            const uint16_t hs = (uint16_t)soft_ieee_bits(soft_add(F, host_nan(F), sa, sb, true), P);
            // (Only the non-commutative operations: for `*` / `+` the
            // compiler may swap the SSE instruction's operands, and with
            // two NaNs the "first operand" is then the other one.)
            const uint16_t hd = (uint16_t)soft_ieee_bits(soft_div(F, host_nan(F), sa, sb), P);
            if (hs != from_f(fa - fb)) { if (bad < 5) std::printf("half/bf sub %04x %04x\n", ab, bb); ++bad; }
            if (hd != from_f(fa / fb)) { if (bad < 5) std::printf("half/bf div %04x %04x\n", ab, bb); ++bad; }
        }
    }
#endif
    // parse vs strtold
    const char* lits[] = {"0.1", "1e4932", "1.18973149535723176502e+4932", "1.18973149535723176509e+4932",
        "3.64519953188247460253e-4951", "1.8e-4951", "1.9e-4951", "3.6e-4951", "0x1p-16445", "0x1.ffffffffffffffffp16383",
        "123456789012345678901234567890", "0.30000000000000000001", "1.00000000000000000005421010862427522170037264",
        "1.0000000000000000000542101086242752217003726400434970855712890625", "2.5", "1e-400", "4.9406564584124654e-324",
        "0x1.8p3", "123.456e-7", "9999999999999999999999999e-30",
        "nan(5)", "-nan(5)", "nan(0x10)", "nan(010)", "nan(abc)", "nan()", "nan(18446744073709551615)",
        "nan(4611686018427387905)", "nan(_1)", "NAN(7)", "nan", "nan(12abc)", "inf", "-Infinity"};
    // Not a spelling in full: refused (the caller passes the subject
    // sequence strtod consumed, so these never reach it from strtold).
    for (const char* t : {"nanXYZ", "nan(", "nan(1", "nan(-3)", "infx", "1e", "0x", "."}) {
        SoftFloat r;
        if (soft_parse(t, X, r)) { std::printf("parse accepted %s\n", t); ++bad; }
    }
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
