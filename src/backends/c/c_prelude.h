#pragma once

// The start of every generated file: the machine types and the operations C
// has no safe spelling for. The functions declared `extern` are in src/rt/.
inline constexpr const char* kCPrelude = R"C(#include <stdint.h>
#include <string.h>

typedef unsigned char* cpl_ptr;
typedef __SIZE_TYPE__ cpl_size;
/* f80, f128, f16 and bf16: the encoding, computed on by the runtime. */
typedef struct { uint64_t lo, hi; } cpl_soft;
_Static_assert(sizeof(cpl_ptr) == CPL_POINTER_SIZE, "compiled for another target");

#define CPL_UNLIKELY(x) __builtin_expect(!!(x), 0)

extern int cpl_start(int argc, char** argv, const char* triple, void (*init)(void),
                     int (*entry)(int, char**), const cpl_ptr* terminate_handler);
/* The exception a call left pending; null: none. */
extern _Thread_local cpl_ptr cpl_exc;
extern _Noreturn void cpl_trap(const char* text);
extern _Noreturn void cpl_trap_range(double value, const char* type);
extern uint32_t cpl_nan_f32(uint32_t a, uint32_t b, uint32_t r);
extern uint64_t cpl_nan_f64(uint64_t a, uint64_t b, uint64_t r);
extern cpl_soft cpl_soft_arith(int op, int format, cpl_soft a, cpl_soft b);
extern int cpl_soft_compare(int format, cpl_soft a, cpl_soft b);
extern cpl_soft cpl_soft_convert(int from, int to, cpl_soft a);
extern cpl_soft cpl_soft_from_int(int to, cpl_soft bits, int is_signed);
extern cpl_soft cpl_soft_to_int(int from, cpl_soft a, int bits, int is_signed);

#define CPL_SCALAR(name, type) \
    static inline type cpl_load_##name(const unsigned char* p) { type v; memcpy(&v, p, sizeof v); return v; } \
    static inline void cpl_store_##name(cpl_ptr p, type v) { memcpy(p, &v, sizeof v); }
CPL_SCALAR(i8, uint8_t)
CPL_SCALAR(i16, uint16_t)
CPL_SCALAR(i32, uint32_t)
CPL_SCALAR(i64, uint64_t)
CPL_SCALAR(f32, float)
CPL_SCALAR(f64, double)
CPL_SCALAR(ptr, cpl_ptr)
#define CPL_SOFT(name, size) \
    static inline cpl_soft cpl_load_##name(const unsigned char* p) { cpl_soft v = {0, 0}; memcpy(&v, p, size); return v; } \
    static inline void cpl_store_##name(cpl_ptr p, cpl_soft v) { memcpy(p, &v, size); }
CPL_SOFT(f16, 2)
CPL_SOFT(bf16, 2)
CPL_SOFT(f80, 10)
CPL_SOFT(f128, 16)

/* Division: the caller excluded zero; MIN / -1 wraps. */
#define CPL_SIGNED(bits, U, S) \
    static inline U cpl_sdiv_##bits(U a, U b) { return b == (U)-1 ? (U)(0u - a) : (U)((S)a / (S)b); } \
    static inline U cpl_srem_##bits(U a, U b) { return b == (U)-1 ? (U)0 : (U)((S)a % (S)b); }
CPL_SIGNED(i8, uint8_t, int8_t)
CPL_SIGNED(i16, uint16_t, int16_t)
CPL_SIGNED(i32, uint32_t, int32_t)
CPL_SIGNED(i64, uint64_t, int64_t)

static inline float cpl_bits_f32(uint32_t u) { float v; memcpy(&v, &u, sizeof v); return v; }
static inline double cpl_bits_f64(uint64_t u) { double v; memcpy(&v, &u, sizeof v); return v; }
static inline uint32_t cpl_f32_bits(float v) { uint32_t u; memcpy(&u, &v, sizeof u); return u; }
static inline uint64_t cpl_f64_bits(double v) { uint64_t u; memcpy(&u, &v, sizeof u); return u; }

/* Which NaN an operation yields is a fact of the target, not of the C
   compiler (it may fold or commute). */
#define CPL_FLOAT_OP(name, T, op, f) \
    static inline T cpl_##name##_##f(T a, T b) { \
        T r = a op b; \
        if (CPL_UNLIKELY(r != r)) r = cpl_bits_##f(cpl_nan_##f(cpl_##f##_bits(a), cpl_##f##_bits(b), cpl_##f##_bits(r))); \
        return r; \
    }
CPL_FLOAT_OP(add, float, +, f32)
CPL_FLOAT_OP(sub, float, -, f32)
CPL_FLOAT_OP(mul, float, *, f32)
CPL_FLOAT_OP(div, float, /, f32)
CPL_FLOAT_OP(add, double, +, f64)
CPL_FLOAT_OP(sub, double, -, f64)
CPL_FLOAT_OP(mul, double, *, f64)
CPL_FLOAT_OP(div, double, /, f64)

/* Floating to integer: `lo` and `hi` are the first values out of range. */
#define CPL_TO_INT(name, U, S, lo, hi, text) \
    static inline U cpl_to_##name(double v) { \
        if (CPL_UNLIKELY(!(v > (lo) && v < (hi)))) cpl_trap_range(v, text); \
        return (U)(S)v; \
    }
CPL_TO_INT(s8, uint8_t, int8_t, -129.0, 128.0, "8-bit signed")
CPL_TO_INT(u8, uint8_t, uint8_t, -1.0, 256.0, "8-bit unsigned")
CPL_TO_INT(s16, uint16_t, int16_t, -32769.0, 32768.0, "16-bit signed")
CPL_TO_INT(u16, uint16_t, uint16_t, -1.0, 65536.0, "16-bit unsigned")
CPL_TO_INT(s32, uint32_t, int32_t, -2147483649.0, 2147483648.0, "32-bit signed")
CPL_TO_INT(u32, uint32_t, uint32_t, -1.0, 4294967296.0, "32-bit unsigned")
CPL_TO_INT(s64, uint64_t, int64_t, -0x1.0000000000001p+63, 0x1p+63, "64-bit signed")
CPL_TO_INT(u64, uint64_t, uint64_t, -1.0, 0x1p+64, "64-bit unsigned")

#ifdef __SIZEOF_INT128__
typedef unsigned __int128 cpl_u128;
typedef __int128 cpl_s128;
CPL_SCALAR(i128, cpl_u128)
CPL_SIGNED(i128, cpl_u128, cpl_s128)
CPL_TO_INT(s128, cpl_u128, cpl_s128, -0x1.0000000000001p+127, 0x1p+127, "128-bit signed")
CPL_TO_INT(u128, cpl_u128, cpl_u128, -1.0, 0x1p+128, "128-bit unsigned")
static inline cpl_soft cpl_i128_soft(cpl_u128 v) { cpl_soft r = {(uint64_t)v, (uint64_t)(v >> 64)}; return r; }
static inline cpl_u128 cpl_soft_i128(cpl_soft v) { return (cpl_u128)v.hi << 64 | v.lo; }
#endif

/* Atomic operations: the processor's, or under a lock of the runtime for a
   size it has none for. `order` counts as __ATOMIC_RELAXED and so on do. */
typedef uint8_t __attribute__((may_alias)) cpl_a1;
typedef uint16_t __attribute__((may_alias)) cpl_a2;
typedef uint32_t __attribute__((may_alias)) cpl_a4;
typedef uint64_t __attribute__((may_alias)) cpl_a8;
extern void cpl_atomic_lock(const void* object);
extern void cpl_atomic_unlock(const void* object);
#define CPL_ATOMIC_SIZES(X) X(1, cpl_a1) X(2, cpl_a2) X(4, cpl_a4) X(8, cpl_a8)

static inline void cpl_atomic_load(cpl_ptr p, cpl_ptr out, cpl_size n, uint32_t order) {
    switch (n) {
#define X(N, T) case N: { const T v = __atomic_load_n((const T*)p, (int)order); memcpy(out, &v, N); return; }
        CPL_ATOMIC_SIZES(X)
#undef X
    }
    cpl_atomic_lock(p); memcpy(out, p, n); cpl_atomic_unlock(p);
}
static inline void cpl_atomic_store(cpl_ptr p, cpl_ptr in, cpl_size n, uint32_t order) {
    switch (n) {
#define X(N, T) case N: { T v; memcpy(&v, in, N); __atomic_store_n((T*)p, v, (int)order); return; }
        CPL_ATOMIC_SIZES(X)
#undef X
    }
    cpl_atomic_lock(p); memcpy(p, in, n); cpl_atomic_unlock(p);
}
static inline void cpl_atomic_exchange(cpl_ptr p, cpl_ptr in, cpl_ptr out, cpl_size n, uint32_t order) {
    switch (n) {
#define X(N, T) case N: { T v; memcpy(&v, in, N); v = __atomic_exchange_n((T*)p, v, (int)order); memcpy(out, &v, N); return; }
        CPL_ATOMIC_SIZES(X)
#undef X
    }
    cpl_atomic_lock(p); memcpy(out, p, n); memcpy(p, in, n); cpl_atomic_unlock(p);
}
static inline uint32_t cpl_atomic_compare_exchange(cpl_ptr p, cpl_ptr expected, cpl_ptr desired, cpl_size n,
                                                   uint32_t success, uint32_t failure) {
    uint32_t same;
    switch (n) {
#define X(N, T) case N: { \
        T e, d; memcpy(&e, expected, N); memcpy(&d, desired, N); \
        if (__atomic_compare_exchange_n((T*)p, &e, d, 0, (int)success, (int)failure)) return 1; \
        memcpy(expected, &e, N); return 0; }
        CPL_ATOMIC_SIZES(X)
#undef X
    }
    cpl_atomic_lock(p);
    same = memcmp(p, expected, n) == 0;
    if (same) memcpy(p, desired, n); else memcpy(expected, p, n);
    cpl_atomic_unlock(p);
    return same;
}
static inline uint64_t cpl_atomic_fetch(cpl_ptr p, uint64_t v, cpl_size n, uint32_t op, uint32_t order) {
    switch (n) {
#define X(N, T) case N: switch (op) { \
        case 0: return __atomic_fetch_add((T*)p, (T)v, (int)order); \
        case 1: return __atomic_fetch_sub((T*)p, (T)v, (int)order); \
        case 2: return __atomic_fetch_and((T*)p, (T)v, (int)order); \
        case 3: return __atomic_fetch_or((T*)p, (T)v, (int)order); \
        default: return __atomic_fetch_xor((T*)p, (T)v, (int)order); }
        CPL_ATOMIC_SIZES(X)
#undef X
    }
    cpl_trap("an atomic operation on an integer of this size");
}
static inline void cpl_atomic_fence(uint32_t order) { __atomic_thread_fence((int)order); }

/* A mutex is one word: 0 free, 1 held, 2 held and waited for. */
extern void cpl_wait(cpl_ptr p, cpl_ptr old, cpl_size n, uint64_t nanoseconds, cpl_ptr timed_out);
extern void cpl_wake(cpl_ptr p, uint32_t all);
static inline uint32_t cpl_mutex_try_lock(cpl_ptr p) {
    uint32_t free = 0;
    return __atomic_compare_exchange_n((cpl_a4*)p, &free, 1u, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void cpl_mutex_lock(cpl_ptr p) {
    uint32_t waited = 2;
    if (cpl_mutex_try_lock(p)) return;
    while (__atomic_exchange_n((cpl_a4*)p, 2u, __ATOMIC_ACQUIRE) != 0)
        cpl_wait(p, (cpl_ptr)&waited, sizeof waited, (uint64_t)-1, 0);
}
static inline void cpl_mutex_unlock(cpl_ptr p) {
    if (__atomic_exchange_n((cpl_a4*)p, 0u, __ATOMIC_RELEASE) == 2) cpl_wake(p, 0);
}

/* A static object's guard: 0 to do, 1 done, 2 being done, 3 the same, waited for. */
extern void cpl_guard_entered(cpl_ptr p);
extern void cpl_guard_left(cpl_ptr p);
/* Ends the program if this thread is the one that initialises the object. */
extern void cpl_guard_wait(cpl_ptr p, uint8_t old);
static inline uint8_t cpl_guard_acquire(cpl_ptr p) {
    uint8_t is;
    while (CPL_UNLIKELY((is = __atomic_load_n((cpl_a1*)p, __ATOMIC_ACQUIRE)) != 1)) {
        if (is == 0) {
            if (!__atomic_compare_exchange_n((cpl_a1*)p, &is, 2, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
            cpl_guard_entered(p);
            return 1;
        }
        if (is == 3 || __atomic_compare_exchange_n((cpl_a1*)p, &is, 3, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            cpl_guard_wait(p, 3);
    }
    return 0;
}
static inline void cpl_guard_set(cpl_ptr p, uint8_t to) {
    cpl_guard_left(p);
    if (__atomic_exchange_n((cpl_a1*)p, to, __ATOMIC_RELEASE) == 3) cpl_wake(p, 1);
}

)C";
