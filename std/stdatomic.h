#pragma once

// C11 <stdatomic.h>. No C++ counterpart -- C++ uses <atomic>. Minimal
// stub: types as their plain value types, all operations as `throw 0;`
// placeholders. Each typedef names the type its atomic holds, so its
// width follows the target's data model (#2295), and the lock-free
// macros are the target's (#2300, design §3.2).

#include "cstddef"
#include "cstdint"

typedef enum memory_order {
    memory_order_relaxed = 0,
    memory_order_consume = 1,
    memory_order_acquire = 2,
    memory_order_release = 3,
    memory_order_acq_rel = 4,
    memory_order_seq_cst = 5,
} memory_order;

#define ATOMIC_BOOL_LOCK_FREE     __GCC_ATOMIC_BOOL_LOCK_FREE
#define ATOMIC_CHAR_LOCK_FREE     __GCC_ATOMIC_CHAR_LOCK_FREE
#define ATOMIC_CHAR16_T_LOCK_FREE __GCC_ATOMIC_CHAR16_T_LOCK_FREE
#define ATOMIC_CHAR32_T_LOCK_FREE __GCC_ATOMIC_CHAR32_T_LOCK_FREE
#define ATOMIC_WCHAR_T_LOCK_FREE  __GCC_ATOMIC_WCHAR_T_LOCK_FREE
#define ATOMIC_SHORT_LOCK_FREE    __GCC_ATOMIC_SHORT_LOCK_FREE
#define ATOMIC_INT_LOCK_FREE      __GCC_ATOMIC_INT_LOCK_FREE
#define ATOMIC_LONG_LOCK_FREE     __GCC_ATOMIC_LONG_LOCK_FREE
#define ATOMIC_LLONG_LOCK_FREE    __GCC_ATOMIC_LLONG_LOCK_FREE
#define ATOMIC_POINTER_LOCK_FREE  __GCC_ATOMIC_POINTER_LOCK_FREE

#define ATOMIC_FLAG_INIT 0
#define ATOMIC_VAR_INIT(value) (value)

typedef int atomic_flag;
typedef bool          atomic_bool;
typedef char          atomic_char;
typedef signed char   atomic_schar;
typedef unsigned char atomic_uchar;
typedef short          atomic_short;
typedef unsigned short atomic_ushort;
typedef int            atomic_int;
typedef unsigned       atomic_uint;
typedef long           atomic_long;
typedef unsigned long  atomic_ulong;
typedef long long          atomic_llong;
typedef unsigned long long atomic_ullong;
typedef std::intptr_t  atomic_intptr_t;
typedef std::uintptr_t atomic_uintptr_t;
typedef std::size_t    atomic_size_t;
typedef std::ptrdiff_t atomic_ptrdiff_t;
typedef std::intmax_t  atomic_intmax_t;
typedef std::uintmax_t atomic_uintmax_t;

#define atomic_init(obj, value)                ((void)0)
#define kill_dependency(y)                     (y)
#define atomic_thread_fence(order)             ((void)0)
#define atomic_signal_fence(order)             ((void)0)
#define atomic_is_lock_free(obj)               1
#define atomic_store(object, desired)          ((void)0)
#define atomic_store_explicit(object, desired, order)  ((void)0)
#define atomic_load(object)                    (0)
#define atomic_load_explicit(object, order)    (0)
#define atomic_exchange(object, desired)       (0)
#define atomic_exchange_explicit(object, desired, order) (0)
#define atomic_compare_exchange_strong(object, expected, desired) (0)
#define atomic_compare_exchange_weak(object, expected, desired)   (0)
#define atomic_compare_exchange_strong_explicit(object, expected, desired, succ, fail) (0)
#define atomic_compare_exchange_weak_explicit(object, expected, desired, succ, fail)   (0)
#define atomic_fetch_add(object, operand)      (0)
#define atomic_fetch_add_explicit(object, operand, order) (0)
#define atomic_fetch_sub(object, operand)      (0)
#define atomic_fetch_sub_explicit(object, operand, order) (0)
#define atomic_fetch_or(object, operand)       (0)
#define atomic_fetch_or_explicit(object, operand, order) (0)
#define atomic_fetch_xor(object, operand)      (0)
#define atomic_fetch_xor_explicit(object, operand, order) (0)
#define atomic_fetch_and(object, operand)      (0)
#define atomic_fetch_and_explicit(object, operand, order) (0)
#define atomic_flag_test_and_set(object)       (0)
#define atomic_flag_test_and_set_explicit(object, order) (0)
#define atomic_flag_clear(object)              ((void)0)
#define atomic_flag_clear_explicit(object, order) ((void)0)
