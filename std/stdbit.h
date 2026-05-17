#pragma once

// C23 <stdbit.h>: bit-manipulation utilities. C++ has equivalents in
// <bit>, but the C names are different (stdc_leading_zeros etc).
// Minimal stub.

#include "cstddef"

#define __STDC_VERSION_STDBIT_H__ 202311L
#define __STDC_ENDIAN_LITTLE__ 1234
#define __STDC_ENDIAN_BIG__    4321
#define __STDC_ENDIAN_NATIVE__ __STDC_ENDIAN_LITTLE__

// Type-generic functions are exposed as plain function declarations here;
// cppreference's snippets call them with concrete integer types.
unsigned int stdc_leading_zeros_uc (unsigned char)      { throw 0; }
unsigned int stdc_leading_zeros_us (unsigned short)     { throw 0; }
unsigned int stdc_leading_zeros_ui (unsigned int)       { throw 0; }
unsigned int stdc_leading_zeros_ul (unsigned long)      { throw 0; }
unsigned int stdc_leading_zeros_ull(unsigned long long) { throw 0; }
#define stdc_leading_zeros(x) stdc_leading_zeros_ui(x)

unsigned int stdc_leading_ones_uc (unsigned char)      { throw 0; }
unsigned int stdc_leading_ones_us (unsigned short)     { throw 0; }
unsigned int stdc_leading_ones_ui (unsigned int)       { throw 0; }
unsigned int stdc_leading_ones_ul (unsigned long)      { throw 0; }
unsigned int stdc_leading_ones_ull(unsigned long long) { throw 0; }
#define stdc_leading_ones(x) stdc_leading_ones_ui(x)

unsigned int stdc_trailing_zeros_uc (unsigned char)      { throw 0; }
unsigned int stdc_trailing_zeros_us (unsigned short)     { throw 0; }
unsigned int stdc_trailing_zeros_ui (unsigned int)       { throw 0; }
unsigned int stdc_trailing_zeros_ul (unsigned long)      { throw 0; }
unsigned int stdc_trailing_zeros_ull(unsigned long long) { throw 0; }
#define stdc_trailing_zeros(x) stdc_trailing_zeros_ui(x)

unsigned int stdc_trailing_ones_uc (unsigned char)      { throw 0; }
unsigned int stdc_trailing_ones_us (unsigned short)     { throw 0; }
unsigned int stdc_trailing_ones_ui (unsigned int)       { throw 0; }
unsigned int stdc_trailing_ones_ul (unsigned long)      { throw 0; }
unsigned int stdc_trailing_ones_ull(unsigned long long) { throw 0; }
#define stdc_trailing_ones(x) stdc_trailing_ones_ui(x)

unsigned int stdc_count_ones_uc (unsigned char)      { throw 0; }
unsigned int stdc_count_ones_us (unsigned short)     { throw 0; }
unsigned int stdc_count_ones_ui (unsigned int)       { throw 0; }
unsigned int stdc_count_ones_ul (unsigned long)      { throw 0; }
unsigned int stdc_count_ones_ull(unsigned long long) { throw 0; }
#define stdc_count_ones(x) stdc_count_ones_ui(x)

unsigned int stdc_count_zeros_uc (unsigned char)      { throw 0; }
unsigned int stdc_count_zeros_us (unsigned short)     { throw 0; }
unsigned int stdc_count_zeros_ui (unsigned int)       { throw 0; }
unsigned int stdc_count_zeros_ul (unsigned long)      { throw 0; }
unsigned int stdc_count_zeros_ull(unsigned long long) { throw 0; }
#define stdc_count_zeros(x) stdc_count_zeros_ui(x)

unsigned int stdc_first_leading_zero_uc (unsigned char)      { throw 0; }
unsigned int stdc_first_leading_zero_us (unsigned short)     { throw 0; }
unsigned int stdc_first_leading_zero_ui (unsigned int)       { throw 0; }
unsigned int stdc_first_leading_zero_ul (unsigned long)      { throw 0; }
unsigned int stdc_first_leading_zero_ull(unsigned long long) { throw 0; }
#define stdc_first_leading_zero(x) stdc_first_leading_zero_ui(x)

unsigned int stdc_first_leading_one_uc (unsigned char)      { throw 0; }
unsigned int stdc_first_leading_one_us (unsigned short)     { throw 0; }
unsigned int stdc_first_leading_one_ui (unsigned int)       { throw 0; }
unsigned int stdc_first_leading_one_ul (unsigned long)      { throw 0; }
unsigned int stdc_first_leading_one_ull(unsigned long long) { throw 0; }
#define stdc_first_leading_one(x) stdc_first_leading_one_ui(x)

unsigned int stdc_first_trailing_zero_uc (unsigned char)      { throw 0; }
unsigned int stdc_first_trailing_zero_us (unsigned short)     { throw 0; }
unsigned int stdc_first_trailing_zero_ui (unsigned int)       { throw 0; }
unsigned int stdc_first_trailing_zero_ul (unsigned long)      { throw 0; }
unsigned int stdc_first_trailing_zero_ull(unsigned long long) { throw 0; }
#define stdc_first_trailing_zero(x) stdc_first_trailing_zero_ui(x)

unsigned int stdc_first_trailing_one_uc (unsigned char)      { throw 0; }
unsigned int stdc_first_trailing_one_us (unsigned short)     { throw 0; }
unsigned int stdc_first_trailing_one_ui (unsigned int)       { throw 0; }
unsigned int stdc_first_trailing_one_ul (unsigned long)      { throw 0; }
unsigned int stdc_first_trailing_one_ull(unsigned long long) { throw 0; }
#define stdc_first_trailing_one(x) stdc_first_trailing_one_ui(x)

bool stdc_has_single_bit_uc (unsigned char)      { throw 0; }
bool stdc_has_single_bit_us (unsigned short)     { throw 0; }
bool stdc_has_single_bit_ui (unsigned int)       { throw 0; }
bool stdc_has_single_bit_ul (unsigned long)      { throw 0; }
bool stdc_has_single_bit_ull(unsigned long long) { throw 0; }
#define stdc_has_single_bit(x) stdc_has_single_bit_ui(x)

unsigned int stdc_bit_width_uc (unsigned char)      { throw 0; }
unsigned int stdc_bit_width_us (unsigned short)     { throw 0; }
unsigned int stdc_bit_width_ui (unsigned int)       { throw 0; }
unsigned int stdc_bit_width_ul (unsigned long)      { throw 0; }
unsigned int stdc_bit_width_ull(unsigned long long) { throw 0; }
#define stdc_bit_width(x) stdc_bit_width_ui(x)

unsigned char      stdc_bit_floor_uc (unsigned char)      { throw 0; }
unsigned short     stdc_bit_floor_us (unsigned short)     { throw 0; }
unsigned int       stdc_bit_floor_ui (unsigned int)       { throw 0; }
unsigned long      stdc_bit_floor_ul (unsigned long)      { throw 0; }
unsigned long long stdc_bit_floor_ull(unsigned long long) { throw 0; }
#define stdc_bit_floor(x) stdc_bit_floor_ui(x)

unsigned char      stdc_bit_ceil_uc (unsigned char)      { throw 0; }
unsigned short     stdc_bit_ceil_us (unsigned short)     { throw 0; }
unsigned int       stdc_bit_ceil_ui (unsigned int)       { throw 0; }
unsigned long      stdc_bit_ceil_ul (unsigned long)      { throw 0; }
unsigned long long stdc_bit_ceil_ull(unsigned long long) { throw 0; }
#define stdc_bit_ceil(x) stdc_bit_ceil_ui(x)
