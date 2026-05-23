#pragma once

// C23 <stdbit.h>: bit-manipulation utilities. C++ has equivalents in
// <bit>, but the C names are different (stdc_leading_zeros etc).

#include "cstddef"

#define __STDC_VERSION_STDBIT_H__ 202311L
#define __STDC_ENDIAN_LITTLE__ 1234
#define __STDC_ENDIAN_BIG__    4321
#define __STDC_ENDIAN_NATIVE__ __STDC_ENDIAN_LITTLE__

// Width helpers — each call site uses the per-type width directly,
// avoiding `numeric_limits<T>::digits` which trips picker chains.
#define __STDBIT_W_UC  8
#define __STDBIT_W_US  16
#define __STDBIT_W_UI  32
#define __STDBIT_W_UL  64
#define __STDBIT_W_ULL 64

// --- leading_zeros: count of high-order zero bits. All-zero input
// returns the type width.

inline unsigned int stdc_leading_zeros_uc(unsigned char v) {
    unsigned int n = 0;
    for (int i = __STDBIT_W_UC - 1; i >= 0; --i) {
        if (v & ((unsigned char)1 << i)) break;
        ++n;
    }
    return n;
}
inline unsigned int stdc_leading_zeros_us(unsigned short v) {
    unsigned int n = 0;
    for (int i = __STDBIT_W_US - 1; i >= 0; --i) {
        if (v & ((unsigned short)1 << i)) break;
        ++n;
    }
    return n;
}
inline unsigned int stdc_leading_zeros_ui(unsigned int v) {
    unsigned int n = 0;
    for (int i = __STDBIT_W_UI - 1; i >= 0; --i) {
        if (v & ((unsigned int)1 << i)) break;
        ++n;
    }
    return n;
}
inline unsigned int stdc_leading_zeros_ul(unsigned long v) {
    unsigned int n = 0;
    for (int i = __STDBIT_W_UL - 1; i >= 0; --i) {
        if (v & ((unsigned long)1 << i)) break;
        ++n;
    }
    return n;
}
inline unsigned int stdc_leading_zeros_ull(unsigned long long v) {
    unsigned int n = 0;
    for (int i = __STDBIT_W_ULL - 1; i >= 0; --i) {
        if (v & ((unsigned long long)1 << i)) break;
        ++n;
    }
    return n;
}
#define stdc_leading_zeros(x) stdc_leading_zeros_ui(x)

// --- leading_ones: high-order one bits.

inline unsigned int stdc_leading_ones_uc(unsigned char v)        { return stdc_leading_zeros_uc((unsigned char)~v); }
inline unsigned int stdc_leading_ones_us(unsigned short v)       { return stdc_leading_zeros_us((unsigned short)~v); }
inline unsigned int stdc_leading_ones_ui(unsigned int v)         { return stdc_leading_zeros_ui(~v); }
inline unsigned int stdc_leading_ones_ul(unsigned long v)        { return stdc_leading_zeros_ul(~v); }
inline unsigned int stdc_leading_ones_ull(unsigned long long v)  { return stdc_leading_zeros_ull(~v); }
#define stdc_leading_ones(x) stdc_leading_ones_ui(x)

// --- trailing_zeros: low-order zero bits.

inline unsigned int stdc_trailing_zeros_uc(unsigned char v) {
    if (v == 0) return __STDBIT_W_UC;
    unsigned int n = 0;
    while (!(v & (unsigned char)1)) { v >>= 1; ++n; }
    return n;
}
inline unsigned int stdc_trailing_zeros_us(unsigned short v) {
    if (v == 0) return __STDBIT_W_US;
    unsigned int n = 0;
    while (!(v & (unsigned short)1)) { v >>= 1; ++n; }
    return n;
}
inline unsigned int stdc_trailing_zeros_ui(unsigned int v) {
    if (v == 0) return __STDBIT_W_UI;
    unsigned int n = 0;
    while (!(v & 1u)) { v >>= 1; ++n; }
    return n;
}
inline unsigned int stdc_trailing_zeros_ul(unsigned long v) {
    if (v == 0) return __STDBIT_W_UL;
    unsigned int n = 0;
    while (!(v & 1ul)) { v >>= 1; ++n; }
    return n;
}
inline unsigned int stdc_trailing_zeros_ull(unsigned long long v) {
    if (v == 0) return __STDBIT_W_ULL;
    unsigned int n = 0;
    while (!(v & 1ull)) { v >>= 1; ++n; }
    return n;
}
#define stdc_trailing_zeros(x) stdc_trailing_zeros_ui(x)

// --- trailing_ones.

inline unsigned int stdc_trailing_ones_uc(unsigned char v)       { return stdc_trailing_zeros_uc((unsigned char)~v); }
inline unsigned int stdc_trailing_ones_us(unsigned short v)      { return stdc_trailing_zeros_us((unsigned short)~v); }
inline unsigned int stdc_trailing_ones_ui(unsigned int v)        { return stdc_trailing_zeros_ui(~v); }
inline unsigned int stdc_trailing_ones_ul(unsigned long v)       { return stdc_trailing_zeros_ul(~v); }
inline unsigned int stdc_trailing_ones_ull(unsigned long long v) { return stdc_trailing_zeros_ull(~v); }
#define stdc_trailing_ones(x) stdc_trailing_ones_ui(x)

// --- count_ones: total popcount.

inline unsigned int stdc_count_ones_uc(unsigned char v) {
    unsigned int n = 0;
    while (v) { n += (v & (unsigned char)1); v >>= 1; }
    return n;
}
inline unsigned int stdc_count_ones_us(unsigned short v) {
    unsigned int n = 0;
    while (v) { n += (v & (unsigned short)1); v >>= 1; }
    return n;
}
inline unsigned int stdc_count_ones_ui(unsigned int v) {
    unsigned int n = 0;
    while (v) { n += (v & 1u); v >>= 1; }
    return n;
}
inline unsigned int stdc_count_ones_ul(unsigned long v) {
    unsigned int n = 0;
    while (v) { n += (unsigned int)(v & 1ul); v >>= 1; }
    return n;
}
inline unsigned int stdc_count_ones_ull(unsigned long long v) {
    unsigned int n = 0;
    while (v) { n += (unsigned int)(v & 1ull); v >>= 1; }
    return n;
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

inline unsigned int stdc_first_leading_zero_uc(unsigned char v)        { unsigned int lz = stdc_leading_zeros_uc((unsigned char)~v); return lz == __STDBIT_W_UC ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_us(unsigned short v)       { unsigned int lz = stdc_leading_zeros_us((unsigned short)~v); return lz == __STDBIT_W_US ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_ui(unsigned int v)         { unsigned int lz = stdc_leading_zeros_ui(~v); return lz == __STDBIT_W_UI ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_ul(unsigned long v)        { unsigned int lz = stdc_leading_zeros_ul(~v); return lz == __STDBIT_W_UL ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_zero_ull(unsigned long long v)  { unsigned int lz = stdc_leading_zeros_ull(~v); return lz == __STDBIT_W_ULL ? 0 : lz + 1; }
#define stdc_first_leading_zero(x) stdc_first_leading_zero_ui(x)

inline unsigned int stdc_first_leading_one_uc(unsigned char v)        { unsigned int lz = stdc_leading_zeros_uc(v); return lz == __STDBIT_W_UC ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_us(unsigned short v)       { unsigned int lz = stdc_leading_zeros_us(v); return lz == __STDBIT_W_US ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_ui(unsigned int v)         { unsigned int lz = stdc_leading_zeros_ui(v); return lz == __STDBIT_W_UI ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_ul(unsigned long v)        { unsigned int lz = stdc_leading_zeros_ul(v); return lz == __STDBIT_W_UL ? 0 : lz + 1; }
inline unsigned int stdc_first_leading_one_ull(unsigned long long v)  { unsigned int lz = stdc_leading_zeros_ull(v); return lz == __STDBIT_W_ULL ? 0 : lz + 1; }
#define stdc_first_leading_one(x) stdc_first_leading_one_ui(x)

// --- first_trailing_zero / first_trailing_one: 1-based index from LSB.

inline unsigned int stdc_first_trailing_zero_uc(unsigned char v)        { unsigned int tz = stdc_trailing_zeros_uc((unsigned char)~v); return tz == __STDBIT_W_UC ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_us(unsigned short v)       { unsigned int tz = stdc_trailing_zeros_us((unsigned short)~v); return tz == __STDBIT_W_US ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_ui(unsigned int v)         { unsigned int tz = stdc_trailing_zeros_ui(~v); return tz == __STDBIT_W_UI ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_ul(unsigned long v)        { unsigned int tz = stdc_trailing_zeros_ul(~v); return tz == __STDBIT_W_UL ? 0 : tz + 1; }
inline unsigned int stdc_first_trailing_zero_ull(unsigned long long v)  { unsigned int tz = stdc_trailing_zeros_ull(~v); return tz == __STDBIT_W_ULL ? 0 : tz + 1; }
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
