// https://en.cppreference.com/w/cpp/standard_library/module/std
// The C++23 named module `std` — exports the entire C++ standard library.

module;

// Global module fragment: include all C++ standard library headers.
// Their contents become "attached" to the module.
#include "algorithm"
#include "any"
#include "array"
#include "atomic"
#include "barrier"
#include "bit"
#include "bitset"
#include "cassert"
#include "ccomplex"
#include "cctype"
#include "cerrno"
#include "cfenv"
#include "cfloat"
#include "charconv"
#include "chrono"
#include "cinttypes"
#include "ciso646"
#include "climits"
#include "clocale"
#include "cmath"
#include "codecvt"
#include "compare"
#include "complex"
#include "concepts"
#include "condition_variable"
#include "coroutine"
#include "csetjmp"
#include "csignal"
#include "cstdalign"
#include "cstdarg"
#include "cstdbool"
#include "cstddef"
#include "cstdint"
#include "cstdio"
#include "cstdlib"
#include "cstring"
#include "ctgmath"
#include "ctime"
#include "cuchar"
#include "cwchar"
#include "cwctype"
#include "deque"
#include "exception"
#include "execution"
#include "expected"
#include "filesystem"
#include "flat_map"
#include "flat_set"
#include "format"
#include "forward_list"
#include "fstream"
#include "functional"
#include "future"
#include "generator"
#include "initializer_list"
#include "iomanip"
#include "ios"
#include "iosfwd"
#include "iostream"
#include "istream"
#include "iterator"
#include "latch"
#include "limits"
#include "list"
#include "locale"
#include "map"
#include "mdspan"
#include "memory"
#include "memory_resource"
#include "mutex"
#include "new"
#include "numbers"
#include "numeric"
#include "optional"
#include "ostream"
#include "print"
#include "queue"
#include "random"
#include "ranges"
#include "ratio"
#include "regex"
#include "scoped_allocator"
#include "semaphore"
#include "set"
#include "shared_mutex"
#include "source_location"
#include "span"
#include "spanstream"
#include "sstream"
#include "stack"
#include "stacktrace"
#include "stdexcept"
#include "stdfloat"
#include "stop_token"
#include "streambuf"
#include "string"
#include "string_view"
#include "strstream"
#include "syncstream"
#include "system_error"
#include "thread"
#include "tuple"
#include "type_traits"
#include "typeindex"
#include "typeinfo"
#include "unordered_map"
#include "unordered_set"
#include "utility"
#include "valarray"
#include "variant"
#include "vector"
#include "version"

#ifdef CPPLET26
#include "debugging"
#include "hazard_pointer"
#include "inplace_vector"
#include "linalg"
#include "meta"
#include "rcu"
#include "simd"
#include "text_encoding"
#endif

// https://en.cppreference.com/w/cpp/standard_library/module/std
export module std;

// Re-export everything from namespace std.
// Real implementations (libc++, MSVC STL) generate ~7000 using-declarations
// via a script. Below is the structural pattern — every public name in
// namespace std needs a using-declaration to be visible to `import std;` users.
//
// For brevity in this stub we use a wildcard approach via inline namespace
// re-export. Production-quality libraries enumerate each name explicitly.

export namespace std {
// <cstddef>
using std::size_t;
using std::ptrdiff_t;
using std::nullptr_t;
using std::max_align_t;
using std::byte;
using std::to_integer;

// <cstdint>
using std::int8_t;  using std::int16_t;  using std::int32_t;  using std::int64_t;
using std::uint8_t; using std::uint16_t; using std::uint32_t; using std::uint64_t;
using std::int_fast8_t;  using std::int_fast16_t;  using std::int_fast32_t;  using std::int_fast64_t;
using std::uint_fast8_t; using std::uint_fast16_t; using std::uint_fast32_t; using std::uint_fast64_t;
using std::int_least8_t;  using std::int_least16_t;  using std::int_least32_t;  using std::int_least64_t;
using std::uint_least8_t; using std::uint_least16_t; using std::uint_least32_t; using std::uint_least64_t;
using std::intmax_t;  using std::uintmax_t;
using std::intptr_t;  using std::uintptr_t;

// <type_traits>
using std::integral_constant; using std::bool_constant;
using std::true_type; using std::false_type;
using std::is_void; using std::is_null_pointer; using std::is_integral; using std::is_floating_point;
using std::is_array; using std::is_pointer; using std::is_reference;
using std::is_enum; using std::is_class; using std::is_union; using std::is_function;
using std::is_arithmetic; using std::is_fundamental; using std::is_object; using std::is_scalar;
using std::is_const; using std::is_volatile; using std::is_trivial; using std::is_trivially_copyable;
using std::is_standard_layout; using std::is_empty; using std::is_polymorphic; using std::is_abstract;
using std::is_final; using std::is_aggregate;
using std::is_signed; using std::is_unsigned;
using std::is_constructible; using std::is_default_constructible;
using std::is_copy_constructible; using std::is_move_constructible;
using std::is_assignable; using std::is_copy_assignable; using std::is_move_assignable;
using std::is_destructible; using std::is_same; using std::is_base_of; using std::is_convertible;
using std::remove_const; using std::remove_volatile; using std::remove_cv; using std::remove_cvref;
using std::add_const; using std::add_volatile; using std::add_cv;
using std::remove_reference; using std::add_lvalue_reference; using std::add_rvalue_reference;
using std::make_signed; using std::make_unsigned;
using std::remove_extent; using std::remove_all_extents;
using std::remove_pointer; using std::add_pointer;
using std::decay; using std::enable_if; using std::conditional;
using std::common_type; using std::common_reference;
using std::underlying_type; using std::invoke_result; using std::void_t;
using std::type_identity; using std::declval;
using std::is_swappable; using std::is_nothrow_swappable;
using std::is_nothrow_convertible;
using std::is_pointer_interconvertible_base_of; using std::is_layout_compatible;
using std::reference_constructs_from_temporary; using std::reference_converts_from_temporary;
using std::is_implicit_lifetime; using std::is_scoped_enum;

// <utility>
using std::move; using std::forward; using std::exchange; using std::swap;
using std::as_const; using std::to_underlying; using std::forward_like;
using std::cmp_equal; using std::cmp_not_equal; using std::cmp_less; using std::cmp_greater;
using std::cmp_less_equal; using std::cmp_greater_equal; using std::in_range;
using std::piecewise_construct_t; using std::piecewise_construct;
using std::in_place_t; using std::in_place;
using std::in_place_type_t; using std::in_place_type;
using std::in_place_index_t; using std::in_place_index;
using std::pair; using std::make_pair;
using std::tuple_size; using std::tuple_element; using std::tuple_element_t;
using std::get; using std::index_sequence; using std::integer_sequence;
using std::make_index_sequence; using std::make_integer_sequence; using std::index_sequence_for;
using std::unreachable;

// <tuple>
using std::tuple; using std::make_tuple; using std::tie; using std::forward_as_tuple;
using std::tuple_cat; using std::apply; using std::make_from_tuple; using std::ignore;

// <optional>
using std::optional; using std::nullopt_t; using std::nullopt;
using std::bad_optional_access; using std::make_optional;

// <variant>
using std::variant; using std::variant_size; using std::variant_alternative;
using std::variant_alternative_t; using std::holds_alternative; using std::visit;
using std::variant_npos; using std::bad_variant_access; using std::monostate;
using std::get_if;

// <any>
using std::any; using std::bad_any_cast; using std::any_cast; using std::make_any;

// <expected>
using std::expected; using std::unexpected; using std::unexpect_t; using std::unexpect;
using std::bad_expected_access;

// <memory>
using std::allocator; using std::allocator_traits; using std::allocator_arg_t; using std::allocator_arg;
using std::uses_allocator; using std::pointer_traits;
using std::unique_ptr; using std::make_unique; using std::make_unique_for_overwrite;
using std::shared_ptr; using std::weak_ptr; using std::enable_shared_from_this;
using std::make_shared; using std::allocate_shared; using std::make_shared_for_overwrite;
using std::static_pointer_cast; using std::dynamic_pointer_cast; using std::const_pointer_cast;
using std::reinterpret_pointer_cast; using std::bad_weak_ptr;
using std::default_delete; using std::owner_less; using std::owner_hash; using std::owner_equal;
using std::addressof; using std::construct_at; using std::destroy_at; using std::destroy; using std::destroy_n;
using std::uninitialized_copy; using std::uninitialized_move; using std::uninitialized_fill;
using std::uninitialized_default_construct; using std::uninitialized_value_construct;
using std::align; using std::assume_aligned; using std::launder; using std::to_address;
using std::start_lifetime_as; using std::start_lifetime_as_array;
using std::out_ptr; using std::inout_ptr;

// <new>
using std::bad_alloc; using std::bad_array_new_length;
using std::nothrow_t; using std::nothrow; using std::new_handler;
using std::get_new_handler; using std::set_new_handler;
using std::align_val_t; using std::destroying_delete_t; using std::destroying_delete;
using std::hardware_destructive_interference_size; using std::hardware_constructive_interference_size;

// <exception>
using std::exception; using std::bad_exception; using std::nested_exception;
using std::terminate_handler; using std::terminate; using std::get_terminate; using std::set_terminate;
using std::uncaught_exceptions; using std::exception_ptr;
using std::current_exception; using std::rethrow_exception; using std::make_exception_ptr;
using std::throw_with_nested; using std::rethrow_if_nested;

// <stdexcept>
using std::logic_error; using std::domain_error; using std::invalid_argument;
using std::length_error; using std::out_of_range;
using std::runtime_error; using std::range_error; using std::overflow_error; using std::underflow_error;

// <system_error>
using std::error_category; using std::error_code; using std::error_condition;
using std::system_error; using std::errc; using std::generic_category; using std::system_category;
using std::is_error_code_enum; using std::is_error_condition_enum;
using std::make_error_code; using std::make_error_condition;

// <typeinfo>
using std::type_info; using std::bad_cast; using std::bad_typeid;
// <typeindex>
using std::type_index;
// <source_location>
using std::source_location;
// <stacktrace>
using std::stacktrace_entry; using std::basic_stacktrace; using std::stacktrace;

// <iterator>
using std::iterator_traits; using std::reverse_iterator; using std::move_iterator;
using std::move_sentinel; using std::counted_iterator; using std::common_iterator;
using std::back_insert_iterator; using std::back_inserter;
using std::front_insert_iterator; using std::front_inserter;
using std::insert_iterator; using std::inserter;
using std::istream_iterator; using std::ostream_iterator;
using std::istreambuf_iterator; using std::ostreambuf_iterator;
using std::default_sentinel_t; using std::default_sentinel;
using std::unreachable_sentinel_t; using std::unreachable_sentinel;
using std::advance; using std::distance; using std::next; using std::prev;
using std::begin; using std::end; using std::cbegin; using std::cend;
using std::rbegin; using std::rend; using std::crbegin; using std::crend;
using std::size; using std::ssize; using std::empty; using std::data;
using std::input_iterator_tag; using std::output_iterator_tag;
using std::forward_iterator_tag; using std::bidirectional_iterator_tag;
using std::random_access_iterator_tag; using std::contiguous_iterator_tag;

// <ranges> — namespace std::ranges is its own thing, exported below

// <string>
using std::char_traits; using std::basic_string;
using std::string; using std::wstring; using std::u8string; using std::u16string; using std::u32string;
using std::stoi; using std::stol; using std::stoul; using std::stoll; using std::stoull;
using std::stof; using std::stod; using std::stold;
using std::to_string; using std::to_wstring;

// <string_view>
using std::basic_string_view;
using std::string_view; using std::wstring_view; using std::u8string_view;
using std::u16string_view; using std::u32string_view;

// <charconv>
using std::chars_format; using std::to_chars; using std::from_chars;
using std::to_chars_result; using std::from_chars_result;

// <format>
using std::formatter; using std::format_error; using std::format_parse_context; using std::wformat_parse_context;
using std::format_context; using std::wformat_context; using std::format_args; using std::wformat_args;
using std::basic_format_string; using std::format_string; using std::wformat_string;
using std::format; using std::vformat; using std::format_to; using std::vformat_to;
using std::format_to_n; using std::vformat_to_n; using std::formatted_size;
using std::make_format_args; using std::make_wformat_args; using std::visit_format_arg;
using std::range_formatter; using std::range_format; using std::format_kind;

// <array>
using std::array; using std::to_array;
// <vector>
using std::vector; using std::erase; using std::erase_if;
using std::from_range_t; using std::from_range;
// <deque>
using std::deque;
// <list>
using std::list;
// <forward_list>
using std::forward_list;
// <map>
using std::map; using std::multimap;
// <set>
using std::set; using std::multiset;
// <unordered_map>
using std::unordered_map; using std::unordered_multimap;
// <unordered_set>
using std::unordered_set; using std::unordered_multiset;
// <span>
using std::span; using std::dynamic_extent;
// <mdspan>
using std::mdspan; using std::extents; using std::dextents;
using std::layout_left; using std::layout_right; using std::layout_stride;
using std::default_accessor; using std::aligned_accessor;
using std::submdspan; using std::submdspan_extents; using std::full_extent_t; using std::full_extent;
using std::strided_slice;
// <flat_map>
using std::flat_map; using std::flat_multimap;
using std::sorted_unique_t; using std::sorted_unique;
using std::sorted_equivalent_t; using std::sorted_equivalent;
// <flat_set>
using std::flat_set; using std::flat_multiset;
// <queue>
using std::queue; using std::priority_queue;
// <stack>
using std::stack;
// <bitset>
using std::bitset;

// <algorithm> — all the algorithms (most common ones)
using std::find; using std::find_if; using std::find_if_not;
using std::find_end; using std::find_first_of; using std::adjacent_find;
using std::count; using std::count_if; using std::mismatch; using std::equal;
using std::search; using std::search_n; using std::for_each; using std::for_each_n;
using std::copy; using std::copy_n; using std::copy_if; using std::copy_backward;
using std::move; using std::move_backward; using std::fill; using std::fill_n;
using std::generate; using std::generate_n; using std::transform;
using std::replace; using std::replace_if; using std::replace_copy; using std::replace_copy_if;
using std::remove; using std::remove_if; using std::remove_copy; using std::remove_copy_if;
using std::unique; using std::unique_copy; using std::reverse; using std::reverse_copy;
using std::rotate; using std::rotate_copy; using std::shift_left; using std::shift_right;
using std::shuffle; using std::sample;
using std::is_partitioned; using std::partition; using std::stable_partition;
using std::partition_copy; using std::partition_point;
using std::sort; using std::stable_sort; using std::partial_sort; using std::partial_sort_copy;
using std::is_sorted; using std::is_sorted_until; using std::nth_element;
using std::lower_bound; using std::upper_bound; using std::equal_range; using std::binary_search;
using std::merge; using std::inplace_merge; using std::includes;
using std::set_union; using std::set_intersection; using std::set_difference;
using std::set_symmetric_difference;
using std::push_heap; using std::pop_heap; using std::make_heap; using std::sort_heap;
using std::is_heap; using std::is_heap_until;
using std::min; using std::max; using std::minmax; using std::clamp;
using std::min_element; using std::max_element; using std::minmax_element;
using std::lexicographical_compare; using std::lexicographical_compare_three_way;
using std::next_permutation; using std::prev_permutation;
using std::all_of; using std::any_of; using std::none_of;
using std::is_permutation; using std::iter_swap; using std::swap_ranges;
using std::default_searcher; using std::boyer_moore_searcher; using std::boyer_moore_horspool_searcher;
using std::fold_left; using std::fold_right; using std::fold_left_first; using std::fold_right_last;

// <numeric>
using std::accumulate; using std::reduce; using std::inner_product; using std::transform_reduce;
using std::adjacent_difference; using std::partial_sum;
using std::exclusive_scan; using std::inclusive_scan;
using std::transform_exclusive_scan; using std::transform_inclusive_scan;
using std::iota; using std::gcd; using std::lcm; using std::midpoint;

// <bit>
using std::bit_cast; using std::byteswap; using std::has_single_bit;
using std::bit_ceil; using std::bit_floor; using std::bit_width;
using std::rotl; using std::rotr;
using std::countl_zero; using std::countl_one; using std::countr_zero; using std::countr_one;
using std::popcount; using std::endian;

// <complex>
using std::complex; using std::polar; using std::conj; using std::proj; using std::abs;
using std::arg; using std::norm; using std::real; using std::imag;

// <numbers> — namespace std::numbers

// <chrono> — namespace std::chrono

// <compare>
using std::partial_ordering; using std::weak_ordering; using std::strong_ordering;
using std::is_eq; using std::is_neq; using std::is_lt; using std::is_lteq; using std::is_gt; using std::is_gteq;
using std::compare_three_way; using std::compare_three_way_result;
using std::three_way_comparable; using std::three_way_comparable_with;

// <concepts>
using std::same_as; using std::derived_from; using std::convertible_to;
using std::common_with; using std::common_reference_with;
using std::integral; using std::signed_integral; using std::unsigned_integral; using std::floating_point;
using std::assignable_from; using std::swappable; using std::swappable_with;
using std::destructible; using std::constructible_from;
using std::default_initializable; using std::move_constructible; using std::copy_constructible;
using std::equality_comparable; using std::equality_comparable_with;
using std::totally_ordered; using std::totally_ordered_with;
using std::movable; using std::copyable; using std::semiregular; using std::regular;
using std::invocable; using std::regular_invocable; using std::predicate;
using std::relation; using std::equivalence_relation; using std::strict_weak_order;

// <functional>
using std::invoke; using std::invoke_r;
using std::reference_wrapper; using std::ref; using std::cref;
using std::plus; using std::minus; using std::multiplies; using std::divides; using std::modulus; using std::negate;
using std::equal_to; using std::not_equal_to; using std::greater; using std::less;
using std::greater_equal; using std::less_equal;
using std::logical_and; using std::logical_or; using std::logical_not;
using std::bit_and; using std::bit_or; using std::bit_xor; using std::bit_not;
using std::identity; using std::function; using std::move_only_function; using std::function_ref;
using std::bad_function_call; using std::hash;
using std::bind; using std::bind_front; using std::bind_back; using std::mem_fn;
using std::is_bind_expression; using std::is_placeholder;
namespace placeholders = std::placeholders;

// <iostream>
using std::cin; using std::cout; using std::cerr; using std::clog;
using std::wcin; using std::wcout; using std::wcerr; using std::wclog;

// <ios>
using std::ios_base; using std::basic_ios; using std::ios; using std::wios;
using std::streamoff; using std::streamsize; using std::fpos; using std::streampos;
using std::io_errc; using std::iostream_category;

// <streambuf>, <istream>, <ostream>
using std::basic_streambuf; using std::streambuf; using std::wstreambuf;
using std::basic_istream; using std::istream; using std::wistream;
using std::basic_ostream; using std::ostream; using std::wostream;
using std::basic_iostream; using std::iostream; using std::wiostream;

// <fstream>
using std::basic_filebuf; using std::filebuf; using std::wfilebuf;
using std::basic_ifstream; using std::ifstream; using std::wifstream;
using std::basic_ofstream; using std::ofstream; using std::wofstream;
using std::basic_fstream; using std::fstream; using std::wfstream;

// <sstream>
using std::basic_stringbuf; using std::stringbuf; using std::wstringbuf;
using std::basic_istringstream; using std::istringstream; using std::wistringstream;
using std::basic_ostringstream; using std::ostringstream; using std::wostringstream;
using std::basic_stringstream; using std::stringstream; using std::wstringstream;

// <iomanip>
using std::resetiosflags; using std::setiosflags; using std::setbase;
using std::setfill; using std::setprecision; using std::setw;
using std::get_money; using std::put_money; using std::get_time; using std::put_time; using std::quoted;

// <print>
using std::print; using std::println;
using std::vprint_unicode; using std::vprint_nonunicode;

// <spanstream>
using std::basic_spanbuf; using std::basic_ispanstream; using std::basic_ospanstream; using std::basic_spanstream;
// <syncstream>
using std::basic_syncbuf; using std::basic_osyncstream;

// <regex>
using std::basic_regex; using std::regex; using std::wregex;
using std::sub_match; using std::csub_match; using std::ssub_match;
using std::match_results; using std::cmatch; using std::smatch;
using std::regex_match; using std::regex_search; using std::regex_replace;
using std::regex_iterator; using std::sregex_iterator;
using std::regex_token_iterator; using std::sregex_token_iterator;
using std::regex_error; using std::regex_traits;
namespace regex_constants = std::regex_constants;

// <atomic>
using std::atomic; using std::atomic_ref; using std::atomic_flag; using std::memory_order;
using std::atomic_thread_fence; using std::atomic_signal_fence;
using std::atomic_bool; using std::atomic_char; using std::atomic_int;
using std::atomic_load; using std::atomic_store; using std::atomic_exchange;
using std::atomic_compare_exchange_weak; using std::atomic_compare_exchange_strong;
using std::atomic_fetch_add; using std::atomic_fetch_sub;

// <thread>
using std::thread; using std::jthread;
namespace this_thread = std::this_thread;
// <stop_token>
using std::stop_token; using std::stop_source; using std::stop_callback;
using std::nostopstate_t; using std::nostopstate;
// <mutex>
using std::mutex; using std::recursive_mutex; using std::timed_mutex; using std::recursive_timed_mutex;
using std::lock_guard; using std::scoped_lock; using std::unique_lock;
using std::defer_lock_t; using std::defer_lock;
using std::try_to_lock_t; using std::try_to_lock;
using std::adopt_lock_t; using std::adopt_lock;
using std::once_flag; using std::call_once;
using std::lock; using std::try_lock;
// <shared_mutex>
using std::shared_mutex; using std::shared_timed_mutex; using std::shared_lock;
// <condition_variable>
using std::condition_variable; using std::condition_variable_any; using std::cv_status;
using std::notify_all_at_thread_exit;
// <future>
using std::future; using std::shared_future; using std::promise; using std::packaged_task;
using std::async; using std::launch; using std::future_status; using std::future_error; using std::future_errc;
// <semaphore>
using std::counting_semaphore; using std::binary_semaphore;
// <latch>
using std::latch;
// <barrier>
using std::barrier;

// <coroutine>
using std::coroutine_handle; using std::coroutine_traits;
using std::suspend_always; using std::suspend_never;
using std::noop_coroutine; using std::noop_coroutine_handle; using std::noop_coroutine_promise;
// <generator>
using std::generator;

// <random>
using std::random_device; using std::seed_seq; using std::default_random_engine;
using std::linear_congruential_engine; using std::mersenne_twister_engine; using std::subtract_with_carry_engine;
using std::minstd_rand0; using std::minstd_rand; using std::mt19937; using std::mt19937_64;
using std::uniform_int_distribution; using std::uniform_real_distribution;
using std::bernoulli_distribution; using std::binomial_distribution;
using std::geometric_distribution; using std::negative_binomial_distribution;
using std::poisson_distribution; using std::exponential_distribution;
using std::gamma_distribution; using std::weibull_distribution; using std::extreme_value_distribution;
using std::normal_distribution; using std::lognormal_distribution; using std::chi_squared_distribution;
using std::cauchy_distribution; using std::fisher_f_distribution; using std::student_t_distribution;
using std::discrete_distribution; using std::piecewise_constant_distribution; using std::piecewise_linear_distribution;
using std::generate_canonical;

// <ratio>
using std::ratio; using std::ratio_add; using std::ratio_subtract; using std::ratio_multiply; using std::ratio_divide;
using std::ratio_equal; using std::ratio_not_equal;
using std::ratio_less; using std::ratio_less_equal; using std::ratio_greater; using std::ratio_greater_equal;
using std::yocto; using std::zepto; using std::atto; using std::femto; using std::pico;
using std::nano; using std::micro; using std::milli; using std::centi; using std::deci;
using std::deca; using std::hecto; using std::kilo; using std::mega; using std::giga;
using std::tera; using std::peta; using std::exa;

// <valarray>
using std::valarray; using std::slice; using std::gslice;
using std::slice_array; using std::gslice_array; using std::mask_array; using std::indirect_array;

// <limits>
using std::numeric_limits; using std::float_round_style; using std::float_denorm_style;

// <locale>
using std::locale; using std::wstring_convert; using std::wbuffer_convert;
using std::has_facet; using std::use_facet;
using std::ctype; using std::ctype_byname; using std::ctype_base;
using std::codecvt; using std::codecvt_byname;
using std::num_get; using std::num_put; using std::numpunct; using std::numpunct_byname;
using std::collate; using std::collate_byname;
using std::time_get; using std::time_get_byname; using std::time_put; using std::time_put_byname;
using std::time_base;
using std::money_get; using std::money_put; using std::money_base;
using std::moneypunct; using std::moneypunct_byname;
using std::messages; using std::messages_base; using std::messages_byname;

// <filesystem> — namespace std::filesystem

// <initializer_list>
using std::initializer_list;

// <coroutine>, <future>, etc. covered

// <execution>
namespace execution = std::execution;
using std::is_execution_policy;

// <memory_resource>
namespace pmr = std::pmr;
}

// Sub-namespaces of std must be exported explicitly.
export namespace std::ranges {
    using std::ranges::range; using std::ranges::view; using std::ranges::view_interface;
    using std::ranges::borrowed_range; using std::ranges::sized_range;
    using std::ranges::input_range; using std::ranges::forward_range;
    using std::ranges::bidirectional_range; using std::ranges::random_access_range;
    using std::ranges::contiguous_range; using std::ranges::common_range;
    using std::ranges::output_range; using std::ranges::viewable_range;
    using std::ranges::iterator_t; using std::ranges::sentinel_t;
    using std::ranges::range_value_t; using std::ranges::range_reference_t;
    using std::ranges::range_difference_t; using std::ranges::range_size_t;
    using std::ranges::subrange; using std::ranges::subrange_kind;
    using std::ranges::single_view; using std::ranges::iota_view; using std::ranges::empty_view;
    using std::ranges::ref_view; using std::ranges::owning_view; using std::ranges::common_view;
    using std::ranges::reverse_view; using std::ranges::filter_view; using std::ranges::transform_view;
    using std::ranges::take_view; using std::ranges::take_while_view;
    using std::ranges::drop_view; using std::ranges::drop_while_view;
    using std::ranges::join_view; using std::ranges::split_view; using std::ranges::lazy_split_view;
    using std::ranges::elements_view; using std::ranges::keys_view; using std::ranges::values_view;
    using std::ranges::zip_view; using std::ranges::zip_transform_view;
    using std::ranges::adjacent_view; using std::ranges::adjacent_transform_view;
    using std::ranges::chunk_view; using std::ranges::chunk_by_view;
    using std::ranges::slide_view; using std::ranges::stride_view;
    using std::ranges::join_with_view; using std::ranges::cartesian_product_view;
    using std::ranges::enumerate_view; using std::ranges::as_const_view; using std::ranges::as_rvalue_view;
    using std::ranges::repeat_view; using std::ranges::basic_istream_view;
    using std::ranges::dangling; using std::ranges::borrowed_iterator_t; using std::ranges::borrowed_subrange_t;
    using std::ranges::begin; using std::ranges::end; using std::ranges::cbegin; using std::ranges::cend;
    using std::ranges::rbegin; using std::ranges::rend; using std::ranges::crbegin; using std::ranges::crend;
    using std::ranges::size; using std::ranges::ssize; using std::ranges::empty; using std::ranges::data;
    using std::ranges::iter_move; using std::ranges::iter_swap;
    using std::ranges::advance; using std::ranges::distance; using std::ranges::next; using std::ranges::prev;
    using std::ranges::swap;
    // ranges algorithm niebloids
    using std::ranges::find; using std::ranges::find_if; using std::ranges::find_if_not;
    using std::ranges::sort; using std::ranges::stable_sort;
    using std::ranges::for_each; using std::ranges::copy; using std::ranges::count; using std::ranges::count_if;
    using std::ranges::transform; using std::ranges::reverse;
    using std::ranges::min; using std::ranges::max; using std::ranges::minmax;
    using std::ranges::contains; using std::ranges::all_of; using std::ranges::any_of; using std::ranges::none_of;
    using std::ranges::fold_left; using std::ranges::fold_right;
}

export namespace std::views {
    using std::views::all; using std::views::filter; using std::views::transform;
    using std::views::take; using std::views::take_while; using std::views::drop; using std::views::drop_while;
    using std::views::join; using std::views::split; using std::views::lazy_split;
    using std::views::common; using std::views::reverse; using std::views::elements;
    using std::views::keys; using std::views::values; using std::views::enumerate;
    using std::views::zip; using std::views::zip_transform; using std::views::adjacent;
    using std::views::adjacent_transform; using std::views::chunk; using std::views::chunk_by;
    using std::views::slide; using std::views::stride; using std::views::join_with;
    using std::views::cartesian_product; using std::views::as_const; using std::views::as_rvalue;
    using std::views::iota; using std::views::repeat; using std::views::counted; using std::views::single;
}

export namespace std::chrono {
    using std::chrono::duration; using std::chrono::time_point;
    using std::chrono::nanoseconds; using std::chrono::microseconds; using std::chrono::milliseconds;
    using std::chrono::seconds; using std::chrono::minutes; using std::chrono::hours;
    using std::chrono::days; using std::chrono::weeks; using std::chrono::months; using std::chrono::years;
    using std::chrono::system_clock; using std::chrono::steady_clock; using std::chrono::high_resolution_clock;
    using std::chrono::file_clock; using std::chrono::utc_clock; using std::chrono::tai_clock; using std::chrono::gps_clock;
    using std::chrono::sys_time; using std::chrono::sys_seconds; using std::chrono::sys_days;
    using std::chrono::utc_time; using std::chrono::tai_time; using std::chrono::gps_time;
    using std::chrono::file_time; using std::chrono::local_time;
    using std::chrono::day; using std::chrono::month; using std::chrono::year;
    using std::chrono::weekday; using std::chrono::weekday_indexed; using std::chrono::weekday_last;
    using std::chrono::month_day; using std::chrono::month_day_last;
    using std::chrono::month_weekday; using std::chrono::month_weekday_last;
    using std::chrono::year_month; using std::chrono::year_month_day; using std::chrono::year_month_day_last;
    using std::chrono::year_month_weekday; using std::chrono::year_month_weekday_last;
    using std::chrono::hh_mm_ss; using std::chrono::time_zone; using std::chrono::time_zone_link;
    using std::chrono::tzdb; using std::chrono::tzdb_list; using std::chrono::leap_second;
    using std::chrono::sys_info; using std::chrono::local_info; using std::chrono::choose;
    using std::chrono::current_zone; using std::chrono::locate_zone; using std::chrono::get_tzdb; using std::chrono::reload_tzdb;
    using std::chrono::ambiguous_local_time; using std::chrono::nonexistent_local_time;
    using std::chrono::duration_cast; using std::chrono::time_point_cast;
    using std::chrono::floor; using std::chrono::ceil; using std::chrono::round; using std::chrono::abs;
    using std::chrono::treat_as_floating_point; using std::chrono::duration_values;
    using std::chrono::January; using std::chrono::February; using std::chrono::March;
    using std::chrono::April; using std::chrono::May; using std::chrono::June;
    using std::chrono::July; using std::chrono::August; using std::chrono::September;
    using std::chrono::October; using std::chrono::November; using std::chrono::December;
    using std::chrono::Sunday; using std::chrono::Monday; using std::chrono::Tuesday;
    using std::chrono::Wednesday; using std::chrono::Thursday; using std::chrono::Friday; using std::chrono::Saturday;
    using std::chrono::last; using std::chrono::last_spec;
    namespace chrono_literals = std::chrono::literals::chrono_literals;
}

export namespace std::filesystem {
    using std::filesystem::path; using std::filesystem::filesystem_error;
    using std::filesystem::directory_entry; using std::filesystem::directory_iterator;
    using std::filesystem::recursive_directory_iterator;
    using std::filesystem::file_status; using std::filesystem::space_info;
    using std::filesystem::file_type; using std::filesystem::perms; using std::filesystem::perm_options;
    using std::filesystem::copy_options; using std::filesystem::directory_options;
    using std::filesystem::file_time_type;
    using std::filesystem::absolute; using std::filesystem::canonical; using std::filesystem::weakly_canonical;
    using std::filesystem::relative; using std::filesystem::proximate;
    using std::filesystem::copy; using std::filesystem::copy_file; using std::filesystem::copy_symlink;
    using std::filesystem::create_directories; using std::filesystem::create_directory;
    using std::filesystem::create_hard_link; using std::filesystem::create_symlink; using std::filesystem::create_directory_symlink;
    using std::filesystem::current_path; using std::filesystem::exists; using std::filesystem::equivalent;
    using std::filesystem::file_size; using std::filesystem::hard_link_count;
    using std::filesystem::is_block_file; using std::filesystem::is_character_file;
    using std::filesystem::is_directory; using std::filesystem::is_empty;
    using std::filesystem::is_fifo; using std::filesystem::is_other;
    using std::filesystem::is_regular_file; using std::filesystem::is_socket; using std::filesystem::is_symlink;
    using std::filesystem::last_write_time; using std::filesystem::permissions; using std::filesystem::read_symlink;
    using std::filesystem::remove; using std::filesystem::remove_all; using std::filesystem::rename;
    using std::filesystem::resize_file; using std::filesystem::space; using std::filesystem::status;
    using std::filesystem::symlink_status; using std::filesystem::temp_directory_path;
    using std::filesystem::status_known; using std::filesystem::hash_value;
}

export namespace std::pmr {
    using std::pmr::memory_resource; using std::pmr::polymorphic_allocator;
    using std::pmr::pool_options; using std::pmr::synchronized_pool_resource;
    using std::pmr::unsynchronized_pool_resource; using std::pmr::monotonic_buffer_resource;
    using std::pmr::new_delete_resource; using std::pmr::null_memory_resource;
    using std::pmr::set_default_resource; using std::pmr::get_default_resource;
    using std::pmr::vector; using std::pmr::string; using std::pmr::wstring;
    using std::pmr::map; using std::pmr::set; using std::pmr::unordered_map; using std::pmr::unordered_set;
    using std::pmr::list; using std::pmr::deque; using std::pmr::forward_list;
}

export namespace std::numbers {
    using std::numbers::e_v; using std::numbers::log2e_v; using std::numbers::log10e_v;
    using std::numbers::pi_v; using std::numbers::inv_pi_v; using std::numbers::inv_sqrtpi_v;
    using std::numbers::ln2_v; using std::numbers::ln10_v;
    using std::numbers::sqrt2_v; using std::numbers::sqrt3_v; using std::numbers::inv_sqrt3_v;
    using std::numbers::egamma_v; using std::numbers::phi_v;
    using std::numbers::e; using std::numbers::log2e; using std::numbers::log10e;
    using std::numbers::pi; using std::numbers::inv_pi; using std::numbers::inv_sqrtpi;
    using std::numbers::ln2; using std::numbers::ln10;
    using std::numbers::sqrt2; using std::numbers::sqrt3; using std::numbers::inv_sqrt3;
    using std::numbers::egamma; using std::numbers::phi;
}

export namespace std::execution {
    using std::execution::sequenced_policy; using std::execution::parallel_policy;
    using std::execution::parallel_unsequenced_policy; using std::execution::unsequenced_policy;
    using std::execution::seq; using std::execution::par; using std::execution::par_unseq; using std::execution::unseq;
}

export namespace std::regex_constants {
    using std::regex_constants::syntax_option_type; using std::regex_constants::match_flag_type;
    using std::regex_constants::error_type;
    using std::regex_constants::icase; using std::regex_constants::nosubs; using std::regex_constants::optimize;
    using std::regex_constants::collate; using std::regex_constants::ECMAScript;
    using std::regex_constants::basic; using std::regex_constants::extended;
    using std::regex_constants::awk; using std::regex_constants::grep; using std::regex_constants::egrep;
    using std::regex_constants::match_default; using std::regex_constants::match_not_bol;
    using std::regex_constants::match_not_eol;
}

// Inline namespace literals — exported as part of namespace std
export namespace std::literals {
    inline namespace string_literals {
        using std::literals::string_literals::operator""s;
    }
    inline namespace string_view_literals {
        using std::literals::string_view_literals::operator""sv;
    }
    inline namespace chrono_literals {
        using std::literals::chrono_literals::operator""h;
        using std::literals::chrono_literals::operator""min;
        using std::literals::chrono_literals::operator""s;
        using std::literals::chrono_literals::operator""ms;
        using std::literals::chrono_literals::operator""us;
        using std::literals::chrono_literals::operator""ns;
        using std::literals::chrono_literals::operator""d;
        using std::literals::chrono_literals::operator""y;
    }
    inline namespace complex_literals {
        using std::literals::complex_literals::operator""i;
        using std::literals::complex_literals::operator""if;
        using std::literals::complex_literals::operator""il;
    }
}

#ifdef CPPLET26
export namespace std {
    // <debugging>
    using std::breakpoint;
    using std::breakpoint_if_debugging;
    using std::is_debugger_present;
    // <hazard_pointer>
    using std::hazard_pointer;
    using std::hazard_pointer_obj_base;
    using std::hazard_pointer_domain;
    using std::hazard_pointer_default_domain;
    using std::hazard_pointer_clean_up;
    using std::make_hazard_pointer;
    // <rcu>
    using std::rcu_obj_base;
    using std::rcu_domain;
    using std::rcu_default_domain;
    using std::rcu_synchronize;
    using std::rcu_barrier;
    using std::rcu_retire;
    // <inplace_vector>
    using std::inplace_vector;
    // <text_encoding>
    using std::text_encoding;
    // <string> P3094
    using std::basic_fixed_string;
    using std::fixed_string; using std::u8fixed_string; using std::u16fixed_string; using std::u32fixed_string; using std::wfixed_string;
    // <random> P1932
    using std::philox_engine;
    using std::philox4x32;
    using std::philox4x64;
    // <mdspan> padded layouts
    using std::layout_left_padded;
    using std::layout_right_padded;
    // <type_traits>
    using std::is_within_lifetime;
    using std::is_virtual_base_of;
    using std::is_virtual_base_of_v;
    using std::reference_constructs_from_temporary;
    using std::reference_constructs_from_temporary_v;
    using std::reference_converts_from_temporary;
    using std::reference_converts_from_temporary_v;
    using std::is_trivially_relocatable;
    using std::is_trivially_relocatable_v;
    using std::is_replaceable;
    using std::is_replaceable_v;
    // <numeric>
    using std::add_sat;
    using std::sub_sat;
    using std::mul_sat;
    using std::div_sat;
    using std::saturate_cast;
    // <functional>
    using std::function_ref;
    using std::copyable_function;
    using std::nontype;
    using std::nontype_t;
    // <memory>
    using std::indirect;
    using std::polymorphic;
    // <format>
    using std::runtime_format;
    using std::runtime_format_string;
    using std::wruntime_format_string;
}

export namespace std::ranges {
    using std::ranges::concat_view;
    using std::ranges::cache_latest_view;
    using std::ranges::to_input_view;
    using std::ranges::generate_random;
}
export namespace std::views {
    using std::views::concat;
    using std::views::cache_latest;
    using std::views::to_input;
}
export namespace std::execution {
    using std::execution::forwarding_query; using std::execution::forwarding_query_t;
    using std::execution::get_allocator; using std::execution::get_allocator_t;
    using std::execution::get_stop_token; using std::execution::get_stop_token_t;
    using std::execution::get_env; using std::execution::get_env_t;
    using std::execution::empty_env;
    using std::execution::completion_signatures;
    using std::execution::get_completion_signatures; using std::execution::get_completion_signatures_t;
    using std::execution::set_value; using std::execution::set_value_t;
    using std::execution::set_error; using std::execution::set_error_t;
    using std::execution::set_stopped; using std::execution::set_stopped_t;
    using std::execution::connect; using std::execution::connect_t;
    using std::execution::start; using std::execution::start_t;
    using std::execution::schedule; using std::execution::schedule_t;
    using std::execution::get_scheduler; using std::execution::get_scheduler_t;
    using std::execution::get_delegation_scheduler;
    using std::execution::get_domain;
    using std::execution::scheduler;
    using std::execution::receiver;
    using std::execution::receiver_of;
    using std::execution::sender;
    using std::execution::sender_in;
    using std::execution::sender_to;
    using std::execution::operation_state;
    using std::execution::just;
    using std::execution::just_error;
    using std::execution::just_stopped;
    using std::execution::then;
    using std::execution::upon_error;
    using std::execution::upon_stopped;
    using std::execution::let_value;
    using std::execution::let_error;
    using std::execution::let_stopped;
    using std::execution::bulk;
    using std::execution::split;
    using std::execution::when_all;
    using std::execution::when_all_with_variant;
    using std::execution::into_variant;
    using std::execution::stopped_as_optional;
    using std::execution::stopped_as_error;
    using std::execution::on;
    using std::execution::continues_on;
    using std::execution::schedule_from;
    using std::execution::starts_on;
    using std::execution::read_env;
    using std::execution::sync_wait;
    using std::execution::sync_wait_with_variant;
    using std::execution::run_loop;
    using std::execution::inline_scheduler;
    using std::execution::sender_adaptor_closure;
    using std::execution::execute; using std::execution::execute_t;
    using std::execution::system_context;
    using std::execution::system_scheduler;
    using std::execution::counting_scope;
    using std::execution::simple_counting_scope;
    using std::execution::write_env; using std::execution::write_env_t;
    using std::execution::unstoppable; using std::execution::unstoppable_t;
}

export namespace std::meta {
    using std::meta::info;
    using std::meta::reflect_invoke;
    using std::meta::reflect_value;
    using std::meta::reflect_object;
    using std::meta::reflect_function;
    using std::meta::extract;
    using std::meta::name_of;
    using std::meta::qualified_name_of;
    using std::meta::display_name_of;
    using std::meta::u8name_of;
    using std::meta::has_identifier;
    using std::meta::identifier_of;
    using std::meta::parent_of;
    using std::meta::type_of;
    using std::meta::object_of;
    using std::meta::value_of;
    using std::meta::template_of;
    using std::meta::template_arguments_of;
    using std::meta::members_of;
    using std::meta::bases_of;
    using std::meta::static_data_members_of;
    using std::meta::nonstatic_data_members_of;
    using std::meta::subobjects_of;
    using std::meta::enumerators_of;
    using std::meta::substitute;
    using std::meta::data_member_options;
    using std::meta::data_member_spec;
    using std::meta::define_aggregate;
    using std::meta::access_context;
    using std::meta::is_inline;
    using std::meta::is_constexpr;
    using std::meta::is_consteval;
    using std::meta::is_constinit;
    using std::meta::is_template_specialization;
    using std::meta::is_partial_specialization;
    using std::meta::has_default_argument;
    using std::meta::is_lvalue;
    using std::meta::is_xvalue;
    using std::meta::is_prvalue;
    using std::meta::dealias;
    using std::meta::return_type_of;
    using std::meta::parameters_of;
    using std::meta::template_parameters_of;
    using std::meta::reflect_constant_array;
    using std::meta::reflect_constant_string;
    using std::meta::annotations_of;
    using std::meta::annotation_of_type;
    using std::meta::attributes_of;
}

export namespace std::linalg {
    using std::linalg::upper_triangle; using std::linalg::lower_triangle;
    using std::linalg::implicit_unit_diagonal; using std::linalg::explicit_diagonal;
    using std::linalg::column_major; using std::linalg::row_major;
    using std::linalg::scale; using std::linalg::copy; using std::linalg::add;
    using std::linalg::dot; using std::linalg::dotc;
    using std::linalg::vector_two_norm; using std::linalg::vector_abs_sum;
    using std::linalg::matrix_frob_norm; using std::linalg::matrix_one_norm; using std::linalg::matrix_inf_norm;
    using std::linalg::matrix_vector_product; using std::linalg::matrix_product;
    using std::linalg::scaled; using std::linalg::conjugated; using std::linalg::transposed; using std::linalg::conjugate_transposed;
}

// <simd>
export namespace std {
    using std::basic_simd;
    using std::basic_simd_mask;
    using std::simd;
    using std::simd_mask;
    using std::element_aligned;
    using std::vector_aligned;
    using std::overaligned;
}
#endif
