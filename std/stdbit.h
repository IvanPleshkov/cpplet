#pragma once

// C23 <stdbit.h>: bit-manipulation utilities. C++ has equivalents in
// <bit>, but the C names are different (stdc_leading_zeros etc).

#include "cstddef"

#define __STDC_VERSION_STDBIT_H__ 202311L
#define __STDC_ENDIAN_LITTLE__ 1234
#define __STDC_ENDIAN_BIG__    4321
// The target's byte order (#2300 design §3.2).
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define __STDC_ENDIAN_NATIVE__ __STDC_ENDIAN_LITTLE__
#elif __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define __STDC_ENDIAN_NATIVE__ __STDC_ENDIAN_BIG__
#endif

// Width helpers — each call site uses the per-type width directly,
// avoiding `numeric_limits<T>::digits` which trips picker chains. The
// widths are the target's (#2300); the `_ul` bodies below still split a
// value in 32-bit halves, i.e. assume an LP64 `unsigned long` — correct
// on x86_64, to be made width-generic before i386 executes (T7).
#define __STDBIT_W_UC  __CHAR_BIT__
#define __STDBIT_W_US  __SHRT_WIDTH__
#define __STDBIT_W_UI  __INT_WIDTH__
#define __STDBIT_W_UL  __LONG_WIDTH__
#define __STDBIT_W_ULL __LONG_LONG_WIDTH__

// --- leading_zeros: count of high-order zero bits. All-zero input
// returns the type width. O(log W) binary-search reduces tree-interp
// runtime vs. per-bit loops.

inline unsigned int stdc_leading_zeros_uc(unsigned char v) {
    if (v == 0) return __STDBIT_W_UC;
    unsigned int n = 0;
    if (!(v & 0xF0)) { n += 4; v <<= 4; }
    if (!(v & 0xC0)) { n += 2; v <<= 2; }
    if (!(v & 0x80)) { n += 1; }
    return n;
}
inline unsigned int stdc_leading_zeros_us(unsigned short v) {
    if (v == 0) return __STDBIT_W_US;
    unsigned int n = 0;
    if (!(v & 0xFF00)) { n += 8; v <<= 8; }
    if (!(v & 0xF000)) { n += 4; v <<= 4; }
    if (!(v & 0xC000)) { n += 2; v <<= 2; }
    if (!(v & 0x8000)) { n += 1; }
    return n;
}
inline unsigned int stdc_leading_zeros_ui(unsigned int v) {
    if (v == 0) return __STDBIT_W_UI;
    unsigned int n = 0;
    if (!(v & 0xFFFF0000u)) { n += 16; v <<= 16; }
    if (!(v & 0xFF000000u)) { n += 8;  v <<= 8; }
    if (!(v & 0xF0000000u)) { n += 4;  v <<= 4; }
    if (!(v & 0xC0000000u)) { n += 2;  v <<= 2; }
    if (!(v & 0x80000000u)) { n += 1; }
    return n;
}
inline unsigned int stdc_leading_zeros_ul(unsigned long v) {
    if (v == 0) return __STDBIT_W_UL;
    unsigned int n = 0;
    if (!(v & 0xFFFFFFFF00000000ul)) { n += 32; v <<= 32; }
    if (!(v & 0xFFFF000000000000ul)) { n += 16; v <<= 16; }
    if (!(v & 0xFF00000000000000ul)) { n += 8;  v <<= 8; }
    if (!(v & 0xF000000000000000ul)) { n += 4;  v <<= 4; }
    if (!(v & 0xC000000000000000ul)) { n += 2;  v <<= 2; }
    if (!(v & 0x8000000000000000ul)) { n += 1; }
    return n;
}
inline unsigned int stdc_leading_zeros_ull(unsigned long long v) {
    if (v == 0) return __STDBIT_W_ULL;
    unsigned int n = 0;
    if (!(v & 0xFFFFFFFF00000000ull)) { n += 32; v <<= 32; }
    if (!(v & 0xFFFF000000000000ull)) { n += 16; v <<= 16; }
    if (!(v & 0xFF00000000000000ull)) { n += 8;  v <<= 8; }
    if (!(v & 0xF000000000000000ull)) { n += 4;  v <<= 4; }
    if (!(v & 0xC000000000000000ull)) { n += 2;  v <<= 2; }
    if (!(v & 0x8000000000000000ull)) { n += 1; }
    return n;
}
#define stdc_leading_zeros(x) stdc_leading_zeros_ui(x)

// --- leading_ones: high-order one bits. `~v` in cpplet leaks
// high-bit garbage past the type's width for all-ones inputs, so
// mask back down to the declared width.

inline unsigned int stdc_leading_ones_uc(unsigned char v)        { return stdc_leading_zeros_uc((unsigned char)(~(unsigned int)v & 0xFFu)); }
inline unsigned int stdc_leading_ones_us(unsigned short v)       { return stdc_leading_zeros_us((unsigned short)(~(unsigned int)v & 0xFFFFu)); }
inline unsigned int stdc_leading_ones_ui(unsigned int v)         { return stdc_leading_zeros_ui((~v) & 0xFFFFFFFFu); }
inline unsigned int stdc_leading_ones_ul(unsigned long v)        { return stdc_leading_zeros_ul((~v) & 0xFFFFFFFFFFFFFFFFul); }
inline unsigned int stdc_leading_ones_ull(unsigned long long v)  { return stdc_leading_zeros_ull((~v) & 0xFFFFFFFFFFFFFFFFull); }
#define stdc_leading_ones(x) stdc_leading_ones_ui(x)

// --- trailing_zeros: low-order zero bits. O(log W) binary search.

inline unsigned int stdc_trailing_zeros_uc(unsigned char v) {
    if (v == 0) return __STDBIT_W_UC;
    unsigned int n = 0;
    if (!(v & 0x0F)) { n += 4; v >>= 4; }
    if (!(v & 0x03)) { n += 2; v >>= 2; }
    if (!(v & 0x01)) { n += 1; }
    return n;
}
inline unsigned int stdc_trailing_zeros_us(unsigned short v) {
    if (v == 0) return __STDBIT_W_US;
    unsigned int n = 0;
    if (!(v & 0x00FF)) { n += 8; v >>= 8; }
    if (!(v & 0x000F)) { n += 4; v >>= 4; }
    if (!(v & 0x0003)) { n += 2; v >>= 2; }
    if (!(v & 0x0001)) { n += 1; }
    return n;
}
inline unsigned int stdc_trailing_zeros_ui(unsigned int v) {
    if (v == 0) return __STDBIT_W_UI;
    unsigned int n = 0;
    if (!(v & 0x0000FFFFu)) { n += 16; v >>= 16; }
    if (!(v & 0x000000FFu)) { n += 8;  v >>= 8; }
    if (!(v & 0x0000000Fu)) { n += 4;  v >>= 4; }
    if (!(v & 0x00000003u)) { n += 2;  v >>= 2; }
    if (!(v & 0x00000001u)) { n += 1; }
    return n;
}
inline unsigned int stdc_trailing_zeros_ul(unsigned long v) {
    if (v == 0) return __STDBIT_W_UL;
    unsigned int n = 0;
    if (!(v & 0x00000000FFFFFFFFul)) { n += 32; v >>= 32; }
    if (!(v & 0x000000000000FFFFul)) { n += 16; v >>= 16; }
    if (!(v & 0x00000000000000FFul)) { n += 8;  v >>= 8; }
    if (!(v & 0x000000000000000Ful)) { n += 4;  v >>= 4; }
    if (!(v & 0x0000000000000003ul)) { n += 2;  v >>= 2; }
    if (!(v & 0x0000000000000001ul)) { n += 1; }
    return n;
}
inline unsigned int stdc_trailing_zeros_ull(unsigned long long v) {
    if (v == 0) return __STDBIT_W_ULL;
    unsigned int n = 0;
    if (!(v & 0x00000000FFFFFFFFull)) { n += 32; v >>= 32; }
    if (!(v & 0x000000000000FFFFull)) { n += 16; v >>= 16; }
    if (!(v & 0x00000000000000FFull)) { n += 8;  v >>= 8; }
    if (!(v & 0x000000000000000Full)) { n += 4;  v >>= 4; }
    if (!(v & 0x0000000000000003ull)) { n += 2;  v >>= 2; }
    if (!(v & 0x0000000000000001ull)) { n += 1; }
    return n;
}
#define stdc_trailing_zeros(x) stdc_trailing_zeros_ui(x)

// --- trailing_ones. Same `~v` masking workaround as leading_ones.

inline unsigned int stdc_trailing_ones_uc(unsigned char v)       { return stdc_trailing_zeros_uc((unsigned char)(~(unsigned int)v & 0xFFu)); }
inline unsigned int stdc_trailing_ones_us(unsigned short v)      { return stdc_trailing_zeros_us((unsigned short)(~(unsigned int)v & 0xFFFFu)); }
inline unsigned int stdc_trailing_ones_ui(unsigned int v)        { return stdc_trailing_zeros_ui((~v) & 0xFFFFFFFFu); }
inline unsigned int stdc_trailing_ones_ul(unsigned long v)       { return stdc_trailing_zeros_ul((~v) & 0xFFFFFFFFFFFFFFFFul); }
inline unsigned int stdc_trailing_ones_ull(unsigned long long v) { return stdc_trailing_zeros_ull((~v) & 0xFFFFFFFFFFFFFFFFull); }
#define stdc_trailing_ones(x) stdc_trailing_ones_ui(x)

// --- count_ones: total popcount. SWAR / "Hamming weight" trick is
// O(log W) constant-time without loops.

inline unsigned int stdc_count_ones_uc(unsigned char v) {
    v = (v & 0x55) + ((v >> 1) & 0x55);
    v = (v & 0x33) + ((v >> 2) & 0x33);
    v = (v & 0x0F) + ((v >> 4) & 0x0F);
    return v;
}
inline unsigned int stdc_count_ones_us(unsigned short v) {
    v = (v & 0x5555) + ((v >> 1) & 0x5555);
    v = (v & 0x3333) + ((v >> 2) & 0x3333);
    v = (v & 0x0F0F) + ((v >> 4) & 0x0F0F);
    v = (v & 0x00FF) + ((v >> 8) & 0x00FF);
    return v;
}
inline unsigned int stdc_count_ones_ui(unsigned int v) {
    v = (v & 0x55555555u) + ((v >> 1) & 0x55555555u);
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    v = (v & 0x0F0F0F0Fu) + ((v >> 4) & 0x0F0F0F0Fu);
    v = (v & 0x00FF00FFu) + ((v >> 8) & 0x00FF00FFu);
    v = (v & 0x0000FFFFu) + ((v >> 16) & 0x0000FFFFu);
    return v;
}
inline unsigned int stdc_count_ones_ul(unsigned long v) {
    v = (v & 0x5555555555555555ul) + ((v >> 1) & 0x5555555555555555ul);
    v = (v & 0x3333333333333333ul) + ((v >> 2) & 0x3333333333333333ul);
    v = (v & 0x0F0F0F0F0F0F0F0Ful) + ((v >> 4) & 0x0F0F0F0F0F0F0F0Ful);
    v = (v & 0x00FF00FF00FF00FFul) + ((v >> 8) & 0x00FF00FF00FF00FFul);
    v = (v & 0x0000FFFF0000FFFFul) + ((v >> 16) & 0x0000FFFF0000FFFFul);
    v = (v & 0x00000000FFFFFFFFul) + ((v >> 32) & 0x00000000FFFFFFFFul);
    return (unsigned int)v;
}
inline unsigned int stdc_count_ones_ull(unsigned long long v) {
    v = (v & 0x5555555555555555ull) + ((v >> 1) & 0x5555555555555555ull);
    v = (v & 0x3333333333333333ull) + ((v >> 2) & 0x3333333333333333ull);
    v = (v & 0x0F0F0F0F0F0F0F0Full) + ((v >> 4) & 0x0F0F0F0F0F0F0F0Full);
    v = (v & 0x00FF00FF00FF00FFull) + ((v >> 8) & 0x00FF00FF00FF00FFull);
    v = (v & 0x0000FFFF0000FFFFull) + ((v >> 16) & 0x0000FFFF0000FFFFull);
    v = (v & 0x00000000FFFFFFFFull) + ((v >> 32) & 0x00000000FFFFFFFFull);
    return (unsigned int)v;
}
#define stdc_count_ones(x) stdc_count_ones_ui(x)

// --- count_zeros: width − count_ones.

inline unsigned int stdc_count_zeros_uc(unsigned char v)         { return __STDBIT_W_UC  - stdc_count_ones_uc(v); }
inline unsigned int stdc_count_zeros_us(unsigned short v)        { return __STDBIT_W_US  - stdc_count_ones_us(v); }
inline unsigned int stdc_count_zeros_ui(unsigned int v)          { return __STDBIT_W_UI  - stdc_count_ones_ui(v); }
inline unsigned int stdc_count_zeros_ul(unsigned long v)         { return __STDBIT_W_UL  - stdc_count_ones_ul(v); }
inline unsigned int stdc_count_zeros_ull(unsigned long long v)   { return __STDBIT_W_ULL - stdc_count_ones_ull(v); }
#define stdc_count_zeros(x) stdc_count_zeros_ui(x)

// --- first_leading_zero / first_leading_one: 1-based index from MSB
// of the first matching bit, or 0 if none.

inline unsigned int stdc_first_leading_zero_uc(unsigned char v)        { unsigned int lz = stdc_leading_zeros_uc((unsigned char)(~(unsigned int)v & 0xFFu)); return lz == __STDBIT_W_UC ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_us(unsigned short v)       { unsigned int lz = stdc_leading_zeros_us((unsigned short)(~(unsigned int)v & 0xFFFFu)); return lz == __STDBIT_W_US ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_ui(unsigned int v)         { unsigned int lz = stdc_leading_zeros_ui((~v) & 0xFFFFFFFFu); return lz == __STDBIT_W_UI ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_ul(unsigned long v)        { unsigned int lz = stdc_leading_zeros_ul((~v) & 0xFFFFFFFFFFFFFFFFul); return lz == __STDBIT_W_UL ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_ull(unsigned long long v)  { unsigned int lz = stdc_leading_zeros_ull((~v) & 0xFFFFFFFFFFFFFFFFull); return lz == __STDBIT_W_ULL ? 0 : lz + 1; }
#define stdc_first_leading_zero(x) stdc_first_leading_zero_ui(x)

inline unsigned int stdc_first_leading_one_uc(unsigned char v)        { unsigned int lz = stdc_leading_zeros_uc(v); return lz == __STDBIT_W_UC ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_us(unsigned short v)       { unsigned int lz = stdc_leading_zeros_us(v); return lz == __STDBIT_W_US ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_ui(unsigned int v)         { unsigned int lz = stdc_leading_zeros_ui(v); return lz == __STDBIT_W_UI ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_ul(unsigned long v)        { unsigned int lz = stdc_leading_zeros_ul(v); return lz == __STDBIT_W_UL ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_ull(unsigned long long v)  { unsigned int lz = stdc_leading_zeros_ull(v); return lz == __STDBIT_W_ULL ? 0 : lz + 1; }
#define stdc_first_leading_one(x) stdc_first_leading_one_ui(x)

// --- first_trailing_zero / first_trailing_one: 1-based index from LSB.

inline unsigned int stdc_first_trailing_zero_uc(unsigned char v)        { unsigned int tz = stdc_trailing_zeros_uc((unsigned char)(~(unsigned int)v & 0xFFu)); return tz == __STDBIT_W_UC ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_us(unsigned short v)       { unsigned int tz = stdc_trailing_zeros_us((unsigned short)(~(unsigned int)v & 0xFFFFu)); return tz == __STDBIT_W_US ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_ui(unsigned int v)         { unsigned int tz = stdc_trailing_zeros_ui((~v) & 0xFFFFFFFFu); return tz == __STDBIT_W_UI ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_ul(unsigned long v)        { unsigned int tz = stdc_trailing_zeros_ul((~v) & 0xFFFFFFFFFFFFFFFFul); return tz == __STDBIT_W_UL ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_ull(unsigned long long v)  { unsigned int tz = stdc_trailing_zeros_ull((~v) & 0xFFFFFFFFFFFFFFFFull); return tz == __STDBIT_W_ULL ? 0 : tz + 1; }
#define stdc_first_trailing_zero(x) stdc_first_trailing_zero_ui(x)

inline unsigned int stdc_first_trailing_one_uc(unsigned char v)        { unsigned int tz = stdc_trailing_zeros_uc(v); return tz == __STDBIT_W_UC ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_one_us(unsigned short v)       { unsigned int tz = stdc_trailing_zeros_us(v); return tz == __STDBIT_W_US ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_one_ui(unsigned int v)         { unsigned int tz = stdc_trailing_zeros_ui(v); return tz == __STDBIT_W_UI ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_one_ul(unsigned long v)        { unsigned int tz = stdc_trailing_zeros_ul(v); return tz == __STDBIT_W_UL ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_one_ull(unsigned long long v)  { unsigned int tz = stdc_trailing_zeros_ull(v); return tz == __STDBIT_W_ULL ? 0 : tz + 1; }
#define stdc_first_trailing_one(x) stdc_first_trailing_one_ui(x)

// --- has_single_bit: is v a power of two? (Excludes zero.)

inline bool stdc_has_single_bit_uc(unsigned char v)        { return v && !(v & (v - 1)); }
inline bool stdc_has_single_bit_us(unsigned short v)       { return v && !(v & (v - 1)); }
inline bool stdc_has_single_bit_ui(unsigned int v)         { return v && !(v & (v - 1)); }
inline bool stdc_has_single_bit_ul(unsigned long v)        { return v && !(v & (v - 1)); }
inline bool stdc_has_single_bit_ull(unsigned long long v)  { return v && !(v & (v - 1)); }
#define stdc_has_single_bit(x) stdc_has_single_bit_ui(x)

// --- bit_width: position of the highest set bit (1-based); 0 for 0.

inline unsigned int stdc_bit_width_uc(unsigned char v)        { return __STDBIT_W_UC  - stdc_leading_zeros_uc(v); }
inline unsigned int stdc_bit_width_us(unsigned short v)       { return __STDBIT_W_US  - stdc_leading_zeros_us(v); }
inline unsigned int stdc_bit_width_ui(unsigned int v)         { return __STDBIT_W_UI  - stdc_leading_zeros_ui(v); }
inline unsigned int stdc_bit_width_ul(unsigned long v)        { return __STDBIT_W_UL  - stdc_leading_zeros_ul(v); }
inline unsigned int stdc_bit_width_ull(unsigned long long v)  { return __STDBIT_W_ULL - stdc_leading_zeros_ull(v); }
#define stdc_bit_width(x) stdc_bit_width_ui(x)

// --- bit_floor: largest power-of-two ≤ v; 0 for 0.

inline unsigned char stdc_bit_floor_uc(unsigned char v) {
    if (v == 0) return 0;
    return (unsigned char)1 << (stdc_bit_width_uc(v) - 1);
}
inline unsigned short stdc_bit_floor_us(unsigned short v) {
    if (v == 0) return 0;
    return (unsigned short)1 << (stdc_bit_width_us(v) - 1);
}
inline unsigned int stdc_bit_floor_ui(unsigned int v) {
    if (v == 0) return 0;
    return 1u << (stdc_bit_width_ui(v) - 1);
}
inline unsigned long stdc_bit_floor_ul(unsigned long v) {
    if (v == 0) return 0;
    return 1ul << (stdc_bit_width_ul(v) - 1);
}
inline unsigned long long stdc_bit_floor_ull(unsigned long long v) {
    if (v == 0) return 0;
    return 1ull << (stdc_bit_width_ull(v) - 1);
}
#define stdc_bit_floor(x) stdc_bit_floor_ui(x)

// --- bit_ceil: smallest power-of-two ≥ v; 1 for 0.

inline unsigned char stdc_bit_ceil_uc(unsigned char v) {
    if (v <= 1) return 1;
    return (unsigned char)1 << stdc_bit_width_uc((unsigned char)(v - 1));
}
inline unsigned short stdc_bit_ceil_us(unsigned short v) {
    if (v <= 1) return 1;
    return (unsigned short)1 << stdc_bit_width_us((unsigned short)(v - 1));
}
inline unsigned int stdc_bit_ceil_ui(unsigned int v) {
    if (v <= 1) return 1;
    return 1u << stdc_bit_width_ui(v - 1);
}
inline unsigned long stdc_bit_ceil_ul(unsigned long v) {
    if (v <= 1) return 1;
    return 1ul << stdc_bit_width_ul(v - 1);
}
inline unsigned long long stdc_bit_ceil_ull(unsigned long long v) {
    if (v <= 1) return 1;
    return 1ull << stdc_bit_width_ull(v - 1);
}
#define stdc_bit_ceil(x) stdc_bit_ceil_ui(x)
