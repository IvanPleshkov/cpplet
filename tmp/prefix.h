#pragma once

// https://en.cppreference.com/w/cpp/header/type_traits

#include "cstddef"

namespace std {

// https://en.cppreference.com/w/cpp/types/integral_constant
template<class T, T v>
struct integral_constant {
    static constexpr T value = v;
    using value_type = T;
    using type = integral_constant;
    constexpr operator value_type() const noexcept { return value; }
    constexpr value_type operator()() const noexcept { return value; }
};

// https://en.cppreference.com/w/cpp/types/integral_constant
template<bool B>
using bool_constant = integral_constant<bool, B>;
using true_type = bool_constant<true>;
using false_type = bool_constant<false>;

// Primary type categories
// https://en.cppreference.com/w/cpp/types/is_void
template<class T> struct is_void : false_type {};
template<> struct is_void<void> : true_type {};
template<> struct is_void<const void> : true_type {};
template<> struct is_void<volatile void> : true_type {};
template<> struct is_void<const volatile void> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_null_pointer
template<class T> struct is_null_pointer : false_type {};
template<> struct is_null_pointer<nullptr_t> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_integral
template<class T> struct is_integral : false_type {};
template<> struct is_integral<bool> : true_type {};
template<> struct is_integral<char> : true_type {};
template<> struct is_integral<signed char> : true_type {};
template<> struct is_integral<unsigned char> : true_type {};
template<> struct is_integral<wchar_t> : true_type {};
template<> struct is_integral<char8_t> : true_type {};
template<> struct is_integral<char16_t> : true_type {};
template<> struct is_integral<char32_t> : true_type {};
template<> struct is_integral<short> : true_type {};
template<> struct is_integral<unsigned short> : true_type {};
template<> struct is_integral<int> : true_type {};
template<> struct is_integral<unsigned int> : true_type {};
template<> struct is_integral<long> : true_type {};
template<> struct is_integral<unsigned long> : true_type {};
template<> struct is_integral<long long> : true_type {};
template<> struct is_integral<unsigned long long> : true_type {};
template<class T> struct is_integral<const T> : is_integral<T> {};
template<class T> struct is_integral<volatile T> : is_integral<T> {};
template<class T> struct is_integral<const volatile T> : is_integral<T> {};

// https://en.cppreference.com/w/cpp/types/is_floating_point
template<class T> struct is_floating_point : false_type {};
template<> struct is_floating_point<float> : true_type {};
template<> struct is_floating_point<double> : true_type {};
template<> struct is_floating_point<long double> : true_type {};
template<class T> struct is_floating_point<const T> : is_floating_point<T> {};
template<class T> struct is_floating_point<volatile T> : is_floating_point<T> {};
template<class T> struct is_floating_point<const volatile T> : is_floating_point<T> {};

// https://en.cppreference.com/w/cpp/types/is_array
template<class T> struct is_array : false_type {};
template<class T> struct is_array<T[]> : true_type {};
template<class T, size_t N> struct is_array<T[N]> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_pointer
template<class T> struct is_pointer : false_type {};
template<class T> struct is_pointer<T*> : true_type {};
template<class T> struct is_pointer<T* const> : true_type {};
template<class T> struct is_pointer<T* volatile> : true_type {};
template<class T> struct is_pointer<T* const volatile> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_lvalue_reference
template<class T> struct is_lvalue_reference : false_type {};
template<class T> struct is_lvalue_reference<T&> : true_type {};
// https://en.cppreference.com/w/cpp/types/is_rvalue_reference
template<class T> struct is_rvalue_reference : false_type {};
template<class T> struct is_rvalue_reference<T&&> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_member_object_pointer
template<class T> struct is_member_object_pointer : false_type {};
template<class T, class C> struct is_member_object_pointer<T C::*> : bool_constant<!is_function<T>::value> {};
template<class T> struct is_member_object_pointer<const T> : is_member_object_pointer<T> {};
template<class T> struct is_member_object_pointer<volatile T> : is_member_object_pointer<T> {};
template<class T> struct is_member_object_pointer<const volatile T> : is_member_object_pointer<T> {};
// https://en.cppreference.com/w/cpp/types/is_member_function_pointer
template<class T> struct is_member_function_pointer : false_type {};
template<class T, class C> struct is_member_function_pointer<T C::*> : bool_constant<is_function<T>::value> {};
template<class T> struct is_member_function_pointer<const T> : is_member_function_pointer<T> {};
template<class T> struct is_member_function_pointer<volatile T> : is_member_function_pointer<T> {};
template<class T> struct is_member_function_pointer<const volatile T> : is_member_function_pointer<T> {};

// https://en.cppreference.com/w/cpp/types/is_enum
template<class T> struct is_enum : bool_constant<__is_enum(T)> {};
// https://en.cppreference.com/w/cpp/types/is_union
template<class T> struct is_union : bool_constant<__is_union(T)> {};
// https://en.cppreference.com/w/cpp/types/is_class
template<class T> struct is_class : bool_constant<__is_class(T)> {};
// https://en.cppreference.com/w/cpp/types/is_function
template<class T> struct is_function : bool_constant<!is_const<const T>::value && !is_reference<T>::value> {};

// Composite type categories
// https://en.cppreference.com/w/cpp/types/is_reference
template<class T> struct is_reference : false_type {};
template<class T> struct is_reference<T&> : true_type {};
template<class T> struct is_reference<T&&> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_arithmetic
template<class T> struct is_arithmetic : bool_constant<is_integral<T>::value || is_floating_point<T>::value> {};
// https://en.cppreference.com/w/cpp/types/is_fundamental
template<class T> struct is_fundamental : bool_constant<is_arithmetic<T>::value || is_void<T>::value || is_null_pointer<T>::value> {};
// https://en.cppreference.com/w/cpp/types/is_object
template<class T> struct is_object : bool_constant<!is_reference<T>::value && !is_void<T>::value && !is_function<T>::value> {};
// https://en.cppreference.com/w/cpp/types/is_scalar
template<class T> struct is_scalar : bool_constant<is_arithmetic<T>::value || is_enum<T>::value || is_pointer<T>::value || is_member_object_pointer<T>::value || is_member_function_pointer<T>::value || is_null_pointer<T>::value> {};
// https://en.cppreference.com/w/cpp/types/is_compound
template<class T> struct is_compound : bool_constant<!is_fundamental<T>::value> {};
// https://en.cppreference.com/w/cpp/types/is_member_pointer
template<class T> struct is_member_pointer : bool_constant<is_member_object_pointer<T>::value || is_member_function_pointer<T>::value> {};

// Type properties
// https://en.cppreference.com/w/cpp/types/is_const
template<class T> struct is_const : false_type {};
template<class T> struct is_const<const T> : true_type {};
// https://en.cppreference.com/w/cpp/types/is_volatile
template<class T> struct is_volatile : false_type {};
template<class T> struct is_volatile<volatile T> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_trivial
template<class T> struct is_trivial : bool_constant<__is_trivial(T)> {};
// https://en.cppreference.com/w/cpp/types/is_trivially_copyable
template<class T> struct is_trivially_copyable : bool_constant<__is_trivially_copyable(T)> {};
// https://en.cppreference.com/w/cpp/types/is_standard_layout
template<class T> struct is_standard_layout : bool_constant<__is_standard_layout(T)> {};
// https://en.cppreference.com/w/cpp/types/is_empty
template<class T> struct is_empty : bool_constant<__is_empty(T)> {};
// https://en.cppreference.com/w/cpp/types/is_polymorphic
template<class T> struct is_polymorphic : bool_constant<__is_polymorphic(T)> {};
// https://en.cppreference.com/w/cpp/types/is_abstract
template<class T> struct is_abstract : bool_constant<__is_abstract(T)> {};
// https://en.cppreference.com/w/cpp/types/is_final
template<class T> struct is_final : bool_constant<__is_final(T)> {};
// https://en.cppreference.com/w/cpp/types/is_aggregate
template<class T> struct is_aggregate : bool_constant<__is_aggregate(T)> {};

// https://en.cppreference.com/w/cpp/types/is_signed
template<class T> struct is_signed : false_type {};
template<> struct is_signed<signed char> : true_type {};
template<> struct is_signed<short> : true_type {};
template<> struct is_signed<int> : true_type {};
template<> struct is_signed<long> : true_type {};
template<> struct is_signed<long long> : true_type {};
template<> struct is_signed<float> : true_type {};
template<> struct is_signed<double> : true_type {};
template<> struct is_signed<long double> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_unsigned
template<class T> struct is_unsigned : false_type {};
template<> struct is_unsigned<unsigned char> : true_type {};
template<> struct is_unsigned<unsigned short> : true_type {};
template<> struct is_unsigned<unsigned int> : true_type {};
template<> struct is_unsigned<unsigned long> : true_type {};
template<> struct is_unsigned<unsigned long long> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_bounded_array
template<class T> struct is_bounded_array : false_type {};
template<class T, size_t N> struct is_bounded_array<T[N]> : true_type {};
// https://en.cppreference.com/w/cpp/types/is_unbounded_array
template<class T> struct is_unbounded_array : false_type {};
template<class T> struct is_unbounded_array<T[]> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_constructible
template<class T, class... Args> struct is_constructible : bool_constant<__is_constructible(T, Args...)> {};
template<class T> struct is_default_constructible : is_constructible<T> {};
template<class T> struct is_copy_constructible : bool_constant<__is_constructible(T, const T&)> {};
template<class T> struct is_move_constructible : bool_constant<__is_constructible(T, T&&)> {};

// https://en.cppreference.com/w/cpp/types/is_assignable
template<class T, class U> struct is_assignable : bool_constant<__is_assignable(T, U)> {};
template<class T> struct is_copy_assignable : is_assignable<T&, const T&> {};
template<class T> struct is_move_assignable : is_assignable<T&, T&&> {};

// https://en.cppreference.com/w/cpp/types/is_swappable
template<class T, class U> struct is_swappable_with;
template<class T> struct is_swappable;

// https://en.cppreference.com/w/cpp/types/is_destructible
template<class T> struct is_destructible : true_type {};

// https://en.cppreference.com/w/cpp/types/is_constructible
template<class T, class... Args> struct is_trivially_constructible : bool_constant<__is_trivially_constructible(T, Args...)> {};
template<class T> struct is_trivially_default_constructible : is_trivially_constructible<T> {};
template<class T> struct is_trivially_copy_constructible : bool_constant<__is_trivially_constructible(T, const T&)> {};
template<class T> struct is_trivially_move_constructible : bool_constant<__is_trivially_constructible(T, T&&)> {};

// https://en.cppreference.com/w/cpp/types/is_assignable
template<class T, class U> struct is_trivially_assignable : bool_constant<__is_trivially_assignable(T, U)> {};
template<class T> struct is_trivially_copy_assignable : is_trivially_assignable<T&, const T&> {};
template<class T> struct is_trivially_move_assignable : is_trivially_assignable<T&, T&&> {};
// https://en.cppreference.com/w/cpp/types/is_destructible
template<class T> struct is_trivially_destructible : bool_constant<__is_trivially_destructible(T)> {};

// https://en.cppreference.com/w/cpp/types/is_constructible
template<class T, class... Args> struct is_nothrow_constructible : bool_constant<__is_nothrow_constructible(T, Args...)> {};
template<class T> struct is_nothrow_default_constructible : is_nothrow_constructible<T> {};
template<class T> struct is_nothrow_copy_constructible : bool_constant<__is_nothrow_constructible(T, const T&)> {};
template<class T> struct is_nothrow_move_constructible : bool_constant<__is_nothrow_constructible(T, T&&)> {};

// https://en.cppreference.com/w/cpp/types/is_assignable
template<class T, class U> struct is_nothrow_assignable : bool_constant<__is_nothrow_assignable(T, U)> {};
template<class T> struct is_nothrow_copy_assignable : is_nothrow_assignable<T&, const T&> {};
template<class T> struct is_nothrow_move_assignable : is_nothrow_assignable<T&, T&&> {};
template<class T> struct is_nothrow_destructible : true_type {};

// https://en.cppreference.com/w/cpp/types/has_virtual_destructor
template<class T> struct has_virtual_destructor : bool_constant<__has_virtual_destructor(T)> {};
// https://en.cppreference.com/w/cpp/types/has_unique_object_representations
template<class T> struct has_unique_object_representations : bool_constant<__has_unique_object_representations(T)> {};

// Type property queries
// https://en.cppreference.com/w/cpp/types/alignment_of
template<class T> struct alignment_of : integral_constant<size_t, alignof(T)> {};
// https://en.cppreference.com/w/cpp/types/rank
template<class T> struct rank : integral_constant<size_t, 0> {};
template<class T> struct rank<T[]> : integral_constant<size_t, rank<T>::value + 1> {};
template<class T, size_t N> struct rank<T[N]> : integral_constant<size_t, rank<T>::value + 1> {};

// https://en.cppreference.com/w/cpp/types/extent
template<class T, unsigned N = 0> struct extent : integral_constant<size_t, 0> {};
template<class T> struct extent<T[], 0> : integral_constant<size_t, 0> {};
template<class T, size_t N> struct extent<T[N], 0> : integral_constant<size_t, N> {};
template<class T, unsigned N> struct extent<T[], N> : extent<T, N - 1> {};
template<class T, size_t I, unsigned N> struct extent<T[I], N> : extent<T, N - 1> {};

// Type relationships
// https://en.cppreference.com/w/cpp/types/is_same
template<class T, class U> struct is_same : false_type {};
template<class T> struct is_same<T, T> : true_type {};

// https://en.cppreference.com/w/cpp/types/is_base_of
template<class Base, class Derived> struct is_base_of : bool_constant<__is_base_of(Base, Derived)> {};
// https://en.cppreference.com/w/cpp/types/is_convertible
template<class From, class To> struct is_convertible : bool_constant<__is_convertible_to(From, To)> {};
template<class From, class To> struct is_nothrow_convertible;

// https://en.cppreference.com/w/cpp/types/is_layout_compatible
template<class T, class U> struct is_layout_compatible : bool_constant<__is_layout_compatible(T, U)> {};
template<class T, class U> constexpr bool is_layout_compatible_v = is_layout_compatible<T, U>::value;
// https://en.cppreference.com/w/cpp/types/is_pointer_interconvertible_base_of
template<class Base, class Derived> struct is_pointer_interconvertible_base_of : bool_constant<__is_pointer_interconvertible_base_of(Base, Derived)> {};
template<class Base, class Derived> constexpr bool is_pointer_interconvertible_base_of_v = is_pointer_interconvertible_base_of<Base, Derived>::value;

// https://en.cppreference.com/w/cpp/types/is_pointer_interconvertible_with_class
template<class S, class M>
constexpr bool is_pointer_interconvertible_with_class(M S::* m) noexcept { throw 0; }

// https://en.cppreference.com/w/cpp/types/is_corresponding_member
template<class S1, class S2, class M1, class M2>
constexpr bool is_corresponding_member(M1 S1::* m1, M2 S2::* m2) noexcept { throw 0; }

// https://en.cppreference.com/w/cpp/types/reference_constructs_from_temporary
template<class T, class U> struct reference_constructs_from_temporary : bool_constant<__reference_constructs_from_temporary(T, U)> {};
template<class T, class U> constexpr bool reference_constructs_from_temporary_v = reference_constructs_from_temporary<T, U>::value;
// https://en.cppreference.com/w/cpp/types/reference_converts_from_temporary
template<class T, class U> struct reference_converts_from_temporary : bool_constant<__reference_converts_from_temporary(T, U)> {};
template<class T, class U> constexpr bool reference_converts_from_temporary_v = reference_converts_from_temporary<T, U>::value;

// https://en.cppreference.com/w/cpp/types/is_implicit_lifetime
template<class T> struct is_implicit_lifetime : bool_constant<__is_trivially_copyable(T)> {};
template<class T> constexpr bool is_implicit_lifetime_v = is_implicit_lifetime<T>::value;

// https://en.cppreference.com/w/cpp/types/is_nothrow_convertible
template<class From, class To> struct is_nothrow_convertible : bool_constant<is_convertible_v<From, To>> {};
template<class From, class To> constexpr bool is_nothrow_convertible_v = is_nothrow_convertible<From, To>::value;

// https://en.cppreference.com/w/cpp/types/type_identity
template<class T> struct type_identity { using type = T; };
template<class T> using type_identity_t = typename type_identity<T>::type;

// https://en.cppreference.com/w/cpp/types/is_invocable
template<class Fn, class... Args> struct is_invocable : false_type {};
template<class R, class Fn, class... Args> struct is_invocable_r : false_type {};
template<class Fn, class... Args> struct is_nothrow_invocable : false_type {};
template<class R, class Fn, class... Args> struct is_nothrow_invocable_r : false_type {};
template<class Fn, class... Args> constexpr bool is_invocable_v = is_invocable<Fn, Args...>::value;
template<class R, class Fn, class... Args> constexpr bool is_invocable_r_v = is_invocable_r<R, Fn, Args...>::value;
template<class Fn, class... Args> constexpr bool is_nothrow_invocable_v = is_nothrow_invocable<Fn, Args...>::value;
template<class R, class Fn, class... Args> constexpr bool is_nothrow_invocable_r_v = is_nothrow_invocable_r<R, Fn, Args...>::value;

// Type modifications
// https://en.cppreference.com/w/cpp/types/remove_cv
template<class T> struct remove_const { using type = T; };
template<class T> struct remove_const<const T> { using type = T; };
template<class T> using remove_const_t = typename remove_const<T>::type;

template<class T> struct remove_volatile { using type = T; };
template<class T> struct remove_volatile<volatile T> { using type = T; };
template<class T> using remove_volatile_t = typename remove_volatile<T>::type;

template<class T> struct remove_cv { using type = T; };
template<class T> struct remove_cv<const T> { using type = T; };
template<class T> struct remove_cv<volatile T> { using type = T; };
template<class T> struct remove_cv<const volatile T> { using type = T; };
template<class T> using remove_cv_t = typename remove_cv<T>::type;

// https://en.cppreference.com/w/cpp/types/add_cv
template<class T> struct add_const { using type = const T; };
template<class T> using add_const_t = typename add_const<T>::type;
template<class T> struct add_volatile { using type = volatile T; };
template<class T> using add_volatile_t = typename add_volatile<T>::type;
template<class T> struct add_cv { using type = const volatile T; };
template<class T> using add_cv_t = typename add_cv<T>::type;

// https://en.cppreference.com/w/cpp/types/remove_reference
template<class T> struct remove_reference { using type = T; };
template<class T> struct remove_reference<T&> { using type = T; };
template<class T> struct remove_reference<T&&> { using type = T; };
template<class T> using remove_reference_t = typename remove_reference<T>::type;

// https://en.cppreference.com/w/cpp/types/add_reference
template<class T> struct add_lvalue_reference { using type = T&; };
template<> struct add_lvalue_reference<void> { using type = void; };
template<> struct add_lvalue_reference<const void> { using type = const void; };
template<> struct add_lvalue_reference<volatile void> { using type = volatile void; };
template<> struct add_lvalue_reference<const volatile void> { using type = const volatile void; };
template<class T> using add_lvalue_reference_t = typename add_lvalue_reference<T>::type;

template<class T> struct add_rvalue_reference { using type = T&&; };
template<> struct add_rvalue_reference<void> { using type = void; };
template<> struct add_rvalue_reference<const void> { using type = const void; };
template<class T> using add_rvalue_reference_t = typename add_rvalue_reference<T>::type;

// https://en.cppreference.com/w/cpp/types/make_signed
template<class T> struct make_signed;
template<> struct make_signed<char> { using type = signed char; };
template<> struct make_signed<signed char> { using type = signed char; };
template<> struct make_signed<unsigned char> { using type = signed char; };
template<> struct make_signed<short> { using type = short; };
template<> struct make_signed<unsigned short> { using type = short; };
template<> struct make_signed<int> { using type = int; };
template<> struct make_signed<unsigned int> { using type = int; };
template<> struct make_signed<long> { using type = long; };
template<> struct make_signed<unsigned long> { using type = long; };
template<> struct make_signed<long long> { using type = long long; };
template<> struct make_signed<unsigned long long> { using type = long long; };
template<class T> using make_signed_t = typename make_signed<T>::type;

// https://en.cppreference.com/w/cpp/types/make_unsigned
template<class T> struct make_unsigned;
template<> struct make_unsigned<char> { using type = unsigned char; };
template<> struct make_unsigned<signed char> { using type = unsigned char; };
template<> struct make_unsigned<unsigned char> { using type = unsigned char; };
template<> struct make_unsigned<short> { using type = unsigned short; };
template<> struct make_unsigned<unsigned short> { using type = unsigned short; };
template<> struct make_unsigned<int> { using type = unsigned int; };
template<> struct make_unsigned<unsigned int> { using type = unsigned int; };
template<> struct make_unsigned<long> { using type = unsigned long; };
template<> struct make_unsigned<unsigned long> { using type = unsigned long; };
template<> struct make_unsigned<long long> { using type = unsigned long long; };
template<> struct make_unsigned<unsigned long long> { using type = unsigned long long; };
template<class T> using make_unsigned_t = typename make_unsigned<T>::type;

// https://en.cppreference.com/w/cpp/types/remove_extent
template<class T> struct remove_extent { using type = T; };
template<class T> struct remove_extent<T[]> { using type = T; };
template<class T, size_t N> struct remove_extent<T[N]> { using type = T; };
template<class T> using remove_extent_t = typename remove_extent<T>::type;

// https://en.cppreference.com/w/cpp/types/remove_all_extents
template<class T> struct remove_all_extents { using type = T; };
template<class T> struct remove_all_extents<T[]> { using type = typename remove_all_extents<T>::type; };
template<class T, size_t N> struct remove_all_extents<T[N]> { using type = typename remove_all_extents<T>::type; };
template<class T> using remove_all_extents_t = typename remove_all_extents<T>::type;

// https://en.cppreference.com/w/cpp/types/remove_pointer
template<class T> struct remove_pointer { using type = T; };
template<class T> struct remove_pointer<T*> { using type = T; };
template<class T> struct remove_pointer<T* const> { using type = T; };
template<class T> struct remove_pointer<T* volatile> { using type = T; };
template<class T> struct remove_pointer<T* const volatile> { using type = T; };
template<class T> using remove_pointer_t = typename remove_pointer<T>::type;

// https://en.cppreference.com/w/cpp/types/add_pointer
template<class T> struct add_pointer { using type = typename remove_reference<T>::type*; };
template<class T> using add_pointer_t = typename add_pointer<T>::type;

// https://en.cppreference.com/w/cpp/types/remove_cvref
template<class T> struct remove_cvref { using type = remove_cv_t<remove_reference_t<T>>; };
template<class T> using remove_cvref_t = typename remove_cvref<T>::type;

// https://en.cppreference.com/w/cpp/types/aligned_storage
