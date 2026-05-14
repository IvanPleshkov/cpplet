# Function bodies to implement

All function stubs in `std/` currently use `{ throw 0; }` as a placeholder body.
This document lists every signature that needs a real implementation, grouped by header.

Two lists per header:
- **Templates**: must remain in the header (function templates, methods of class templates, inline/constexpr).
- **Non-templates**: can be moved to a `.cpp` file at link time.

Totals: **4325** templates, **1331** non-templates, **5656** total.

---

## `<algorithm>`

Templates: 299 · non-templates: 0

### Templates

- `template<class InputIt, class T> constexpr InputIt find(InputIt, InputIt, const T&)`
- `template<class InputIt, class UnaryPredicate> constexpr InputIt find_if(InputIt, InputIt, UnaryPredicate)`
- `template<class InputIt, class UnaryPredicate> constexpr InputIt find_if_not(InputIt, InputIt, UnaryPredicate)`
- `template<class ForwardIt1, class ForwardIt2> constexpr ForwardIt1 find_end(ForwardIt1, ForwardIt1, ForwardIt2, ForwardIt2)`
- `template<class ForwardIt1, class ForwardIt2, class BinaryPred> constexpr ForwardIt1 find_end(ForwardIt1, ForwardIt1, ForwardIt2, ForwardIt2, BinaryPred)`
- `template<class InputIt, class ForwardIt> constexpr InputIt find_first_of(InputIt, InputIt, ForwardIt, ForwardIt)`
- `template<class InputIt, class ForwardIt, class BinaryPred> constexpr InputIt find_first_of(InputIt, InputIt, ForwardIt, ForwardIt, BinaryPred)`
- `template<class ForwardIt> constexpr ForwardIt adjacent_find(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class BinaryPredicate> constexpr ForwardIt adjacent_find(ForwardIt, ForwardIt, BinaryPredicate)`
- `template<class InputIt, class T> constexpr typename iterator_traits<InputIt>::difference_type count(InputIt, InputIt, const T&)`
- `template<class InputIt, class UnaryPredicate> constexpr typename iterator_traits<InputIt>::difference_type count_if(InputIt, InputIt, UnaryPredicate)`
- `template<class InputIt1, class InputIt2> constexpr pair<InputIt1, InputIt2> mismatch(InputIt1, InputIt1, InputIt2)`
- `template<class InputIt1, class InputIt2, class BinaryPredicate> constexpr pair<InputIt1, InputIt2> mismatch(InputIt1, InputIt1, InputIt2, BinaryPredicate)`
- `template<class InputIt1, class InputIt2> constexpr pair<InputIt1, InputIt2> mismatch(InputIt1, InputIt1, InputIt2, InputIt2)`
- `template<class InputIt1, class InputIt2, class BinaryPredicate> constexpr pair<InputIt1, InputIt2> mismatch(InputIt1, InputIt1, InputIt2, InputIt2, BinaryPredicate)`
- `template<class InputIt1, class InputIt2> constexpr bool equal(InputIt1, InputIt1, InputIt2)`
- `template<class InputIt1, class InputIt2, class BinaryPredicate> constexpr bool equal(InputIt1, InputIt1, InputIt2, BinaryPredicate)`
- `template<class InputIt1, class InputIt2> constexpr bool equal(InputIt1, InputIt1, InputIt2, InputIt2)`
- `template<class InputIt1, class InputIt2, class BinaryPredicate> constexpr bool equal(InputIt1, InputIt1, InputIt2, InputIt2, BinaryPredicate)`
- `template<class ForwardIt1, class ForwardIt2> constexpr ForwardIt1 search(ForwardIt1, ForwardIt1, ForwardIt2, ForwardIt2)`
- `template<class ForwardIt1, class ForwardIt2, class BinaryPredicate> constexpr ForwardIt1 search(ForwardIt1, ForwardIt1, ForwardIt2, ForwardIt2, BinaryPredicate)`
- `template<class ForwardIt, class Searcher> constexpr ForwardIt search(ForwardIt, ForwardIt, const Searcher&)`
- `template<class ForwardIt, class Size, class T> constexpr ForwardIt search_n(ForwardIt, ForwardIt, Size, const T&)`
- `template<class ForwardIt, class Size, class T, class BinaryPredicate> constexpr ForwardIt search_n(ForwardIt, ForwardIt, Size, const T&, BinaryPredicate)`
- `template<class InputIt, class UnaryFunction> constexpr UnaryFunction for_each(InputIt, InputIt, UnaryFunction)`
- `template<class InputIt, class Size, class UnaryFunction> constexpr InputIt for_each_n(InputIt, Size, UnaryFunction)`
- `template<class InputIt, class OutputIt> constexpr OutputIt copy(InputIt, InputIt, OutputIt)`
- `template<class InputIt, class Size, class OutputIt> constexpr OutputIt copy_n(InputIt, Size, OutputIt)`
- `template<class InputIt, class OutputIt, class UnaryPredicate> constexpr OutputIt copy_if(InputIt, InputIt, OutputIt, UnaryPredicate)`
- `template<class BidirIt1, class BidirIt2> constexpr BidirIt2 copy_backward(BidirIt1, BidirIt1, BidirIt2)`
- `template<class InputIt, class OutputIt> constexpr OutputIt move(InputIt, InputIt, OutputIt)`
- `template<class BidirIt1, class BidirIt2> constexpr BidirIt2 move_backward(BidirIt1, BidirIt1, BidirIt2)`
- `template<class ForwardIt, class T> constexpr void fill(ForwardIt, ForwardIt, const T&)`
- `template<class OutputIt, class Size, class T> constexpr OutputIt fill_n(OutputIt, Size, const T&)`
- `template<class ForwardIt, class Generator> constexpr void generate(ForwardIt, ForwardIt, Generator)`
- `template<class OutputIt, class Size, class Generator> constexpr OutputIt generate_n(OutputIt, Size, Generator)`
- `template<class InputIt, class OutputIt, class UnaryOperation> constexpr OutputIt transform(InputIt, InputIt, OutputIt, UnaryOperation)`
- `template<class InputIt1, class InputIt2, class OutputIt, class BinaryOperation> constexpr OutputIt transform(InputIt1, InputIt1, InputIt2, OutputIt, BinaryOperation)`
- `template<class ForwardIt, class T> constexpr void replace(ForwardIt, ForwardIt, const T&, const T&)`
- `template<class ForwardIt, class UnaryPredicate, class T> constexpr void replace_if(ForwardIt, ForwardIt, UnaryPredicate, const T&)`
- `template<class InputIt, class OutputIt, class T> constexpr OutputIt replace_copy(InputIt, InputIt, OutputIt, const T&, const T&)`
- `template<class InputIt, class OutputIt, class UnaryPredicate, class T> constexpr OutputIt replace_copy_if(InputIt, InputIt, OutputIt, UnaryPredicate, const T&)`
- `template<class ForwardIt, class T> constexpr ForwardIt remove(ForwardIt, ForwardIt, const T&)`
- `template<class ForwardIt, class UnaryPredicate> constexpr ForwardIt remove_if(ForwardIt, ForwardIt, UnaryPredicate)`
- `template<class InputIt, class OutputIt, class T> constexpr OutputIt remove_copy(InputIt, InputIt, OutputIt, const T&)`
- `template<class InputIt, class OutputIt, class UnaryPredicate> constexpr OutputIt remove_copy_if(InputIt, InputIt, OutputIt, UnaryPredicate)`
- `constexpr ForwardIt2 swap_ranges(ForwardIt1 first1, ForwardIt1 last1, ForwardIt2 first2)`
- `constexpr auto lexicographical_compare_three_way(InputIt1, InputIt1, InputIt2, InputIt2)`
- `constexpr auto lexicographical_compare_three_way(InputIt1, InputIt1, InputIt2, InputIt2, Cmp)`
- `constexpr RandomIt partial_sort_copy(InputIt, InputIt, RandomIt, RandomIt)`
- `template<class ForwardIt> constexpr ForwardIt unique(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class BinaryPredicate> constexpr ForwardIt unique(ForwardIt, ForwardIt, BinaryPredicate)`
- `template<class InputIt, class OutputIt> constexpr OutputIt unique_copy(InputIt, InputIt, OutputIt)`
- `template<class BidirIt> constexpr void reverse(BidirIt, BidirIt)`
- `template<class BidirIt, class OutputIt> constexpr OutputIt reverse_copy(BidirIt, BidirIt, OutputIt)`
- `template<class ForwardIt> constexpr ForwardIt rotate(ForwardIt, ForwardIt, ForwardIt)`
- `template<class ForwardIt, class OutputIt> constexpr OutputIt rotate_copy(ForwardIt, ForwardIt, ForwardIt, OutputIt)`
- `template<class ForwardIt> constexpr ForwardIt shift_left(ForwardIt, ForwardIt, typename iterator_traits<ForwardIt>::difference_type)`
- `template<class ForwardIt> constexpr ForwardIt shift_right(ForwardIt, ForwardIt, typename iterator_traits<ForwardIt>::difference_type)`
- `template<class RandomIt, class URBG> void shuffle(RandomIt, RandomIt, URBG&&)`
- `template<class PopulationIt, class SampleIt, class Distance, class URBG> SampleIt sample(PopulationIt, PopulationIt, SampleIt, Distance, URBG&&)`
- `template<class InputIt, class UnaryPredicate> constexpr bool is_partitioned(InputIt, InputIt, UnaryPredicate)`
- `template<class ForwardIt, class UnaryPredicate> constexpr ForwardIt partition(ForwardIt, ForwardIt, UnaryPredicate)`
- `template<class InputIt, class OutputIt1, class OutputIt2, class UnaryPredicate> constexpr pair<OutputIt1, OutputIt2> partition_copy(InputIt, InputIt, OutputIt1, OutputIt2, UnaryPredicate)`
- `template<class ForwardIt, class UnaryPredicate> constexpr ForwardIt stable_partition(ForwardIt, ForwardIt, UnaryPredicate)`
- `template<class ForwardIt, class UnaryPredicate> constexpr ForwardIt partition_point(ForwardIt, ForwardIt, UnaryPredicate)`
- `template<class RandomIt> constexpr void sort(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void sort(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr void stable_sort(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void stable_sort(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr void partial_sort(RandomIt, RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void partial_sort(RandomIt, RandomIt, RandomIt, Compare)`
- `template<class InputIt, class RandomIt> constexpr RandomIt partial_sort_copy(InputIt, InputIt, RandomIt, RandomIt)`
- `template<class InputIt, class RandomIt, class Compare> constexpr RandomIt partial_sort_copy(InputIt, InputIt, RandomIt, RandomIt, Compare)`
- `template<class ForwardIt> constexpr bool is_sorted(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class Compare> constexpr bool is_sorted(ForwardIt, ForwardIt, Compare)`
- `template<class ForwardIt> constexpr ForwardIt is_sorted_until(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class Compare> constexpr ForwardIt is_sorted_until(ForwardIt, ForwardIt, Compare)`
- `template<class RandomIt> constexpr void nth_element(RandomIt, RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void nth_element(RandomIt, RandomIt, RandomIt, Compare)`
- `template<class ForwardIt, class T> constexpr ForwardIt lower_bound(ForwardIt, ForwardIt, const T&)`
- `template<class ForwardIt, class T, class Compare> constexpr ForwardIt lower_bound(ForwardIt, ForwardIt, const T&, Compare)`
- `template<class ForwardIt, class T> constexpr ForwardIt upper_bound(ForwardIt, ForwardIt, const T&)`
- `template<class ForwardIt, class T, class Compare> constexpr ForwardIt upper_bound(ForwardIt, ForwardIt, const T&, Compare)`
- `template<class ForwardIt, class T> constexpr pair<ForwardIt, ForwardIt> equal_range(ForwardIt, ForwardIt, const T&)`
- `template<class ForwardIt, class T, class Compare> constexpr pair<ForwardIt, ForwardIt> equal_range(ForwardIt, ForwardIt, const T&, Compare)`
- `template<class ForwardIt, class T> constexpr bool binary_search(ForwardIt, ForwardIt, const T&)`
- `template<class ForwardIt, class T, class Compare> constexpr bool binary_search(ForwardIt, ForwardIt, const T&, Compare)`
- `template<class InputIt1, class InputIt2, class OutputIt> constexpr OutputIt merge(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt)`
- `template<class InputIt1, class InputIt2, class OutputIt, class Compare> constexpr OutputIt merge(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt, Compare)`
- `template<class BidirIt> constexpr void inplace_merge(BidirIt, BidirIt, BidirIt)`
- `template<class BidirIt, class Compare> constexpr void inplace_merge(BidirIt, BidirIt, BidirIt, Compare)`
- `template<class InputIt1, class InputIt2> constexpr bool includes(InputIt1, InputIt1, InputIt2, InputIt2)`
- `template<class InputIt1, class InputIt2, class Compare> constexpr bool includes(InputIt1, InputIt1, InputIt2, InputIt2, Compare)`
- `template<class InputIt1, class InputIt2, class OutputIt> constexpr OutputIt set_union(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt)`
- `template<class InputIt1, class InputIt2, class OutputIt, class Compare> constexpr OutputIt set_union(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt, Compare)`
- `template<class InputIt1, class InputIt2, class OutputIt> constexpr OutputIt set_intersection(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt)`
- `template<class InputIt1, class InputIt2, class OutputIt, class Compare> constexpr OutputIt set_intersection(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt, Compare)`
- `template<class InputIt1, class InputIt2, class OutputIt> constexpr OutputIt set_difference(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt)`
- `template<class InputIt1, class InputIt2, class OutputIt, class Compare> constexpr OutputIt set_difference(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt, Compare)`
- `template<class InputIt1, class InputIt2, class OutputIt> constexpr OutputIt set_symmetric_difference(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt)`
- `template<class InputIt1, class InputIt2, class OutputIt, class Compare> constexpr OutputIt set_symmetric_difference(InputIt1, InputIt1, InputIt2, InputIt2, OutputIt, Compare)`
- `template<class RandomIt> constexpr void push_heap(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void push_heap(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr void pop_heap(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void pop_heap(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr void make_heap(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void make_heap(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr void sort_heap(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr void sort_heap(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr bool is_heap(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr bool is_heap(RandomIt, RandomIt, Compare)`
- `template<class RandomIt> constexpr RandomIt is_heap_until(RandomIt, RandomIt)`
- `template<class RandomIt, class Compare> constexpr RandomIt is_heap_until(RandomIt, RandomIt, Compare)`
- `template<class T, class Compare> constexpr const T& min(const T& a, const T& b, Compare)`
- `template<class T> constexpr T min(initializer_list<T>)`
- `template<class T, class Compare> constexpr const T& max(const T& a, const T& b, Compare)`
- `template<class T> constexpr T max(initializer_list<T>)`
- `template<class T> constexpr pair<const T&, const T&> minmax(const T& a, const T& b)`
- `template<class T, class Compare> constexpr pair<const T&, const T&> minmax(const T&, const T&, Compare)`
- `template<class T> constexpr pair<T, T> minmax(initializer_list<T>)`
- `template<class T, class Compare> constexpr pair<T, T> minmax(initializer_list<T>, Compare)`
- `template<class ForwardIt> constexpr ForwardIt min_element(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class Compare> constexpr ForwardIt min_element(ForwardIt, ForwardIt, Compare)`
- `template<class ForwardIt> constexpr ForwardIt max_element(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class Compare> constexpr ForwardIt max_element(ForwardIt, ForwardIt, Compare)`
- `template<class ForwardIt> constexpr pair<ForwardIt, ForwardIt> minmax_element(ForwardIt, ForwardIt)`
- `template<class ForwardIt, class Compare> constexpr pair<ForwardIt, ForwardIt> minmax_element(ForwardIt, ForwardIt, Compare)`
- `template<class T, class Compare> constexpr T min(initializer_list<T>, Compare)`
- `template<class T, class Compare> constexpr T max(initializer_list<T>, Compare)`
- `template<class T, class Compare> constexpr const T& clamp(const T& v, const T& lo, const T& hi, Compare)`
- `template<class InputIt1, class InputIt2> constexpr bool lexicographical_compare(InputIt1, InputIt1, InputIt2, InputIt2)`
- `template<class InputIt1, class InputIt2, class Compare> constexpr bool lexicographical_compare(InputIt1, InputIt1, InputIt2, InputIt2, Compare)`
- `template<class BidirIt> constexpr bool next_permutation(BidirIt, BidirIt)`
- `template<class BidirIt, class Compare> constexpr bool next_permutation(BidirIt, BidirIt, Compare)`
- `template<class BidirIt> constexpr bool prev_permutation(BidirIt, BidirIt)`
- `template<class BidirIt, class Compare> constexpr bool prev_permutation(BidirIt, BidirIt, Compare)`
- `template<class ForwardIt1, class ForwardIt2> constexpr bool is_permutation(ForwardIt1, ForwardIt1, ForwardIt2)`
- `template<class ForwardIt1, class ForwardIt2, class BinaryPredicate> constexpr bool is_permutation(ForwardIt1, ForwardIt1, ForwardIt2, BinaryPredicate)`
- `template<class ForwardIt1, class ForwardIt2> constexpr bool is_permutation(ForwardIt1, ForwardIt1, ForwardIt2, ForwardIt2)`
- `template<class ForwardIt1, class ForwardIt2, class BinaryPredicate> constexpr bool is_permutation(ForwardIt1, ForwardIt1, ForwardIt2, ForwardIt2, BinaryPredicate)`
- `template<class ForwardIt, class BinaryPredicate> constexpr ForwardIt unique_copy(ForwardIt, ForwardIt, BinaryPredicate)`
- `template<class InputIt, class OutputIt, class BinaryPredicate> constexpr OutputIt unique_copy(InputIt, InputIt, OutputIt, BinaryPredicate)`
- `template<class InputIt, class UnaryPredicate> constexpr bool all_of(InputIt, InputIt, UnaryPredicate)`
- `template<class InputIt, class UnaryPredicate> constexpr bool any_of(InputIt, InputIt, UnaryPredicate)`
- `template<class InputIt, class UnaryPredicate> constexpr bool none_of(InputIt, InputIt, UnaryPredicate)`
- `template<class ForwardIt1, class ForwardIt2> constexpr bool is_permutation(ForwardIt1, ForwardIt1, ForwardIt2)`
- `template<class ExPo, class FwdIt, class T> void fill(ExPo&&, FwdIt, FwdIt, const T&)`
- `template<class ExPo, class FwdIt> FwdIt unique(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt> void sort(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt> void stable_sort(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt, class UnaryOp> void for_each(ExPo&&, FwdIt, FwdIt, UnaryOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2> FwdIt2 copy(ExPo&&, FwdIt1, FwdIt1, FwdIt2)`
- `template<class ExPo, class FwdIt1, class FwdIt2> FwdIt2 copy_if(ExPo&&, FwdIt1, FwdIt1, FwdIt2, auto)`
- `template<class ExPo, class FwdIt1, class FwdIt2> FwdIt2 move(ExPo&&, FwdIt1, FwdIt1, FwdIt2)`
- `template<class ExPo, class FwdIt, class T> typename iterator_traits<FwdIt>::difference_type count(ExPo&&, FwdIt, FwdIt, const T&)`
- `template<class ExPo, class FwdIt, class UnaryPred> typename iterator_traits<FwdIt>::difference_type count_if(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class UnaryOp> FwdIt2 transform(ExPo&&, FwdIt1, FwdIt1, FwdIt2, UnaryOp)`
- `template<class ExPo, class FwdIt, class T> FwdIt find(ExPo&&, FwdIt, FwdIt, const T&)`
- `template<class ExPo, class FwdIt, class UnaryPred> FwdIt find_if(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt, class UnaryPred> bool all_of(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt, class UnaryPred> bool any_of(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt, class UnaryPred> bool none_of(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt1, class FwdIt2> bool equal(ExPo&&, FwdIt1, FwdIt1, FwdIt2)`
- `template<class ExPo, class FwdIt, class T> FwdIt remove(ExPo&&, FwdIt, FwdIt, const T&)`
- `template<class ExPo, class FwdIt, class UnaryPred> FwdIt remove_if(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt> void reverse(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt> FwdIt rotate(ExPo&&, FwdIt, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt, class T> void replace(ExPo&&, FwdIt, FwdIt, const T&, const T&)`
- `template<class ExPo, class FwdIt> FwdIt min_element(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt> FwdIt max_element(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt> pair<FwdIt, FwdIt> minmax_element(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt, class T> FwdIt lower_bound(ExPo&&, FwdIt, FwdIt, const T&)`
- `template<class ExPo, class FwdIt, class UnaryPred> bool is_partitioned(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt, class UnaryPred> FwdIt partition(ExPo&&, FwdIt, FwdIt, UnaryPred)`
- `template<class ExPo, class FwdIt, class Gen> void generate(ExPo&&, FwdIt, FwdIt, Gen)`
- `template<class ExPo, class FwdIt> bool is_sorted(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt1, class FwdIt2> pair<FwdIt1, FwdIt2> mismatch(ExPo&&, FwdIt1, FwdIt1, FwdIt2)`
- `template<class ExPo, class FwdIt1, class FwdIt2> FwdIt1 search(ExPo&&, FwdIt1, FwdIt1, FwdIt2, FwdIt2)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class FwdIt3> FwdIt3 merge(ExPo&&, FwdIt1, FwdIt1, FwdIt2, FwdIt2, FwdIt3)`
- `template<class InputIt> constexpr bool contains(InputIt, InputIt, const auto&)`
- `template<class InputIt> constexpr bool contains_subrange(InputIt, InputIt, InputIt, InputIt)`
- `template<class InputIt, class T> constexpr InputIt find_last(InputIt, InputIt, const T&)`
- `template<class InputIt, class T> constexpr InputIt find_last_if(InputIt, InputIt, const T&)`
- `template<class InputIt1, class InputIt2> constexpr bool starts_with(InputIt1, InputIt1, InputIt2, InputIt2)`
- `template<class InputIt1, class InputIt2> constexpr bool ends_with(InputIt1, InputIt1, InputIt2, InputIt2)`
- `template<class InputIt, class T> constexpr T fold_left(InputIt, InputIt, T, auto)`
- `template<class InputIt, class T> constexpr T fold_right(InputIt, InputIt, T, auto)`
- `template<class InputIt> constexpr auto fold_left_first(InputIt, InputIt, auto)`
- `template<class InputIt> constexpr auto fold_right_last(InputIt, InputIt, auto)`
- `struct __find_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_if_not_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_last_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_last_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_last_if_not_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_end_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __find_first_of_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __adjacent_find_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __sort_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __stable_sort_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __partial_sort_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __is_sorted_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __is_sorted_until_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __nth_element_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __for_each_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __for_each_n_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __copy_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __copy_n_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __copy_backward_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __move_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __move_backward_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __count_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __count_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fill_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fill_n_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __generate_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __generate_n_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __min_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __max_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __minmax_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __min_element_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __max_element_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __minmax_element_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __clamp_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __equal_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __all_of_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __any_of_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __none_of_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __contains_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __contains_subrange_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __transform_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __reverse_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __reverse_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __rotate_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __rotate_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __remove_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __remove_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __remove_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __remove_copy_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __replace_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __replace_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __replace_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __replace_copy_if_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __unique_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __unique_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __lower_bound_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __upper_bound_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __equal_range_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __binary_search_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __merge_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __inplace_merge_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __includes_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __set_union_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __set_intersection_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __set_difference_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __set_symmetric_difference_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __search_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __search_n_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __starts_with_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __ends_with_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __partition_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __stable_partition_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __is_partitioned_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __partition_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __partition_point_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __push_heap_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __pop_heap_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __make_heap_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __sort_heap_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __is_heap_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __is_heap_until_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __next_permutation_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __prev_permutation_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __is_permutation_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __mismatch_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __shuffle_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __sample_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __shift_left_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __shift_right_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __lexicographical_compare_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fold_left_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fold_right_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fold_left_first_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fold_right_last_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fold_left_with_iter_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __fold_left_first_with_iter_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __iota_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __swap_ranges_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __lexicographical_compare_three_way_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __partial_sort_copy_fn { template<class... A> constexpr auto operator()(A&&...) const { throw 0; } };`
- `struct __construct_at_fn { template<class T, class... A> constexpr T* operator()(T*, A&&...) const { throw 0; } };`
- `constexpr pair<ForwardIt2, ForwardIt2> operator()(ForwardIt2 first, ForwardIt2 last) const`
- `: first_(pat_first), last_(pat_last), hash_(hf), pred_(pred)`
- `pair<RandomIt2, RandomIt2> operator()(RandomIt2 first, RandomIt2 last) const`
- `: first_(pat_first), last_(pat_last), hash_(hf), pred_(pred)`
- `pair<RandomIt2, RandomIt2> operator()(RandomIt2 first, RandomIt2 last) const`
- `constexpr ForwardIt search(ForwardIt first, ForwardIt last, const Searcher& searcher)`

## `<any>`

Templates: 13 · non-templates: 5

### Templates

- `template<class T> any(T&& value)`
- `template<class T, class... Args> explicit any(in_place_type_t<T>, Args&&...)`
- `template<class T, class U, class... Args> explicit any(in_place_type_t<T>, initializer_list<U>, Args&&...)`
- `template<class T> any& operator=(T&& rhs)`
- `template<class T, class... Args> decay_t<T>& emplace(Args&&...)`
- `template<class T, class U, class... Args> decay_t<T>& emplace(initializer_list<U>, Args&&...)`
- `any make_any(Args&&... args)`
- `any make_any(initializer_list<U> il, Args&&... args)`
- `template<class T> T any_cast(const any& operand)`
- `template<class T> T any_cast(any& operand)`
- `template<class T> T any_cast(any&& operand)`
- `template<class T> const T* any_cast(const any* operand) noexcept`
- `template<class T> T* any_cast(any* operand) noexcept`

### Non-templates

- `any(const any& other)`
- `any(any&& other) noexcept`
- `any& operator=(const any& rhs)`
- `any& operator=(any&& rhs) noexcept`
- `const type_info& type() const noexcept`

## `<array>`

Templates: 7 · non-templates: 0

### Templates

- `constexpr reference at(size_type n)`
- `constexpr const_reference at(size_type n) const`
- `constexpr auto operator<=>(const array<T, N>& x, const array<T, N>& y)`
- `constexpr array<remove_cv_t<T>, N> to_array(T (&a)[N])`
- `constexpr array<remove_cv_t<T>, N> to_array(T (&&a)[N])`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const array<T, N>&, FormatContext&) const`

## `<atomic>`

Templates: 141 · non-templates: 6

### Templates

- `bool is_lock_free() const noexcept`
- `bool is_lock_free() const volatile noexcept`
- `void store(T, memory_order = memory_order_seq_cst) noexcept`
- `void store(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T load(memory_order = memory_order_seq_cst) const noexcept`
- `T load(memory_order = memory_order_seq_cst) const volatile noexcept`
- `operator T() const noexcept`
- `operator T() const volatile noexcept`
- `T exchange(T, memory_order = memory_order_seq_cst) noexcept`
- `T exchange(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `bool compare_exchange_weak(T&, T, memory_order, memory_order) noexcept`
- `bool compare_exchange_weak(T&, T, memory_order, memory_order) volatile noexcept`
- `bool compare_exchange_weak(T&, T, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_weak(T&, T, memory_order = memory_order_seq_cst) volatile noexcept`
- `bool compare_exchange_strong(T&, T, memory_order, memory_order) noexcept`
- `bool compare_exchange_strong(T&, T, memory_order, memory_order) volatile noexcept`
- `bool compare_exchange_strong(T&, T, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_strong(T&, T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_add(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_add(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_sub(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_sub(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_and(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_and(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_or(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_or(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_xor(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_xor(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_max(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_max(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `T fetch_min(T, memory_order = memory_order_seq_cst) noexcept`
- `T fetch_min(T, memory_order = memory_order_seq_cst) volatile noexcept`
- `void wait(T, memory_order = memory_order_seq_cst) const noexcept`
- `void wait(T, memory_order = memory_order_seq_cst) const volatile noexcept`
- `void notify_one() noexcept`
- `void notify_one() volatile noexcept`
- `void notify_all() noexcept`
- `void notify_all() volatile noexcept`
- `bool is_lock_free() const noexcept`
- `bool is_lock_free() const volatile noexcept`
- `void store(T*, memory_order = memory_order_seq_cst) noexcept`
- `void store(T*, memory_order = memory_order_seq_cst) volatile noexcept`
- `T* load(memory_order = memory_order_seq_cst) const noexcept`
- `T* load(memory_order = memory_order_seq_cst) const volatile noexcept`
- `operator T*() const noexcept`
- `operator T*() const volatile noexcept`
- `T* exchange(T*, memory_order = memory_order_seq_cst) noexcept`
- `T* exchange(T*, memory_order = memory_order_seq_cst) volatile noexcept`
- `bool compare_exchange_weak(T*&, T*, memory_order, memory_order) noexcept`
- `bool compare_exchange_weak(T*&, T*, memory_order, memory_order) volatile noexcept`
- `bool compare_exchange_weak(T*&, T*, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_weak(T*&, T*, memory_order = memory_order_seq_cst) volatile noexcept`
- `bool compare_exchange_strong(T*&, T*, memory_order, memory_order) noexcept`
- `bool compare_exchange_strong(T*&, T*, memory_order, memory_order) volatile noexcept`
- `bool compare_exchange_strong(T*&, T*, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_strong(T*&, T*, memory_order = memory_order_seq_cst) volatile noexcept`
- `T* fetch_add(ptrdiff_t, memory_order = memory_order_seq_cst) noexcept`
- `T* fetch_add(ptrdiff_t, memory_order = memory_order_seq_cst) volatile noexcept`
- `T* fetch_sub(ptrdiff_t, memory_order = memory_order_seq_cst) noexcept`
- `T* fetch_sub(ptrdiff_t, memory_order = memory_order_seq_cst) volatile noexcept`
- `void wait(T*, memory_order = memory_order_seq_cst) const noexcept`
- `void wait(T*, memory_order = memory_order_seq_cst) const volatile noexcept`
- `void notify_one() noexcept`
- `void notify_one() volatile noexcept`
- `void notify_all() noexcept`
- `void notify_all() volatile noexcept`
- `bool is_lock_free() const noexcept { throw 0; } \`
- `void store(FP, memory_order = memory_order_seq_cst) noexcept { throw 0; } \`
- `FP load(memory_order = memory_order_seq_cst) const noexcept { throw 0; } \`
- `operator FP() const noexcept { throw 0; } \`
- `FP exchange(FP, memory_order = memory_order_seq_cst) noexcept { throw 0; } \`
- `bool compare_exchange_weak(FP&, FP, memory_order, memory_order) noexcept { throw 0; } \`
- `bool compare_exchange_weak(FP&, FP, memory_order = memory_order_seq_cst) noexcept { throw 0; } \`
- `bool compare_exchange_strong(FP&, FP, memory_order, memory_order) noexcept { throw 0; } \`
- `bool compare_exchange_strong(FP&, FP, memory_order = memory_order_seq_cst) noexcept { throw 0; } \`
- `FP fetch_add(FP, memory_order = memory_order_seq_cst) noexcept { throw 0; } \`
- `FP fetch_sub(FP, memory_order = memory_order_seq_cst) noexcept { throw 0; } \`
- `void wait(FP, memory_order = memory_order_seq_cst) const noexcept { throw 0; } \`
- `void notify_one() noexcept { throw 0; } \`
- `void notify_all() noexcept { throw 0; } \`
- `bool is_lock_free() const noexcept`
- `void store(shared_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `shared_ptr<T> load(memory_order = memory_order_seq_cst) const noexcept`
- `operator shared_ptr<T>() const noexcept`
- `shared_ptr<T> exchange(shared_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_weak(shared_ptr<T>&, shared_ptr<T>, memory_order, memory_order) noexcept`
- `bool compare_exchange_weak(shared_ptr<T>&, shared_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_strong(shared_ptr<T>&, shared_ptr<T>, memory_order, memory_order) noexcept`
- `bool compare_exchange_strong(shared_ptr<T>&, shared_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `void wait(shared_ptr<T>, memory_order = memory_order_seq_cst) const noexcept`
- `void notify_one() noexcept`
- `void notify_all() noexcept`
- `bool is_lock_free() const noexcept`
- `void store(weak_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `weak_ptr<T> load(memory_order = memory_order_seq_cst) const noexcept`
- `operator weak_ptr<T>() const noexcept`
- `weak_ptr<T> exchange(weak_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_weak(weak_ptr<T>&, weak_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `bool compare_exchange_strong(weak_ptr<T>&, weak_ptr<T>, memory_order = memory_order_seq_cst) noexcept`
- `void wait(weak_ptr<T>, memory_order = memory_order_seq_cst) const noexcept`
- `void notify_one() noexcept`
- `void notify_all() noexcept`
- `bool is_lock_free() const noexcept`
- `void store(T, memory_order = memory_order_seq_cst) const noexcept`
- `T load(memory_order = memory_order_seq_cst) const noexcept`
- `T exchange(T, memory_order = memory_order_seq_cst) const noexcept`
- `bool compare_exchange_weak(T&, T, memory_order, memory_order) const noexcept`
- `bool compare_exchange_weak(T&, T, memory_order = memory_order_seq_cst) const noexcept`
- `bool compare_exchange_strong(T&, T, memory_order, memory_order) const noexcept`
- `bool compare_exchange_strong(T&, T, memory_order = memory_order_seq_cst) const noexcept`
- `void wait(T, memory_order = memory_order_seq_cst) const noexcept`
- `void notify_one() const noexcept`
- `void notify_all() const noexcept`
- `T fetch_add(T arg, memory_order order = memory_order_seq_cst) const noexcept`
- `T fetch_sub(T arg, memory_order order = memory_order_seq_cst) const noexcept`
- `T operator+=(T arg) const noexcept`
- `T operator-=(T arg) const noexcept`
- `bool is_lock_free() const noexcept`
- `T* load(memory_order = memory_order_seq_cst) const noexcept`
- `void store(T*, memory_order = memory_order_seq_cst) const noexcept`
- `T* exchange(T*, memory_order = memory_order_seq_cst) const noexcept`
- `bool compare_exchange_weak(T*&, T*, memory_order, memory_order) const noexcept`
- `bool compare_exchange_weak(T*&, T*, memory_order = memory_order_seq_cst) const noexcept`
- `bool compare_exchange_strong(T*&, T*, memory_order, memory_order) const noexcept`
- `bool compare_exchange_strong(T*&, T*, memory_order = memory_order_seq_cst) const noexcept`
- `T* fetch_add(difference_type, memory_order = memory_order_seq_cst) const noexcept`
- `T* fetch_sub(difference_type, memory_order = memory_order_seq_cst) const noexcept`
- `void wait(T*, memory_order = memory_order_seq_cst) const noexcept`
- `void notify_one() const noexcept`
- `void notify_all() const noexcept`
- `template<class T> bool atomic_compare_exchange_weak_explicit(atomic<T>* obj, T* expected, T desired, memory_order success, memory_order failure) noexcept`
- `template<class T> bool atomic_compare_exchange_strong_explicit(atomic<T>* obj, T* expected, T desired, memory_order success, memory_order failure) noexcept`
- `template<class T> T atomic_fetch_add_explicit(atomic<T>* obj, T arg, memory_order order) noexcept`
- `template<class T> T atomic_fetch_sub_explicit(atomic<T>* obj, T arg, memory_order order) noexcept`
- `template<class T> T atomic_fetch_and_explicit(atomic<T>* obj, T arg, memory_order order) noexcept`
- `template<class T> T atomic_fetch_or_explicit(atomic<T>* obj, T arg, memory_order order) noexcept`
- `template<class T> T atomic_fetch_xor_explicit(atomic<T>* obj, T arg, memory_order order) noexcept`
- `template<class T> void atomic_wait(const atomic<T>* obj, T old) noexcept`
- `template<class T> void atomic_wait_explicit(const atomic<T>* obj, T old, memory_order) noexcept`
- `template<class T> void atomic_notify_one(atomic<T>* obj) noexcept`
- `template<class T> void atomic_notify_all(atomic<T>* obj) noexcept`

### Non-templates

- `bool test(memory_order = memory_order_seq_cst) const noexcept`
- `bool test_and_set(memory_order = memory_order_seq_cst) noexcept`
- `void clear(memory_order = memory_order_seq_cst) noexcept`
- `void wait(bool, memory_order = memory_order_seq_cst) const noexcept`
- `void notify_one() noexcept`
- `void notify_all() noexcept`

## `<barrier>`

Templates: 4 · non-templates: 0

### Templates

- `[[nodiscard]] arrival_token arrive(ptrdiff_t update = 1)`
- `void wait(arrival_token&&) const`
- `void arrive_and_wait()`
- `void arrive_and_drop()`

## `<bit>`

Templates: 13 · non-templates: 0

### Templates

- `constexpr To bit_cast(const From& from) noexcept`
- `template<class T> constexpr T byteswap(T n) noexcept`
- `template<class T> constexpr bool has_single_bit(T x) noexcept`
- `template<class T> constexpr T bit_ceil(T x)`
- `template<class T> constexpr T bit_floor(T x) noexcept`
- `template<class T> constexpr int bit_width(T x) noexcept`
- `template<class T> [[nodiscard]] constexpr T rotl(T x, int s) noexcept`
- `template<class T> [[nodiscard]] constexpr T rotr(T x, int s) noexcept`
- `template<class T> constexpr int countl_zero(T x) noexcept`
- `template<class T> constexpr int countl_one(T x) noexcept`
- `template<class T> constexpr int countr_zero(T x) noexcept`
- `template<class T> constexpr int countr_one(T x) noexcept`
- `template<class T> constexpr int popcount(T x) noexcept`

## `<bitset>`

Templates: 39 · non-templates: 0

### Templates

- `reference& operator=(bool x) noexcept`
- `reference& operator=(const reference& r) noexcept`
- `bool operator~() const noexcept`
- `operator bool() const noexcept`
- `reference& flip() noexcept`
- `constexpr bitset(unsigned long long val) noexcept`
- `CharT zero = CharT('0'), CharT one = CharT('1'))`
- `explicit bitset(const CharT* str, size_t n = -1, CharT zero = CharT('0'), CharT one = CharT('1'))`
- `constexpr bool operator==(const bitset& rhs) const noexcept`
- `constexpr bitset& operator&=(const bitset& rhs) noexcept`
- `constexpr bitset& operator|=(const bitset& rhs) noexcept`
- `constexpr bitset& operator^=(const bitset& rhs) noexcept`
- `constexpr bitset& operator<<=(size_t pos) noexcept`
- `constexpr bitset& operator>>=(size_t pos) noexcept`
- `constexpr bitset& set() noexcept`
- `constexpr bitset& set(size_t pos, bool val = true)`
- `constexpr bitset& reset() noexcept`
- `constexpr bitset& reset(size_t pos)`
- `constexpr bitset& flip() noexcept`
- `constexpr bitset& flip(size_t pos)`
- `constexpr bitset operator~() const noexcept`
- `constexpr bitset operator<<(size_t pos) const noexcept`
- `constexpr bitset operator>>(size_t pos) const noexcept`
- `constexpr bool operator[](size_t pos) const`
- `constexpr reference operator[](size_t pos)`
- `constexpr bool at(size_t pos) const`
- `constexpr reference at(size_t pos)`
- `constexpr unsigned long to_ulong() const`
- `constexpr unsigned long long to_ullong() const`
- `basic_string<CharT, Traits, Allocator> to_string(CharT zero = CharT('0'), CharT one = CharT('1')) const`
- `constexpr size_t count() const noexcept`
- `constexpr bool test(size_t pos) const`
- `constexpr bool all() const noexcept`
- `constexpr bool any() const noexcept`
- `constexpr bool none() const noexcept`
- `constexpr bitset<N> operator&(const bitset<N>& lhs, const bitset<N>& rhs) noexcept`
- `constexpr bitset<N> operator|(const bitset<N>& lhs, const bitset<N>& rhs) noexcept`
- `constexpr bitset<N> operator^(const bitset<N>& lhs, const bitset<N>& rhs) noexcept`
- `template<size_t N> struct hash<bitset<N>> { size_t operator()(const bitset<N>& b) const noexcept { throw 0; } };`

## `<cassert>`

Templates: 0 · non-templates: 1

### Non-templates

- `#define assert(expression) ((expression) ? (void)0 : throw 0)`

## `<cctype>`

Templates: 0 · non-templates: 14

### Non-templates

- `int isalnum(int ch)`
- `int isalpha(int ch)`
- `int islower(int ch)`
- `int isupper(int ch)`
- `int isdigit(int ch)`
- `int isxdigit(int ch)`
- `int iscntrl(int ch)`
- `int isgraph(int ch)`
- `int isspace(int ch)`
- `int isblank(int ch)`
- `int isprint(int ch)`
- `int ispunct(int ch)`
- `int tolower(int ch)`
- `int toupper(int ch)`

## `<cfenv>`

Templates: 0 · non-templates: 11

### Non-templates

- `int feclearexcept(int)`
- `int fegetexceptflag(fexcept_t*, int)`
- `int feraiseexcept(int)`
- `int fesetexceptflag(const fexcept_t*, int)`
- `int fetestexcept(int)`
- `int fegetround()`
- `int fesetround(int)`
- `int fegetenv(fenv_t*)`
- `int feholdexcept(fenv_t*)`
- `int fesetenv(const fenv_t*)`
- `int feupdateenv(const fenv_t*)`

## `<charconv>`

Templates: 0 · non-templates: 32

### Non-templates

- `constexpr to_chars_result to_chars(char* first, char* last, signed char value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, unsigned char value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, short value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, unsigned short value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, int value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, unsigned int value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, long value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, unsigned long value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, long long value, int base = 10)`
- `constexpr to_chars_result to_chars(char* first, char* last, unsigned long long value, int base = 10)`
- `to_chars_result to_chars(char* first, char* last, float value)`
- `to_chars_result to_chars(char* first, char* last, double value)`
- `to_chars_result to_chars(char* first, char* last, long double value)`
- `to_chars_result to_chars(char* first, char* last, float value, chars_format fmt)`
- `to_chars_result to_chars(char* first, char* last, double value, chars_format fmt)`
- `to_chars_result to_chars(char* first, char* last, long double value, chars_format fmt)`
- `to_chars_result to_chars(char* first, char* last, float value, chars_format fmt, int precision)`
- `to_chars_result to_chars(char* first, char* last, double value, chars_format fmt, int precision)`
- `to_chars_result to_chars(char* first, char* last, long double value, chars_format fmt, int precision)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, signed char& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, unsigned char& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, short& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, unsigned short& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, int& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, unsigned int& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, long& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, unsigned long& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, long long& value, int base = 10)`
- `constexpr from_chars_result from_chars(const char* first, const char* last, unsigned long long& value, int base = 10)`
- `from_chars_result from_chars(const char* first, const char* last, float& value, chars_format fmt = chars_format::general)`
- `from_chars_result from_chars(const char* first, const char* last, double& value, chars_format fmt = chars_format::general)`
- `from_chars_result from_chars(const char* first, const char* last, long double& value, chars_format fmt = chars_format::general)`

## `<chrono>`

Templates: 110 · non-templates: 90

### Templates

- `template<class Rep2, class Period2> constexpr duration(const duration<Rep2, Period2>&)`
- `constexpr common_type_t<duration> operator+() const`
- `constexpr common_type_t<duration> operator-() const`
- `operator+(const duration<Rep1, Period1>&, const duration<Rep2, Period2>&)`
- `operator-(const duration<Rep1, Period1>&, const duration<Rep2, Period2>&)`
- `operator*(const duration<Rep1, Period>&, const Rep2&)`
- `operator*(const Rep1&, const duration<Rep2, Period>&)`
- `operator/(const duration<Rep1, Period>&, const Rep2&)`
- `operator/(const duration<Rep1, Period1>&, const duration<Rep2, Period2>&)`
- `operator%(const duration<Rep1, Period>&, const Rep2&)`
- `operator%(const duration<Rep1, Period1>&, const duration<Rep2, Period2>&)`
- `constexpr bool operator==(const duration<Rep1, Period1>&, const duration<Rep2, Period2>&)`
- `constexpr auto operator<=>(const duration<Rep1, Period1>&, const duration<Rep2, Period2>&)`
- `operator+(const time_point<Clock, Duration1>&, const duration<Rep2, Period2>&)`
- `operator+(const duration<Rep1, Period1>&, const time_point<Clock, Duration2>&)`
- `operator-(const time_point<Clock, Duration1>&, const duration<Rep2, Period2>&)`
- `operator-(const time_point<Clock, Duration1>&, const time_point<Clock, Duration2>&)`
- `constexpr bool operator==(const time_point<Clock, Duration1>&, const time_point<Clock, Duration2>&)`
- `constexpr auto operator<=>(const time_point<Clock, Duration1>&, const time_point<Clock, Duration2>&)`
- `constexpr ToDuration duration_cast(const duration<Rep, Period>&)`
- `constexpr ToDuration floor(const duration<Rep, Period>&)`
- `constexpr ToDuration ceil(const duration<Rep, Period>&)`
- `constexpr ToDuration round(const duration<Rep, Period>&)`
- `constexpr duration<Rep, Period> abs(duration<Rep, Period> d)`
- `template<class Duration2> constexpr time_point(const time_point<Clock, Duration2>&)`
- `constexpr time_point<Clock, ToDuration> time_point_cast(const time_point<Clock, Duration>&)`
- `static time_point now() noexcept`
- `static time_t to_time_t(const time_point&) noexcept`
- `static time_point from_time_t(time_t) noexcept`
- `static time_point now()`
- `static sys_time<common_type_t<Duration, seconds>> to_sys(const time_point&)`
- `static time_point from_sys(const sys_time<Duration>&)`
- `static time_point now()`
- `static utc_time<common_type_t<Duration, seconds>> to_utc(const time_point&)`
- `static time_point from_utc(const utc_time<Duration>&)`
- `static time_point now()`
- `static utc_time<common_type_t<Duration, seconds>> to_utc(const time_point&)`
- `static time_point from_utc(const utc_time<Duration>&)`
- `constexpr leap_second_info get_leap_second_info(const utc_time<Duration>&)`
- `constexpr time_point<Clock, ToDuration> floor(const time_point<Clock, Duration>&)`
- `constexpr time_point<Clock, ToDuration> ceil(const time_point<Clock, Duration>&)`
- `constexpr time_point<Clock, ToDuration> round(const time_point<Clock, Duration>&)`
- `auto parse(const CharT* fmt, Parsable& tp)`
- `auto parse(const basic_string<CharT, Traits>& fmt, Parsable& tp)`
- `auto parse(const CharT* fmt, Parsable& tp, basic_string<CharT, char_traits<CharT>, Alloc>& abbrev)`
- `constexpr explicit hh_mm_ss(Duration) noexcept`
- `constexpr bool is_negative() const noexcept`
- `constexpr hours hours() const noexcept`
- `constexpr minutes minutes() const noexcept`
- `constexpr seconds seconds() const noexcept`
- `constexpr precision subseconds() const noexcept`
- `constexpr precision to_duration() const noexcept`
- `template<class Duration> sys_info get_info(const sys_time<Duration>&) const`
- `template<class Duration> local_info get_info(const local_time<Duration>&) const`
- `sys_time<common_type_t<Duration, seconds>> to_sys(const local_time<Duration>&) const`
- `sys_time<common_type_t<Duration, seconds>> to_sys(const local_time<Duration>&, choose) const`
- `local_time<common_type_t<Duration, seconds>> to_local(const sys_time<Duration>&) const`
- `friend bool operator==(const time_zone&, const time_zone&) noexcept`
- `static const time_zone* default_zone()`
- `static const time_zone* locate_zone(string_view)`
- `zoned_time& operator=(const sys_time<Duration>&)`
- `zoned_time& operator=(const local_time<Duration>&)`
- `operator sys_time<duration>() const`
- `explicit operator local_time<duration>() const`
- `local_time<duration> get_local_time() const`
- `sys_time<duration> get_sys_time() const`
- `sys_info get_info() const`
- `auto clock_cast(const time_point<SourceClock, Duration>&)`
- `basic_string<CharT, Traits, Alloc>* abbrev = nullptr, minutes* offset = nullptr)`
- `template<class ParseContext> constexpr auto parse(ParseContext&) { throw 0; } \`
- `template<class FormatContext> auto format(const chrono::T&, FormatContext&) const { throw 0; } \`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::duration<Rep, Period>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::hh_mm_ss<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::sys_time<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::utc_time<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::tai_time<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::gps_time<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::file_time<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::local_time<Duration>&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::sys_info&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::local_info&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const chrono::zoned_time<Duration, TimeZonePtr>&, FormatContext&) const`
- `size_t operator()(const chrono::duration<Rep, Period>&) const noexcept`
- `size_t operator()(const chrono::time_point<Clock, Duration>&) const noexcept`
- `template<> struct hash<chrono::day> { size_t operator()(const chrono::day&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::month> { size_t operator()(const chrono::month&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::year> { size_t operator()(const chrono::year&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::weekday> { size_t operator()(const chrono::weekday&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::weekday_indexed> { size_t operator()(const chrono::weekday_indexed&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::weekday_last> { size_t operator()(const chrono::weekday_last&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::month_day> { size_t operator()(const chrono::month_day&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::month_day_last> { size_t operator()(const chrono::month_day_last&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::month_weekday> { size_t operator()(const chrono::month_weekday&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::month_weekday_last> { size_t operator()(const chrono::month_weekday_last&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::year_month> { size_t operator()(const chrono::year_month&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::year_month_day> { size_t operator()(const chrono::year_month_day&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::year_month_day_last> { size_t operator()(const chrono::year_month_day_last&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::year_month_weekday> { size_t operator()(const chrono::year_month_weekday&) const noexcept { throw 0; } };`
- `template<> struct hash<chrono::year_month_weekday_last> { size_t operator()(const chrono::year_month_weekday_last&) const noexcept { throw 0; } };`

### Non-templates

- `static time_point now() noexcept`
- `static time_point now() noexcept`
- `static time_point now() noexcept`
- `constexpr day& operator+=(const days&) noexcept`
- `constexpr day& operator-=(const days&) noexcept`
- `constexpr month& operator+=(const months&) noexcept`
- `constexpr month& operator-=(const months&) noexcept`
- `constexpr year& operator+=(const years&) noexcept`
- `constexpr year& operator-=(const years&) noexcept`
- `constexpr bool is_leap() const noexcept`
- `constexpr weekday(const sys_days&) noexcept`
- `constexpr weekday(const local_days<days>&) noexcept`
- `constexpr bool ok() const noexcept`
- `constexpr year_month& operator+=(const months&) noexcept`
- `constexpr year_month& operator-=(const months&) noexcept`
- `constexpr year_month& operator+=(const years&) noexcept`
- `constexpr year_month& operator-=(const years&) noexcept`
- `constexpr year_month_day(const sys_days&) noexcept`
- `constexpr year_month_day(const local_days<days>&) noexcept`
- `constexpr operator sys_days() const noexcept`
- `constexpr explicit operator local_days<days>() const noexcept`
- `constexpr bool ok() const noexcept`
- `constexpr year_month_day_last& operator+=(const months&) noexcept`
- `constexpr year_month_day_last& operator-=(const months&) noexcept`
- `constexpr year_month_day_last& operator+=(const years&) noexcept`
- `constexpr year_month_day_last& operator-=(const years&) noexcept`
- `constexpr chrono::day day() const noexcept`
- `constexpr operator sys_days() const noexcept`
- `constexpr explicit operator local_days<days>() const noexcept`
- `constexpr year_month_weekday(const sys_days&) noexcept`
- `constexpr year_month_weekday& operator+=(const months&) noexcept`
- `constexpr year_month_weekday& operator-=(const months&) noexcept`
- `constexpr year_month_weekday& operator+=(const years&) noexcept`
- `constexpr year_month_weekday& operator-=(const years&) noexcept`
- `constexpr operator sys_days() const noexcept`
- `constexpr explicit operator local_days<days>() const noexcept`
- `constexpr year_month_weekday_last& operator+=(const months&) noexcept`
- `constexpr year_month_weekday_last& operator-=(const months&) noexcept`
- `constexpr year_month_weekday_last& operator+=(const years&) noexcept`
- `constexpr year_month_weekday_last& operator-=(const years&) noexcept`
- `constexpr operator sys_days() const noexcept`
- `constexpr explicit operator local_days<days>() const noexcept`
- `constexpr year_month operator+(const year_month& ym, const months& dm) noexcept`
- `constexpr year_month operator+(const months& dm, const year_month& ym) noexcept`
- `constexpr year_month operator-(const year_month& ym, const months& dm) noexcept`
- `constexpr months operator-(const year_month& x, const year_month& y) noexcept`
- `constexpr year_month operator+(const year_month& ym, const years& dy) noexcept`
- `constexpr year_month operator+(const years& dy, const year_month& ym) noexcept`
- `constexpr year_month operator-(const year_month& ym, const years& dy) noexcept`
- `constexpr year operator+(const year& y, const years& dy) noexcept`
- `constexpr year operator+(const years& dy, const year& y) noexcept`
- `constexpr year operator-(const year& y, const years& dy) noexcept`
- `constexpr years operator-(const year& x, const year& y) noexcept`
- `constexpr month operator+(const month& m, const months& dm) noexcept`
- `constexpr month operator+(const months& dm, const month& m) noexcept`
- `constexpr month operator-(const month& m, const months& dm) noexcept`
- `constexpr months operator-(const month& x, const month& y) noexcept`
- `constexpr day operator+(const day& d, const days& dd) noexcept`
- `constexpr day operator+(const days& dd, const day& d) noexcept`
- `constexpr day operator-(const day& d, const days& dd) noexcept`
- `constexpr days operator-(const day& x, const day& y) noexcept`
- `constexpr weekday operator+(const weekday& w, const days& dd) noexcept`
- `constexpr weekday operator+(const days& dd, const weekday& w) noexcept`
- `constexpr weekday operator-(const weekday& w, const days& dd) noexcept`
- `constexpr days operator-(const weekday& x, const weekday& y) noexcept`
- `constexpr year_month_day operator+(const year_month_day& ymd, const months&) noexcept`
- `constexpr year_month_day operator+(const months&, const year_month_day& ymd) noexcept`
- `constexpr year_month_day operator-(const year_month_day& ymd, const months&) noexcept`
- `constexpr year_month_day operator+(const year_month_day& ymd, const years&) noexcept`
- `constexpr year_month_day operator+(const years&, const year_month_day& ymd) noexcept`
- `constexpr year_month_day operator-(const year_month_day& ymd, const years&) noexcept`
- `string_view name() const noexcept`
- `string_view name() const noexcept`
- `string_view target() const noexcept`
- `const time_zone* locate_zone(string_view) const`
- `const time_zone* current_zone() const`
- `const tzdb& front() const noexcept`
- `const_iterator& operator++()`
- `const_iterator operator++(int)`
- `const_iterator erase_after(const_iterator)`
- `const_iterator begin() const noexcept`
- `const_iterator end() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `tzdb_list& get_tzdb_list()`
- `const tzdb& get_tzdb()`
- `const tzdb& reload_tzdb()`
- `string remote_version()`
- `constexpr hours make12(const hours&) noexcept`
- `constexpr hours make24(const hours&, bool) noexcept`

## `<cinttypes>`

Templates: 0 · non-templates: 6

### Non-templates

- `intmax_t imaxabs(intmax_t n)`
- `imaxdiv_t imaxdiv(intmax_t x, intmax_t y)`
- `intmax_t strtoimax(const char* nptr, char** endptr, int base)`
- `uintmax_t strtoumax(const char* nptr, char** endptr, int base)`
- `intmax_t wcstoimax(const wchar_t* nptr, wchar_t** endptr, int base)`
- `uintmax_t wcstoumax(const wchar_t* nptr, wchar_t** endptr, int base)`

## `<clocale>`

Templates: 0 · non-templates: 2

### Non-templates

- `char* setlocale(int, const char*)`
- `lconv* localeconv()`

## `<cmath>`

Templates: 0 · non-templates: 273

### Non-templates

- `float abs(float)`
- `double abs(double)`
- `long double abs(long double)`
- `float fabs(float)`
- `double fabs(double)`
- `long double fabs(long double)`
- `float fmod(float, float)`
- `double fmod(double, double)`
- `long double fmod(long double, long double)`
- `float remainder(float, float)`
- `double remainder(double, double)`
- `long double remainder(long double, long double)`
- `float remquo(float, float, int*)`
- `double remquo(double, double, int*)`
- `long double remquo(long double, long double, int*)`
- `float fma(float, float, float)`
- `double fma(double, double, double)`
- `long double fma(long double, long double, long double)`
- `float fmax(float, float)`
- `double fmax(double, double)`
- `long double fmax(long double, long double)`
- `float fmin(float, float)`
- `double fmin(double, double)`
- `long double fmin(long double, long double)`
- `float fdim(float, float)`
- `double fdim(double, double)`
- `long double fdim(long double, long double)`
- `double nan(const char*)`
- `float nanf(const char*)`
- `long double nanl(const char*)`
- `float exp(float)`
- `double exp(double)`
- `long double exp(long double)`
- `float exp2(float)`
- `double exp2(double)`
- `long double exp2(long double)`
- `float expm1(float)`
- `double expm1(double)`
- `long double expm1(long double)`
- `float log(float)`
- `double log(double)`
- `long double log(long double)`
- `float log10(float)`
- `double log10(double)`
- `long double log10(long double)`
- `float log2(float)`
- `double log2(double)`
- `long double log2(long double)`
- `float log1p(float)`
- `double log1p(double)`
- `long double log1p(long double)`
- `float pow(float, float)`
- `double pow(double, double)`
- `long double pow(long double, long double)`
- `float sqrt(float)`
- `double sqrt(double)`
- `long double sqrt(long double)`
- `float cbrt(float)`
- `double cbrt(double)`
- `long double cbrt(long double)`
- `float hypot(float, float)`
- `double hypot(double, double)`
- `long double hypot(long double, long double)`
- `float hypot(float, float, float)`
- `double hypot(double, double, double)`
- `long double hypot(long double, long double, long double)`
- `float sin(float)`
- `double sin(double)`
- `long double sin(long double)`
- `float cos(float)`
- `double cos(double)`
- `long double cos(long double)`
- `float tan(float)`
- `double tan(double)`
- `long double tan(long double)`
- `float asin(float)`
- `double asin(double)`
- `long double asin(long double)`
- `float acos(float)`
- `double acos(double)`
- `long double acos(long double)`
- `float atan(float)`
- `double atan(double)`
- `long double atan(long double)`
- `float atan2(float, float)`
- `double atan2(double, double)`
- `long double atan2(long double, long double)`
- `float sinh(float)`
- `double sinh(double)`
- `long double sinh(long double)`
- `float cosh(float)`
- `double cosh(double)`
- `long double cosh(long double)`
- `float tanh(float)`
- `double tanh(double)`
- `long double tanh(long double)`
- `float asinh(float)`
- `double asinh(double)`
- `long double asinh(long double)`
- `float acosh(float)`
- `double acosh(double)`
- `long double acosh(long double)`
- `float atanh(float)`
- `double atanh(double)`
- `long double atanh(long double)`
- `float erf(float)`
- `double erf(double)`
- `long double erf(long double)`
- `float erfc(float)`
- `double erfc(double)`
- `long double erfc(long double)`
- `float lgamma(float)`
- `double lgamma(double)`
- `long double lgamma(long double)`
- `float tgamma(float)`
- `double tgamma(double)`
- `long double tgamma(long double)`
- `float ceil(float)`
- `double ceil(double)`
- `long double ceil(long double)`
- `float floor(float)`
- `double floor(double)`
- `long double floor(long double)`
- `float trunc(float)`
- `double trunc(double)`
- `long double trunc(long double)`
- `float round(float)`
- `double round(double)`
- `long double round(long double)`
- `long lround(float)`
- `long lround(double)`
- `long lround(long double)`
- `long long llround(float)`
- `long long llround(double)`
- `long long llround(long double)`
- `float nearbyint(float)`
- `double nearbyint(double)`
- `long double nearbyint(long double)`
- `float rint(float)`
- `double rint(double)`
- `long double rint(long double)`
- `long lrint(float)`
- `long lrint(double)`
- `long lrint(long double)`
- `long long llrint(float)`
- `long long llrint(double)`
- `long long llrint(long double)`
- `float frexp(float, int*)`
- `double frexp(double, int*)`
- `long double frexp(long double, int*)`
- `float ldexp(float, int)`
- `double ldexp(double, int)`
- `long double ldexp(long double, int)`
- `float modf(float, float*)`
- `double modf(double, double*)`
- `long double modf(long double, long double*)`
- `float scalbn(float, int)`
- `double scalbn(double, int)`
- `long double scalbn(long double, int)`
- `float scalbln(float, long)`
- `double scalbln(double, long)`
- `long double scalbln(long double, long)`
- `int ilogb(float)`
- `int ilogb(double)`
- `int ilogb(long double)`
- `float logb(float)`
- `double logb(double)`
- `long double logb(long double)`
- `float nextafter(float, float)`
- `double nextafter(double, double)`
- `long double nextafter(long double, long double)`
- `float nexttoward(float, long double)`
- `double nexttoward(double, long double)`
- `long double nexttoward(long double, long double)`
- `float copysign(float, float)`
- `double copysign(double, double)`
- `long double copysign(long double, long double)`
- `int fpclassify(float)`
- `int fpclassify(double)`
- `int fpclassify(long double)`
- `bool isfinite(float)`
- `bool isfinite(double)`
- `bool isfinite(long double)`
- `bool isinf(float)`
- `bool isinf(double)`
- `bool isinf(long double)`
- `bool isnan(float)`
- `bool isnan(double)`
- `bool isnan(long double)`
- `bool isnormal(float)`
- `bool isnormal(double)`
- `bool isnormal(long double)`
- `bool signbit(float)`
- `bool signbit(double)`
- `bool signbit(long double)`
- `bool isgreater(float, float)`
- `bool isgreater(double, double)`
- `bool isgreaterequal(float, float)`
- `bool isgreaterequal(double, double)`
- `bool isless(float, float)`
- `bool isless(double, double)`
- `bool islessequal(float, float)`
- `bool islessequal(double, double)`
- `bool islessgreater(float, float)`
- `bool islessgreater(double, double)`
- `bool isunordered(float, float)`
- `bool isunordered(double, double)`
- `double assoc_laguerre(unsigned, unsigned, double)`
- `double assoc_legendre(unsigned, unsigned, double)`
- `double beta(double, double)`
- `double comp_ellint_1(double)`
- `double comp_ellint_2(double)`
- `double comp_ellint_3(double, double)`
- `double cyl_bessel_i(double, double)`
- `double cyl_bessel_j(double, double)`
- `double cyl_bessel_k(double, double)`
- `double cyl_neumann(double, double)`
- `double ellint_1(double, double)`
- `double ellint_2(double, double)`
- `double ellint_3(double, double, double)`
- `double expint(double)`
- `double hermite(unsigned, double)`
- `double laguerre(unsigned, double)`
- `double legendre(unsigned, double)`
- `double riemann_zeta(double)`
- `double sph_bessel(unsigned, double)`
- `double sph_legendre(unsigned, unsigned, double)`
- `double sph_neumann(unsigned, double)`
- `constexpr float lerp(float a, float b, float t) noexcept`
- `constexpr double lerp(double a, double b, double t) noexcept`
- `constexpr long double lerp(long double a, long double b, long double t) noexcept`
- `float nextup(float)`
- `double nextup(double)`
- `long double nextup(long double)`
- `float nextdown(float)`
- `double nextdown(double)`
- `long double nextdown(long double)`
- `float fmaximum(float, float)`
- `double fmaximum(double, double)`
- `long double fmaximum(long double, long double)`
- `float fminimum(float, float)`
- `double fminimum(double, double)`
- `long double fminimum(long double, long double)`
- `float fmaximum_num(float, float)`
- `double fmaximum_num(double, double)`
- `long double fmaximum_num(long double, long double)`
- `float fminimum_num(float, float)`
- `double fminimum_num(double, double)`
- `long double fminimum_num(long double, long double)`
- `float fmaximum_mag(float, float)`
- `double fmaximum_mag(double, double)`
- `long double fmaximum_mag(long double, long double)`
- `float fminimum_mag(float, float)`
- `double fminimum_mag(double, double)`
- `long double fminimum_mag(long double, long double)`
- `float fmaximum_mag_num(float, float)`
- `double fmaximum_mag_num(double, double)`
- `long double fmaximum_mag_num(long double, long double)`
- `float fminimum_mag_num(float, float)`
- `double fminimum_mag_num(double, double)`
- `long double fminimum_mag_num(long double, long double)`
- `float sinf(float) { throw 0; }       long double sinl(long double)`
- `float cosf(float) { throw 0; }       long double cosl(long double)`
- `float tanf(float) { throw 0; }       long double tanl(long double)`
- `float expf(float) { throw 0; }       long double expl(long double)`
- `float logf(float) { throw 0; }       long double logl(long double)`
- `float sqrtf(float) { throw 0; }      long double sqrtl(long double)`
- `float powf(float, float) { throw 0; } long double powl(long double, long double)`
- `float fabsf(float) { throw 0; }      long double fabsl(long double)`
- `float ceilf(float) { throw 0; }      long double ceill(long double)`
- `float floorf(float) { throw 0; }     long double floorl(long double)`
- `float lerpf(float, float, float) noexcept`
- `long double lerpl(long double, long double, long double) noexcept`

## `<compare>`

Templates: 7 · non-templates: 3

### Templates

- `constexpr auto operator()(T&& t, U&& u) const`
- `struct __strong_order_fn { template<class T, class U> constexpr auto operator()(T&&, U&&) const { throw 0; } };`
- `struct __weak_order_fn { template<class T, class U> constexpr auto operator()(T&&, U&&) const { throw 0; } };`
- `struct __partial_order_fn { template<class T, class U> constexpr auto operator()(T&&, U&&) const { throw 0; } };`
- `struct __compare_strong_order_fallback_fn { template<class T, class U> constexpr auto operator()(T&&, U&&) const { throw 0; } };`
- `struct __compare_weak_order_fallback_fn { template<class T, class U> constexpr auto operator()(T&&, U&&) const { throw 0; } };`
- `struct __compare_partial_order_fallback_fn { template<class T, class U> constexpr auto operator()(T&&, U&&) const { throw 0; } };`

### Non-templates

- `constexpr operator partial_ordering() const noexcept`
- `constexpr operator partial_ordering() const noexcept`
- `constexpr operator weak_ordering() const noexcept`

## `<complex>`

Templates: 64 · non-templates: 0

### Templates

- `template<class X> constexpr complex& operator=(const complex<X>&)`
- `template<class X> constexpr complex& operator+=(const complex<X>&)`
- `template<class X> constexpr complex& operator-=(const complex<X>&)`
- `template<class X> constexpr complex& operator*=(const complex<X>&)`
- `template<class X> constexpr complex& operator/=(const complex<X>&)`
- `template<class X> constexpr complex& operator=(const complex<X>&)`
- `template<class X> constexpr complex& operator+=(const complex<X>&)`
- `template<class X> constexpr complex& operator-=(const complex<X>&)`
- `template<class X> constexpr complex& operator*=(const complex<X>&)`
- `template<class X> constexpr complex& operator/=(const complex<X>&)`
- `template<class X> constexpr complex& operator=(const complex<X>&)`
- `template<class X> constexpr complex& operator+=(const complex<X>&)`
- `template<class X> constexpr complex& operator-=(const complex<X>&)`
- `template<class X> constexpr complex& operator*=(const complex<X>&)`
- `template<class X> constexpr complex& operator/=(const complex<X>&)`
- `template<class X> constexpr complex& operator=(const complex<X>&)`
- `template<class X> constexpr complex& operator+=(const complex<X>&)`
- `template<class X> constexpr complex& operator-=(const complex<X>&)`
- `template<class X> constexpr complex& operator*=(const complex<X>&)`
- `template<class X> constexpr complex& operator/=(const complex<X>&)`
- `template<class T> constexpr complex<T> operator+(const complex<T>&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator+(const complex<T>&, const T&)`
- `template<class T> constexpr complex<T> operator+(const T&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator-(const complex<T>&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator-(const complex<T>&, const T&)`
- `template<class T> constexpr complex<T> operator-(const T&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator*(const complex<T>&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator*(const complex<T>&, const T&)`
- `template<class T> constexpr complex<T> operator*(const T&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator/(const complex<T>&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator/(const complex<T>&, const T&)`
- `template<class T> constexpr complex<T> operator/(const T&, const complex<T>&)`
- `template<class T> constexpr complex<T> operator+(const complex<T>&)`
- `template<class T> constexpr complex<T> operator-(const complex<T>&)`
- `template<class T> constexpr bool operator==(const complex<T>&, const complex<T>&)`
- `template<class T> constexpr bool operator==(const complex<T>&, const T&)`
- `template<class T> constexpr bool operator==(const T&, const complex<T>&)`
- `template<class T> constexpr T real(const complex<T>&)`
- `template<class T> constexpr T imag(const complex<T>&)`
- `template<class T> T abs(const complex<T>&)`
- `template<class T> T arg(const complex<T>&)`
- `template<class T> constexpr T norm(const complex<T>&)`
- `template<class T> constexpr complex<T> conj(const complex<T>&)`
- `template<class T> complex<T> proj(const complex<T>&)`
- `template<class T> complex<T> polar(const T&, const T& = T())`
- `template<class T> complex<T> exp(const complex<T>&)`
- `template<class T> complex<T> log(const complex<T>&)`
- `template<class T> complex<T> log10(const complex<T>&)`
- `template<class T> complex<T> pow(const complex<T>&, const T&)`
- `template<class T> complex<T> pow(const complex<T>&, const complex<T>&)`
- `template<class T> complex<T> pow(const T&, const complex<T>&)`
- `template<class T> complex<T> sqrt(const complex<T>&)`
- `template<class T> complex<T> sin(const complex<T>&)`
- `template<class T> complex<T> cos(const complex<T>&)`
- `template<class T> complex<T> tan(const complex<T>&)`
- `template<class T> complex<T> asin(const complex<T>&)`
- `template<class T> complex<T> acos(const complex<T>&)`
- `template<class T> complex<T> atan(const complex<T>&)`
- `template<class T> complex<T> sinh(const complex<T>&)`
- `template<class T> complex<T> cosh(const complex<T>&)`
- `template<class T> complex<T> tanh(const complex<T>&)`
- `template<class T> complex<T> asinh(const complex<T>&)`
- `template<class T> complex<T> acosh(const complex<T>&)`
- `template<class T> complex<T> atanh(const complex<T>&)`

## `<concepts>`

Templates: 1 · non-templates: 0

### Templates

- `constexpr void operator()(T&&, U&&) const`

## `<condition_variable>`

Templates: 15 · non-templates: 6

### Templates

- `template<class Predicate> void wait(unique_lock<mutex>&, Predicate)`
- `cv_status wait_for(unique_lock<mutex>&, const chrono::duration<Rep, Period>&)`
- `bool wait_for(unique_lock<mutex>&, const chrono::duration<Rep, Period>&, Predicate)`
- `cv_status wait_until(unique_lock<mutex>&, const chrono::time_point<Clock, Duration>&)`
- `bool wait_until(unique_lock<mutex>&, const chrono::time_point<Clock, Duration>&, Predicate)`
- `native_handle_type native_handle()`
- `template<class Lock> void wait(Lock&)`
- `template<class Lock, class Predicate> void wait(Lock&, Predicate)`
- `cv_status wait_for(Lock&, const chrono::duration<Rep, Period>&)`
- `bool wait_for(Lock&, const chrono::duration<Rep, Period>&, Predicate)`
- `cv_status wait_until(Lock&, const chrono::time_point<Clock, Duration>&)`
- `bool wait_until(Lock&, const chrono::time_point<Clock, Duration>&, Predicate)`
- `bool wait(Lock&, stop_token, Predicate)`
- `bool wait_for(Lock&, stop_token, const chrono::duration<Rep, Period>&, Predicate)`
- `bool wait_until(Lock&, stop_token, const chrono::time_point<Clock, Duration>&, Predicate)`

### Non-templates

- `void notify_one() noexcept`
- `void notify_all() noexcept`
- `void wait(unique_lock<mutex>&)`
- `void notify_one() noexcept`
- `void notify_all() noexcept`
- `void notify_all_at_thread_exit(condition_variable&, unique_lock<mutex>)`

## `<coroutine>`

Templates: 12 · non-templates: 2

### Templates

- `bool done() const`
- `void operator()() const`
- `void resume() const`
- `void destroy() const`
- `bool done() const`
- `void operator()() const`
- `void resume() const`
- `void destroy() const`
- `Promise& promise() const`
- `noop_coroutine_promise& promise() const noexcept`
- `constexpr void* address() const noexcept`
- `size_t operator()(const coroutine_handle<Promise>& h) const noexcept`

### Non-templates

- `constexpr strong_ordering operator<=>(coroutine_handle<> x, coroutine_handle<> y) noexcept`
- `noop_coroutine_handle noop_coroutine() noexcept`

## `<csetjmp>`

Templates: 0 · non-templates: 2

### Non-templates

- `int setjmp(jmp_buf env)`
- `[[noreturn]] void longjmp(jmp_buf env, int status)`

## `<csignal>`

Templates: 0 · non-templates: 2

### Non-templates

- `__sighandler_t signal(int signum, __sighandler_t handler)`
- `int raise(int signum)`

## `<cstddef>`

Templates: 5 · non-templates: 7

### Templates

- `constexpr byte& operator<<=(byte& b, IntType shift) noexcept`
- `constexpr byte operator<<(byte b, IntType shift) noexcept`
- `constexpr byte& operator>>=(byte& b, IntType shift) noexcept`
- `constexpr byte operator>>(byte b, IntType shift) noexcept`
- `constexpr IntType to_integer(byte b) noexcept`

### Non-templates

- `constexpr byte& operator|=(byte& l, byte r) noexcept`
- `constexpr byte operator|(byte l, byte r) noexcept`
- `constexpr byte& operator&=(byte& l, byte r) noexcept`
- `constexpr byte operator&(byte l, byte r) noexcept`
- `constexpr byte& operator^=(byte& l, byte r) noexcept`
- `constexpr byte operator^(byte l, byte r) noexcept`
- `constexpr byte operator~(byte b) noexcept`

## `<cstdio>`

Templates: 0 · non-templates: 45

### Non-templates

- `FILE* fopen(const char*, const char*)`
- `FILE* freopen(const char*, const char*, FILE*)`
- `int fclose(FILE*)`
- `int fflush(FILE*)`
- `void setbuf(FILE*, char*)`
- `int setvbuf(FILE*, char*, int, size_t)`
- `size_t fread(void*, size_t, size_t, FILE*)`
- `size_t fwrite(const void*, size_t, size_t, FILE*)`
- `int fgetc(FILE*)`
- `int getc(FILE*)`
- `char* fgets(char*, int, FILE*)`
- `int fputc(int, FILE*)`
- `int putc(int, FILE*)`
- `int fputs(const char*, FILE*)`
- `int getchar()`
- `int putchar(int)`
- `int puts(const char*)`
- `int ungetc(int, FILE*)`
- `int scanf(const char*, ...)`
- `int fscanf(FILE*, const char*, ...)`
- `int sscanf(const char*, const char*, ...)`
- `int vscanf(const char*, va_list)`
- `int vfscanf(FILE*, const char*, va_list)`
- `int vsscanf(const char*, const char*, va_list)`
- `int printf(const char*, ...)`
- `int fprintf(FILE*, const char*, ...)`
- `int sprintf(char*, const char*, ...)`
- `int snprintf(char*, size_t, const char*, ...)`
- `int vprintf(const char*, va_list)`
- `int vfprintf(FILE*, const char*, va_list)`
- `int vsprintf(char*, const char*, va_list)`
- `int vsnprintf(char*, size_t, const char*, va_list)`
- `long ftell(FILE*)`
- `int fgetpos(FILE*, fpos_t*)`
- `int fseek(FILE*, long, int)`
- `int fsetpos(FILE*, const fpos_t*)`
- `void rewind(FILE*)`
- `void clearerr(FILE*)`
- `int feof(FILE*)`
- `int ferror(FILE*)`
- `void perror(const char*)`
- `int remove(const char*)`
- `int rename(const char*, const char*)`
- `FILE* tmpfile()`
- `char* tmpnam(char*)`

## `<cstdlib>`

Templates: 0 · non-templates: 43

### Non-templates

- `[[noreturn]] void abort() noexcept`
- `[[noreturn]] void exit(int status)`
- `[[noreturn]] void _Exit(int status) noexcept`
- `[[noreturn]] void quick_exit(int status) noexcept`
- `int atexit(void (*func)()) noexcept`
- `int at_quick_exit(void (*func)()) noexcept`
- `char* getenv(const char* name)`
- `int system(const char* command)`
- `void* malloc(size_t size)`
- `void* calloc(size_t num, size_t size)`
- `void* realloc(void* ptr, size_t new_size)`
- `void free(void* ptr)`
- `void* aligned_alloc(size_t alignment, size_t size)`
- `double atof(const char* str)`
- `int atoi(const char* str)`
- `long atol(const char* str)`
- `long long atoll(const char* str)`
- `double strtod(const char* str, char** str_end)`
- `float strtof(const char* str, char** str_end)`
- `long double strtold(const char* str, char** str_end)`
- `long strtol(const char* str, char** str_end, int base)`
- `long long strtoll(const char* str, char** str_end, int base)`
- `unsigned long strtoul(const char* str, char** str_end, int base)`
- `unsigned long long strtoull(const char* str, char** str_end, int base)`
- `int mblen(const char* s, size_t n)`
- `int mbtowc(wchar_t* pwc, const char* s, size_t n)`
- `int wctomb(char* s, wchar_t wc)`
- `size_t mbstowcs(wchar_t* dst, const char* src, size_t len)`
- `size_t wcstombs(char* dst, const wchar_t* src, size_t len)`
- `int rand()`
- `void srand(unsigned seed)`
- `void* bsearch(const void* key, const void* base, size_t num, size_t size, int (*compar)(const void*, const void*))`
- `void qsort(void* base, size_t num, size_t size, int (*compar)(const void*, const void*))`
- `int abs(int) noexcept`
- `long abs(long) noexcept`
- `long long abs(long long) noexcept`
- `long labs(long) noexcept`
- `long long llabs(long long) noexcept`
- `div_t div(int, int) noexcept`
- `ldiv_t div(long, long) noexcept`
- `lldiv_t div(long long, long long) noexcept`
- `ldiv_t ldiv(long, long) noexcept`
- `lldiv_t lldiv(long long, long long) noexcept`

## `<cstring>`

Templates: 0 · non-templates: 27

### Non-templates

- `void* memcpy(void* dest, const void* src, size_t count)`
- `void* memmove(void* dest, const void* src, size_t count)`
- `char* strcpy(char* dest, const char* src)`
- `char* strncpy(char* dest, const char* src, size_t count)`
- `char* strcat(char* dest, const char* src)`
- `char* strncat(char* dest, const char* src, size_t count)`
- `char* strxfrm(char* dest, const char* src, size_t count)`
- `size_t strlen(const char* str)`
- `int strcmp(const char* lhs, const char* rhs)`
- `int strncmp(const char* lhs, const char* rhs, size_t count)`
- `int strcoll(const char* lhs, const char* rhs)`
- `const char* strchr(const char* str, int ch)`
- `char* strchr(char* str, int ch)`
- `const char* strrchr(const char* str, int ch)`
- `char* strrchr(char* str, int ch)`
- `size_t strspn(const char* dest, const char* src)`
- `size_t strcspn(const char* dest, const char* src)`
- `const char* strpbrk(const char* dest, const char* breakset)`
- `char* strpbrk(char* dest, const char* breakset)`
- `const char* strstr(const char* str, const char* substr)`
- `char* strstr(char* str, const char* substr)`
- `char* strtok(char* str, const char* delim)`
- `const void* memchr(const void* ptr, int ch, size_t count)`
- `void* memchr(void* ptr, int ch, size_t count)`
- `int memcmp(const void* lhs, const void* rhs, size_t count)`
- `void* memset(void* dest, int ch, size_t count)`
- `char* strerror(int errnum)`

## `<ctime>`

Templates: 0 · non-templates: 10

### Non-templates

- `clock_t clock()`
- `time_t time(time_t* arg)`
- `double difftime(time_t end, time_t beginning)`
- `time_t mktime(tm* time_ptr)`
- `int timespec_get(timespec* ts, int base)`
- `char* asctime(const tm* time_ptr)`
- `char* ctime(const time_t* time_ptr)`
- `tm* gmtime(const time_t* time_ptr)`
- `tm* localtime(const time_t* time_ptr)`
- `size_t strftime(char* str, size_t count, const char* format, const tm* time_ptr)`

## `<cuchar>`

Templates: 0 · non-templates: 6

### Non-templates

- `size_t mbrtoc8(char8_t* pc8, const char* s, size_t n, mbstate_t* ps)`
- `size_t c8rtomb(char* s, char8_t c8, mbstate_t* ps)`
- `size_t mbrtoc16(char16_t* pc16, const char* s, size_t n, mbstate_t* ps)`
- `size_t c16rtomb(char* s, char16_t c16, mbstate_t* ps)`
- `size_t mbrtoc32(char32_t* pc32, const char* s, size_t n, mbstate_t* ps)`
- `size_t c32rtomb(char* s, char32_t c32, mbstate_t* ps)`

## `<cwchar>`

Templates: 0 · non-templates: 64

### Non-templates

- `int fwprintf(FILE* stream, const wchar_t* format, ...)`
- `int fwscanf(FILE* stream, const wchar_t* format, ...)`
- `int swprintf(wchar_t* buffer, size_t bufsz, const wchar_t* format, ...)`
- `int swscanf(const wchar_t* buffer, const wchar_t* format, ...)`
- `int vfwprintf(FILE* stream, const wchar_t* format, va_list vlist)`
- `int vfwscanf(FILE* stream, const wchar_t* format, va_list vlist)`
- `int vswprintf(wchar_t* buffer, size_t bufsz, const wchar_t* format, va_list vlist)`
- `int vswscanf(const wchar_t* buffer, const wchar_t* format, va_list vlist)`
- `int vwprintf(const wchar_t* format, va_list vlist)`
- `int vwscanf(const wchar_t* format, va_list vlist)`
- `int wprintf(const wchar_t* format, ...)`
- `int wscanf(const wchar_t* format, ...)`
- `wint_t fgetwc(FILE* stream)`
- `wchar_t* fgetws(wchar_t* str, int count, FILE* stream)`
- `wint_t fputwc(wchar_t ch, FILE* stream)`
- `int fputws(const wchar_t* str, FILE* stream)`
- `wint_t getwc(FILE* stream)`
- `wint_t getwchar()`
- `wint_t putwc(wchar_t ch, FILE* stream)`
- `wint_t putwchar(wchar_t ch)`
- `wint_t ungetwc(wint_t ch, FILE* stream)`
- `int fwide(FILE* stream, int mode)`
- `double wcstod(const wchar_t* str, wchar_t** str_end)`
- `float wcstof(const wchar_t* str, wchar_t** str_end)`
- `long double wcstold(const wchar_t* str, wchar_t** str_end)`
- `long wcstol(const wchar_t* str, wchar_t** str_end, int base)`
- `long long wcstoll(const wchar_t* str, wchar_t** str_end, int base)`
- `unsigned long wcstoul(const wchar_t* str, wchar_t** str_end, int base)`
- `unsigned long long wcstoull(const wchar_t* str, wchar_t** str_end, int base)`
- `wchar_t* wcscpy(wchar_t* dest, const wchar_t* src)`
- `wchar_t* wcsncpy(wchar_t* dest, const wchar_t* src, size_t count)`
- `wchar_t* wcscat(wchar_t* dest, const wchar_t* src)`
- `wchar_t* wcsncat(wchar_t* dest, const wchar_t* src, size_t count)`
- `size_t wcsxfrm(wchar_t* dest, const wchar_t* src, size_t count)`
- `size_t wcslen(const wchar_t* str)`
- `int wcscmp(const wchar_t* lhs, const wchar_t* rhs)`
- `int wcsncmp(const wchar_t* lhs, const wchar_t* rhs, size_t count)`
- `int wcscoll(const wchar_t* lhs, const wchar_t* rhs)`
- `const wchar_t* wcschr(const wchar_t*, wchar_t)`
- `wchar_t* wcschr(wchar_t*, wchar_t)`
- `const wchar_t* wcsrchr(const wchar_t*, wchar_t)`
- `wchar_t* wcsrchr(wchar_t*, wchar_t)`
- `size_t wcsspn(const wchar_t*, const wchar_t*)`
- `size_t wcscspn(const wchar_t*, const wchar_t*)`
- `const wchar_t* wcspbrk(const wchar_t*, const wchar_t*)`
- `wchar_t* wcspbrk(wchar_t*, const wchar_t*)`
- `const wchar_t* wcsstr(const wchar_t*, const wchar_t*)`
- `wchar_t* wcsstr(wchar_t*, const wchar_t*)`
- `wchar_t* wcstok(wchar_t* str, const wchar_t* delim, wchar_t** ptr)`
- `const wchar_t* wmemchr(const wchar_t*, wchar_t, size_t)`
- `wchar_t* wmemchr(wchar_t*, wchar_t, size_t)`
- `int wmemcmp(const wchar_t* lhs, const wchar_t* rhs, size_t count)`
- `wchar_t* wmemset(wchar_t* dest, wchar_t ch, size_t count)`
- `wchar_t* wmemcpy(wchar_t* dest, const wchar_t* src, size_t count)`
- `wchar_t* wmemmove(wchar_t* dest, const wchar_t* src, size_t count)`
- `size_t wcsftime(wchar_t* str, size_t count, const wchar_t* format, const tm* time)`
- `size_t mbrlen(const char* s, size_t n, mbstate_t* ps)`
- `size_t mbrtowc(wchar_t* pwc, const char* s, size_t n, mbstate_t* ps)`
- `size_t wcrtomb(char* s, wchar_t wc, mbstate_t* ps)`
- `int mbsinit(const mbstate_t* ps)`
- `size_t mbsrtowcs(wchar_t* dst, const char** src, size_t len, mbstate_t* ps)`
- `size_t wcsrtombs(char* dst, const wchar_t** src, size_t len, mbstate_t* ps)`
- `int btowc(int c)`
- `int wctob(wint_t c)`

## `<cwctype>`

Templates: 0 · non-templates: 18

### Non-templates

- `int iswalnum(wint_t ch)`
- `int iswalpha(wint_t ch)`
- `int iswlower(wint_t ch)`
- `int iswupper(wint_t ch)`
- `int iswdigit(wint_t ch)`
- `int iswxdigit(wint_t ch)`
- `int iswcntrl(wint_t ch)`
- `int iswgraph(wint_t ch)`
- `int iswspace(wint_t ch)`
- `int iswblank(wint_t ch)`
- `int iswprint(wint_t ch)`
- `int iswpunct(wint_t ch)`
- `int iswctype(wint_t ch, wctype_t desc)`
- `wctype_t wctype(const char* str)`
- `wint_t towlower(wint_t ch)`
- `wint_t towupper(wint_t ch)`
- `wint_t towctrans(wint_t ch, wctrans_t desc)`
- `wctrans_t wctrans(const char* str)`

## `<debugging>`

Templates: 0 · non-templates: 3

### Non-templates

- `void breakpoint() noexcept`
- `void breakpoint_if_debugging() noexcept`
- `bool is_debugger_present() noexcept`

## `<deque>`

Templates: 67 · non-templates: 0

### Templates

- `explicit deque(const Allocator&)`
- `explicit deque(size_type n, const Allocator& = Allocator())`
- `deque(size_type n, const T& value, const Allocator& = Allocator())`
- `template<class InputIt> deque(InputIt first, InputIt last, const Allocator& = Allocator())`
- `deque(const deque&)`
- `deque(deque&&) noexcept`
- `deque(initializer_list<T>, const Allocator& = Allocator())`
- `~deque()`
- `deque& operator=(const deque&)`
- `deque& operator=(deque&&) noexcept`
- `deque& operator=(initializer_list<T>)`
- `template<class InputIt> void assign(InputIt, InputIt)`
- `void assign(size_type, const T&)`
- `void assign(initializer_list<T>)`
- `template<class R> void assign_range(R&&)`
- `allocator_type get_allocator() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `reverse_iterator rbegin() noexcept`
- `const_reverse_iterator rbegin() const noexcept`
- `reverse_iterator rend() noexcept`
- `const_reverse_iterator rend() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `const_reverse_iterator crbegin() const noexcept`
- `const_reverse_iterator crend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `void resize(size_type)`
- `void resize(size_type, const T&)`
- `void shrink_to_fit()`
- `reference operator[](size_type)`
- `const_reference operator[](size_type) const`
- `reference at(size_type)`
- `const_reference at(size_type) const`
- `reference front()`
- `const_reference front() const`
- `reference back()`
- `const_reference back() const`
- `template<class... Args> reference emplace_front(Args&&...)`
- `template<class... Args> reference emplace_back(Args&&...)`
- `template<class... Args> iterator emplace(const_iterator, Args&&...)`
- `void push_front(const T&)`
- `void push_front(T&&)`
- `template<class R> void prepend_range(R&&)`
- `void push_back(const T&)`
- `void push_back(T&&)`
- `template<class R> void append_range(R&&)`
- `iterator insert(const_iterator, const T&)`
- `iterator insert(const_iterator, T&&)`
- `iterator insert(const_iterator, size_type, const T&)`
- `template<class InputIt> iterator insert(const_iterator, InputIt, InputIt)`
- `template<class R> iterator insert_range(const_iterator, R&&)`
- `iterator insert(const_iterator, initializer_list<T>)`
- `void pop_front()`
- `void pop_back()`
- `iterator erase(const_iterator)`
- `iterator erase(const_iterator, const_iterator)`
- `void swap(deque&) noexcept`
- `void clear() noexcept`
- `bool operator==(const deque<T, Allocator>&, const deque<T, Allocator>&)`
- `auto operator<=>(const deque<T, Allocator>&, const deque<T, Allocator>&)`
- `typename deque<T, Allocator>::size_type erase(deque<T, Allocator>&, const U&)`
- `typename deque<T, Allocator>::size_type erase_if(deque<T, Allocator>&, Predicate)`

## `<exception>`

Templates: 3 · non-templates: 8

### Templates

- `template<class E> exception_ptr make_exception_ptr(E e) noexcept`
- `template<class T> [[noreturn]] void throw_with_nested(T&& t)`
- `template<class E> void rethrow_if_nested(const E& e)`

### Non-templates

- `[[noreturn]] void rethrow_nested() const`
- `void* nested_ptr() const noexcept`
- `[[noreturn]] void terminate() noexcept`
- `terminate_handler get_terminate() noexcept`
- `terminate_handler set_terminate(terminate_handler f) noexcept`
- `int uncaught_exceptions() noexcept`
- `exception_ptr current_exception() noexcept`
- `[[noreturn]] void rethrow_exception(exception_ptr p)`

## `<execution>`

Templates: 46 · non-templates: 15

### Templates

- `template<class Q> constexpr bool operator()(Q) const noexcept`
- `template<class R> constexpr auto operator()(R&&) const noexcept`
- `template<class R> constexpr auto operator()(R&&) const noexcept`
- `template<class O> constexpr auto operator()(const O&) const noexcept`
- `template<class S, class E> constexpr auto operator()(S&&, E&&) const noexcept`
- `template<class R, class... Vs> void operator()(R&&, Vs&&...) const noexcept`
- `template<class R, class E> void operator()(R&&, E&&) const noexcept`
- `template<class R> void operator()(R&&) const noexcept`
- `template<class S, class R> auto operator()(S&&, R&&) const`
- `template<class O> void operator()(O&) const noexcept`
- `template<class Sch> auto operator()(Sch&&) const`
- `template<class R> auto operator()(R&&) const noexcept`
- `struct just_t { template<class... Vs> auto operator()(Vs&&...) const { throw 0; } };`
- `struct just_error_t { template<class E> auto operator()(E&&) const { throw 0; } };`
- `struct then_t { template<class S, class F> auto operator()(S&&, F&&) const { throw 0; } };`
- `struct upon_error_t { template<class S, class F> auto operator()(S&&, F&&) const { throw 0; } };`
- `struct upon_stopped_t { template<class S, class F> auto operator()(S&&, F&&) const { throw 0; } };`
- `struct let_value_t { template<class S, class F> auto operator()(S&&, F&&) const { throw 0; } };`
- `struct let_error_t { template<class S, class F> auto operator()(S&&, F&&) const { throw 0; } };`
- `struct let_stopped_t { template<class S, class F> auto operator()(S&&, F&&) const { throw 0; } };`
- `struct bulk_t { template<class S, class Sh, class F> auto operator()(S&&, Sh, F&&) const { throw 0; } };`
- `struct split_t { template<class S> auto operator()(S&&) const { throw 0; } };`
- `struct when_all_t { template<class... Ss> auto operator()(Ss&&...) const { throw 0; } };`
- `struct when_all_with_variant_t { template<class... Ss> auto operator()(Ss&&...) const { throw 0; } };`
- `struct into_variant_t { template<class S> auto operator()(S&&) const { throw 0; } };`
- `struct stopped_as_optional_t { template<class S> auto operator()(S&&) const { throw 0; } };`
- `struct stopped_as_error_t { template<class S, class E> auto operator()(S&&, E&&) const { throw 0; } };`
- `struct on_t { template<class Sch, class S> auto operator()(Sch&&, S&&) const { throw 0; } };`
- `struct continues_on_t { template<class S, class Sch> auto operator()(S&&, Sch&&) const { throw 0; } };`
- `struct schedule_from_t { template<class Sch, class S> auto operator()(Sch&&, S&&) const { throw 0; } };`
- `struct starts_on_t { template<class Sch, class S> auto operator()(Sch&&, S&&) const { throw 0; } };`
- `struct read_env_t { template<class Q> auto operator()(Q) const { throw 0; } };`
- `struct sync_wait_t { template<class S> auto operator()(S&&) const { throw 0; } };`
- `struct sync_wait_with_variant_t { template<class S> auto operator()(S&&) const { throw 0; } };`
- `template<class Sender> auto try_associate(Sender&& s) const noexcept`
- `template<class Sender> auto wrap(Sender&& s) const noexcept`
- `~simple_counting_scope()`
- `token get_token() noexcept`
- `auto join() noexcept`
- `void close() noexcept`
- `template<class Sender> auto try_associate(Sender&& s) const noexcept`
- `template<class Sender> auto wrap(Sender&& s) const noexcept`
- `struct write_env_t { template<class S, class E> auto operator()(S&&, E&&) const { throw 0; } };`
- `struct unstoppable_t { template<class S> auto operator()(S&&) const { throw 0; } };`
- `struct execute_t { template<class Sch, class F> void operator()(Sch&&, F&&) const { throw 0; } };`
- `template<class S> auto sync_wait(S&& s)`

### Non-templates

- `struct just_stopped_t { auto operator()() const { throw 0; } };`
- `void run()`
- `void finish()`
- `auto get_scheduler()`
- `auto schedule() noexcept`
- `~system_context()`
- `system_scheduler get_scheduler() noexcept`
- `size_t max_concurrency() const noexcept`
- `~counting_scope()`
- `token get_token() noexcept`
- `auto join() noexcept`
- `void request_stop() noexcept`
- `/* stop_source */ int get_stop_source() noexcept`
- `/* stop_token */ int get_stop_token() const noexcept`
- `auto schedule() noexcept`

## `<expected>`

Templates: 104 · non-templates: 0

### Templates

- `constexpr expected()`
- `constexpr expected(const expected&)`
- `constexpr expected(expected&&) noexcept`
- `template<class U, class G> constexpr expected(const expected<U, G>&)`
- `template<class U, class G> constexpr expected(expected<U, G>&&)`
- `template<class U = T> constexpr expected(U&&)`
- `template<class G> constexpr expected(const unexpected<G>&)`
- `template<class G> constexpr expected(unexpected<G>&&)`
- `template<class... Args> constexpr explicit expected(in_place_t, Args&&...)`
- `template<class U, class... Args> constexpr explicit expected(in_place_t, initializer_list<U>, Args&&...)`
- `template<class... Args> constexpr explicit expected(unexpect_t, Args&&...)`
- `template<class U, class... Args> constexpr explicit expected(unexpect_t, initializer_list<U>, Args&&...)`
- `~expected()`
- `constexpr expected& operator=(const expected&)`
- `constexpr expected& operator=(expected&&) noexcept`
- `template<class U = T> constexpr expected& operator=(U&&)`
- `template<class G> constexpr expected& operator=(const unexpected<G>&)`
- `template<class G> constexpr expected& operator=(unexpected<G>&&)`
- `template<class... Args> constexpr T& emplace(Args&&...) noexcept`
- `template<class U, class... Args> constexpr T& emplace(initializer_list<U>, Args&&...) noexcept`
- `constexpr void swap(expected&) noexcept`
- `constexpr const T* operator->() const noexcept`
- `constexpr T* operator->() noexcept`
- `constexpr const T& operator*() const& noexcept`
- `constexpr T& operator*() & noexcept`
- `constexpr const T&& operator*() const&& noexcept`
- `constexpr T&& operator*() && noexcept`
- `constexpr explicit operator bool() const noexcept`
- `constexpr bool has_value() const noexcept`
- `constexpr T& value() &`
- `constexpr const T& value() const&`
- `constexpr T&& value() &&`
- `constexpr const T&& value() const&&`
- `constexpr E& error() & noexcept`
- `constexpr const E& error() const& noexcept`
- `constexpr E&& error() && noexcept`
- `constexpr const E&& error() const&& noexcept`
- `template<class U> constexpr T value_or(U&&) const&`
- `template<class U> constexpr T value_or(U&&) &&`
- `template<class G = E> constexpr E error_or(G&&) const&`
- `template<class G = E> constexpr E error_or(G&&) &&`
- `template<class F> constexpr auto and_then(F&&) &`
- `template<class F> constexpr auto and_then(F&&) const&`
- `template<class F> constexpr auto and_then(F&&) &&`
- `template<class F> constexpr auto and_then(F&&) const&&`
- `template<class F> constexpr auto or_else(F&&) &`
- `template<class F> constexpr auto or_else(F&&) const&`
- `template<class F> constexpr auto or_else(F&&) &&`
- `template<class F> constexpr auto or_else(F&&) const&&`
- `template<class F> constexpr auto transform(F&&) &`
- `template<class F> constexpr auto transform(F&&) const&`
- `template<class F> constexpr auto transform(F&&) &&`
- `template<class F> constexpr auto transform(F&&) const&&`
- `template<class F> constexpr auto transform_error(F&&) &`
- `template<class F> constexpr auto transform_error(F&&) const&`
- `template<class F> constexpr auto transform_error(F&&) &&`
- `template<class F> constexpr auto transform_error(F&&) const&&`
- `friend constexpr bool operator==(const expected& x, const expected<T2, E2>& y)`
- `friend constexpr bool operator==(const expected& x, const T2& v)`
- `friend constexpr bool operator==(const expected& x, const unexpected<E2>& e)`
- `constexpr expected() noexcept`
- `constexpr expected(const expected&)`
- `constexpr expected(expected&&) noexcept`
- `template<class U, class G> constexpr expected(const expected<U, G>&)`
- `template<class U, class G> constexpr expected(expected<U, G>&&)`
- `template<class G> constexpr expected(const unexpected<G>&)`
- `template<class G> constexpr expected(unexpected<G>&&)`
- `constexpr explicit expected(in_place_t) noexcept`
- `template<class... Args> constexpr explicit expected(unexpect_t, Args&&...)`
- `template<class U, class... Args> constexpr explicit expected(unexpect_t, initializer_list<U>, Args&&...)`
- `~expected()`
- `constexpr expected& operator=(const expected&)`
- `constexpr expected& operator=(expected&&) noexcept`
- `template<class G> constexpr expected& operator=(const unexpected<G>&)`
- `template<class G> constexpr expected& operator=(unexpected<G>&&)`
- `constexpr void emplace() noexcept`
- `constexpr void swap(expected&) noexcept`
- `constexpr explicit operator bool() const noexcept`
- `constexpr bool has_value() const noexcept`
- `constexpr void operator*() const noexcept`
- `constexpr void value() const&`
- `constexpr void value() &&`
- `constexpr E& error() & noexcept`
- `constexpr const E& error() const& noexcept`
- `constexpr E&& error() && noexcept`
- `constexpr const E&& error() const&& noexcept`
- `template<class G = E> constexpr E error_or(G&&) const&`
- `template<class G = E> constexpr E error_or(G&&) &&`
- `template<class F> constexpr auto and_then(F&&) &`
- `template<class F> constexpr auto and_then(F&&) const&`
- `template<class F> constexpr auto and_then(F&&) &&`
- `template<class F> constexpr auto and_then(F&&) const&&`
- `template<class F> constexpr auto or_else(F&&) &`
- `template<class F> constexpr auto or_else(F&&) const&`
- `template<class F> constexpr auto or_else(F&&) &&`
- `template<class F> constexpr auto or_else(F&&) const&&`
- `template<class F> constexpr auto transform(F&&) &`
- `template<class F> constexpr auto transform(F&&) const&`
- `template<class F> constexpr auto transform(F&&) &&`
- `template<class F> constexpr auto transform(F&&) const&&`
- `template<class F> constexpr auto transform_error(F&&) &`
- `template<class F> constexpr auto transform_error(F&&) const&`
- `template<class F> constexpr auto transform_error(F&&) &&`
- `template<class F> constexpr auto transform_error(F&&) const&&`

## `<filesystem>`

Templates: 24 · non-templates: 213

### Templates

- `template<class Source> path& operator=(const Source&)`
- `template<class Source> path& assign(const Source&)`
- `template<class InputIt> path& assign(InputIt, InputIt)`
- `path& operator/=(const path&)`
- `template<class Source> path& operator/=(const Source&)`
- `template<class Source> path& append(const Source&)`
- `template<class InputIt> path& append(InputIt, InputIt)`
- `path& operator+=(const path&)`
- `path& operator+=(const string_type&)`
- `path& operator+=(string_type_view)`
- `template<class Source> path& operator+=(const Source&)`
- `template<class CharT> path& operator+=(CharT)`
- `template<class Source> path& concat(const Source&)`
- `template<class InputIt> path& concat(InputIt, InputIt)`
- `void clear() noexcept`
- `path& make_preferred()`
- `basic_string<CharT, Traits, Allocator> string(const Allocator& a = Allocator()) const`
- `std::string string() const`
- `std::wstring wstring() const`
- `size_t operator()(const filesystem::path& p) const noexcept`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const filesystem::path&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const stacktrace_entry&, FormatContext&) const`

### Non-templates

- `path& operator+=(const value_type*)`
- `path& operator+=(value_type)`
- `path& remove_filename()`
- `path& replace_filename(const path&)`
- `path& replace_extension(const path& = path())`
- `void swap(path&) noexcept`
- `const value_type* c_str() const noexcept`
- `const string_type& native() const noexcept`
- `operator string_type() const`
- `std::u8string u8string() const`
- `std::u16string u16string() const`
- `std::u32string u32string() const`
- `std::string generic_string() const`
- `std::wstring generic_wstring() const`
- `std::u8string generic_u8string() const`
- `std::u16string generic_u16string() const`
- `std::u32string generic_u32string() const`
- `int compare(const path&) const noexcept`
- `int compare(const string_type&) const`
- `int compare(basic_string_view<value_type>) const`
- `int compare(const value_type*) const`
- `path root_name() const`
- `path root_directory() const`
- `path root_path() const`
- `path relative_path() const`
- `path parent_path() const`
- `path filename() const`
- `path stem() const`
- `path extension() const`
- `[[nodiscard]] bool empty() const noexcept`
- `bool has_root_path() const`
- `bool has_root_name() const`
- `bool has_root_directory() const`
- `bool has_relative_path() const`
- `bool has_parent_path() const`
- `bool has_filename() const`
- `bool has_stem() const`
- `bool has_extension() const`
- `bool is_absolute() const`
- `bool is_relative() const`
- `path lexically_normal() const`
- `path lexically_relative(const path&) const`
- `path lexically_proximate(const path&) const`
- `const path& operator*() const`
- `const path* operator->() const`
- `iterator& operator++()`
- `iterator& operator--()`
- `iterator begin() const`
- `iterator end() const`
- `friend bool operator==(const path&, const path&) noexcept`
- `friend strong_ordering operator<=>(const path&, const path&) noexcept`
- `friend path operator/(const path&, const path&)`
- `const path& path1() const noexcept`
- `const path& path2() const noexcept`
- `file_type type() const noexcept`
- `perms permissions() const noexcept`
- `void type(file_type) noexcept`
- `void permissions(perms) noexcept`
- `explicit directory_entry(const filesystem::path&)`
- `directory_entry(const filesystem::path&, error_code&)`
- `void assign(const filesystem::path&)`
- `void assign(const filesystem::path&, error_code&)`
- `void replace_filename(const filesystem::path&)`
- `void replace_filename(const filesystem::path&, error_code&)`
- `void refresh()`
- `void refresh(error_code&) noexcept`
- `const filesystem::path& path() const noexcept`
- `operator const filesystem::path&() const noexcept`
- `bool exists() const`
- `bool exists(error_code&) const noexcept`
- `bool is_block_file() const`
- `bool is_block_file(error_code&) const noexcept`
- `bool is_character_file() const`
- `bool is_character_file(error_code&) const noexcept`
- `bool is_directory() const`
- `bool is_directory(error_code&) const noexcept`
- `bool is_fifo() const`
- `bool is_fifo(error_code&) const noexcept`
- `bool is_other() const`
- `bool is_other(error_code&) const noexcept`
- `bool is_regular_file() const`
- `bool is_regular_file(error_code&) const noexcept`
- `bool is_socket() const`
- `bool is_socket(error_code&) const noexcept`
- `bool is_symlink() const`
- `bool is_symlink(error_code&) const noexcept`
- `uintmax_t file_size() const`
- `uintmax_t file_size(error_code&) const noexcept`
- `uintmax_t hard_link_count() const`
- `uintmax_t hard_link_count(error_code&) const noexcept`
- `file_time_type last_write_time() const`
- `file_time_type last_write_time(error_code&) const noexcept`
- `file_status status() const`
- `file_status status(error_code&) const noexcept`
- `file_status symlink_status() const`
- `file_status symlink_status(error_code&) const noexcept`
- `explicit directory_iterator(const path&)`
- `directory_iterator(const path&, directory_options)`
- `directory_iterator(const path&, error_code&)`
- `directory_iterator(const path&, directory_options, error_code&)`
- `const directory_entry& operator*() const`
- `const directory_entry* operator->() const`
- `directory_iterator& operator++()`
- `directory_iterator& increment(error_code&)`
- `explicit recursive_directory_iterator(const path&)`
- `recursive_directory_iterator(const path&, directory_options)`
- `recursive_directory_iterator(const path&, directory_options, error_code&)`
- `recursive_directory_iterator(const path&, error_code&)`
- `int depth() const`
- `bool recursion_pending() const`
- `directory_options options() const`
- `void pop()`
- `void pop(error_code&)`
- `void disable_recursion_pending()`
- `const directory_entry& operator*() const`
- `const directory_entry* operator->() const`
- `recursive_directory_iterator& operator++()`
- `recursive_directory_iterator& increment(error_code&)`
- `path absolute(const path&)`
- `path canonical(const path&)`
- `path weakly_canonical(const path&)`
- `path relative(const path&, const path& = current_path())`
- `path proximate(const path&, const path& = current_path())`
- `void copy(const path&, const path&)`
- `void copy(const path&, const path&, copy_options)`
- `bool copy_file(const path&, const path&)`
- `bool copy_file(const path&, const path&, copy_options)`
- `void copy_symlink(const path&, const path&)`
- `bool create_directories(const path&)`
- `bool create_directory(const path&)`
- `bool create_directory(const path&, const path&)`
- `void create_directory_symlink(const path&, const path&)`
- `void create_hard_link(const path&, const path&)`
- `void create_symlink(const path&, const path&)`
- `path current_path()`
- `void current_path(const path&)`
- `bool exists(file_status) noexcept`
- `bool exists(const path&)`
- `bool equivalent(const path&, const path&)`
- `uintmax_t file_size(const path&)`
- `uintmax_t hard_link_count(const path&)`
- `bool is_block_file(const path&)`
- `bool is_character_file(const path&)`
- `bool is_directory(file_status) noexcept`
- `bool is_directory(const path&)`
- `bool is_empty(const path&)`
- `bool is_fifo(const path&)`
- `bool is_other(const path&)`
- `bool is_regular_file(file_status) noexcept`
- `bool is_regular_file(const path&)`
- `bool is_socket(const path&)`
- `bool is_symlink(file_status) noexcept`
- `bool is_symlink(const path&)`
- `file_time_type last_write_time(const path&)`
- `void last_write_time(const path&, file_time_type)`
- `void permissions(const path&, perms, perm_options = perm_options::replace)`
- `path read_symlink(const path&)`
- `bool remove(const path&)`
- `uintmax_t remove_all(const path&)`
- `void rename(const path&, const path&)`
- `void resize_file(const path&, uintmax_t)`
- `space_info space(const path&)`
- `file_status status(const path&)`
- `file_status symlink_status(const path&)`
- `path temp_directory_path()`
- `path temp_directory_path(error_code&)`
- `bool status_known(file_status) noexcept`
- `path absolute(const path&, error_code&)`
- `path canonical(const path&, error_code&)`
- `path weakly_canonical(const path&, error_code&)`
- `path relative(const path&, error_code&)`
- `path relative(const path&, const path&, error_code&)`
- `path proximate(const path&, error_code&)`
- `path proximate(const path&, const path&, error_code&)`
- `void copy(const path&, const path&, error_code&)`
- `void copy(const path&, const path&, copy_options, error_code&)`
- `bool copy_file(const path&, const path&, error_code&)`
- `bool copy_file(const path&, const path&, copy_options, error_code&)`
- `void copy_symlink(const path&, const path&, error_code&) noexcept`
- `bool create_directories(const path&, error_code&) noexcept`
- `bool create_directory(const path&, error_code&) noexcept`
- `bool create_directory(const path&, const path&, error_code&) noexcept`
- `void create_directory_symlink(const path&, const path&, error_code&) noexcept`
- `void create_hard_link(const path&, const path&, error_code&) noexcept`
- `void create_symlink(const path&, const path&, error_code&) noexcept`
- `path current_path(error_code&)`
- `void current_path(const path&, error_code&) noexcept`
- `bool exists(const path&, error_code&) noexcept`
- `bool equivalent(const path&, const path&, error_code&) noexcept`
- `uintmax_t file_size(const path&, error_code&) noexcept`
- `uintmax_t hard_link_count(const path&, error_code&) noexcept`
- `bool is_block_file(const path&, error_code&) noexcept`
- `bool is_character_file(const path&, error_code&) noexcept`
- `bool is_directory(const path&, error_code&) noexcept`
- `bool is_empty(const path&, error_code&) noexcept`
- `bool is_fifo(const path&, error_code&) noexcept`
- `bool is_other(const path&, error_code&) noexcept`
- `bool is_regular_file(const path&, error_code&) noexcept`
- `bool is_socket(const path&, error_code&) noexcept`
- `bool is_symlink(const path&, error_code&) noexcept`
- `file_time_type last_write_time(const path&, error_code&) noexcept`
- `void last_write_time(const path&, file_time_type, error_code&) noexcept`
- `void permissions(const path&, perms, error_code&) noexcept`
- `void permissions(const path&, perms, perm_options, error_code&) noexcept`
- `path read_symlink(const path&, error_code&)`
- `bool remove(const path&, error_code&) noexcept`
- `uintmax_t remove_all(const path&, error_code&)`
- `void rename(const path&, const path&, error_code&) noexcept`
- `void resize_file(const path&, uintmax_t, error_code&) noexcept`
- `space_info space(const path&, error_code&) noexcept`
- `file_status status(const path&, error_code&) noexcept`
- `file_status symlink_status(const path&, error_code&) noexcept`
- `size_t hash_value(const path&) noexcept`

## `<flat_map>`

Templates: 55 · non-templates: 1

### Templates

- `flat_map(key_container_type, mapped_container_type, const Compare& = Compare())`
- `flat_map(sorted_unique_t, key_container_type, mapped_container_type, const Compare& = Compare())`
- `explicit flat_map(const Compare&)`
- `template<class InputIt> flat_map(InputIt, InputIt, const Compare& = Compare())`
- `flat_map(initializer_list<value_type>, const Compare& = Compare())`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `mapped_type& operator[](const key_type&)`
- `mapped_type& operator[](key_type&&)`
- `mapped_type& at(const key_type&)`
- `const mapped_type& at(const key_type&) const`
- `template<class... Args> pair<iterator, bool> emplace(Args&&...)`
- `pair<iterator, bool> insert(const value_type&)`
- `pair<iterator, bool> insert(value_type&&)`
- `template<class InputIt> void insert(InputIt, InputIt)`
- `void insert(initializer_list<value_type>)`
- `template<class... Args> pair<iterator, bool> try_emplace(const key_type&, Args&&...)`
- `template<class M> pair<iterator, bool> insert_or_assign(const key_type&, M&&)`
- `containers extract() &&`
- `void replace(key_container_type, mapped_container_type)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(flat_map&) noexcept`
- `void clear() noexcept`
- `key_compare key_comp() const`
- `value_compare value_comp() const`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `const key_container_type& keys() const noexcept`
- `const mapped_container_type& values() const noexcept`
- `typename flat_map<Key, T, Compare, KeyContainer, MappedContainer>::size_type erase_if(flat_map<Key, T, Compare, KeyContainer, MappedContainer>&, Predicate)`
- `explicit flat_multimap(const Compare&)`
- `template<class InputIt> flat_multimap(InputIt, InputIt, const Compare& = Compare())`
- `iterator begin() noexcept`
- `iterator end() noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `template<class... Args> iterator emplace(Args&&...)`
- `iterator insert(const value_type&)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(flat_multimap&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `typename flat_multimap<Key, T, Compare, KeyContainer, MappedContainer>::size_type erase_if(flat_multimap<Key, T, Compare, KeyContainer, MappedContainer>&, Predicate)`

### Non-templates

- `bool operator()(const_reference, const_reference) const`

## `<flat_set>`

Templates: 45 · non-templates: 0

### Templates

- `explicit flat_set(const Compare&)`
- `flat_set(container_type)`
- `flat_set(sorted_unique_t, container_type)`
- `template<class InputIt> flat_set(InputIt, InputIt, const Compare& = Compare())`
- `flat_set(initializer_list<value_type>, const Compare& = Compare())`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `template<class... Args> pair<iterator, bool> emplace(Args&&...)`
- `pair<iterator, bool> insert(const value_type&)`
- `pair<iterator, bool> insert(value_type&&)`
- `template<class InputIt> void insert(InputIt, InputIt)`
- `void insert(initializer_list<value_type>)`
- `container_type extract() &&`
- `void replace(container_type)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(flat_set&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `typename flat_set<Key, Compare, KeyContainer>::size_type erase_if(flat_set<Key, Compare, KeyContainer>&, Predicate)`
- `explicit flat_multiset(const Compare&)`
- `template<class InputIt> flat_multiset(InputIt, InputIt, const Compare& = Compare())`
- `iterator begin() noexcept`
- `iterator end() noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `template<class... Args> iterator emplace(Args&&...)`
- `iterator insert(const value_type&)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(flat_multiset&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `typename flat_multiset<Key, Compare, KeyContainer>::size_type erase_if(flat_multiset<Key, Compare, KeyContainer>&, Predicate)`

## `<format>`

Templates: 66 · non-templates: 3

### Templates

- `constexpr auto parse(basic_format_parse_context<CharT>& pc) { throw 0; } \`
- `template<class FormatContext> auto format(T, FormatContext& fc) const { throw 0; } \`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `template<class FormatContext> auto format(const CharT*, FormatContext&) const`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `template<class FormatContext> auto format(const CharT*, FormatContext&) const`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `template<class FormatContext> auto format(const CharT*, FormatContext&) const`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `auto format(const basic_string<CharT, Traits, Allocator>&, FormatContext&) const`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `auto format(basic_string_view<CharT, Traits>, FormatContext&) const`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `template<class FormatContext> auto format(T*, FormatContext&) const`
- `constexpr auto parse(basic_format_parse_context<CharT>&)`
- `template<class FormatContext> auto format(nullptr_t, FormatContext&) const`
- `constexpr formatter<T, CharT>& underlying() noexcept`
- `constexpr const formatter<T, CharT>& underlying() const noexcept`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class R, class FormatContext> auto format(R&&, FormatContext&) const`
- `constexpr explicit basic_format_parse_context(basic_string_view<CharT> fmt) noexcept`
- `constexpr const_iterator begin() const noexcept`
- `constexpr const_iterator end() const noexcept`
- `constexpr void advance_to(const_iterator it)`
- `constexpr size_t next_arg_id()`
- `constexpr void check_arg_id(size_t id)`
- `void format(basic_format_parse_context<typename Context::char_type>& pc, Context& fc) const`
- `explicit operator bool() const noexcept`
- `basic_format_args(const format_arg_store<Context, Args...>&) noexcept`
- `basic_format_arg<Context> get(size_t i) const noexcept`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const pair<Ts...>&, FormatContext&) const`
- `constexpr void set_separator(basic_string_view<CharT>)`
- `constexpr void set_brackets(basic_string_view<CharT>, basic_string_view<CharT>)`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const tuple<Ts...>&, FormatContext&) const`
- `constexpr void set_separator(basic_string_view<CharT>)`
- `constexpr void set_brackets(basic_string_view<CharT>, basic_string_view<CharT>)`
- `decltype(auto) visit_format_arg(Visitor&& vis, basic_format_arg<Context> arg)`
- `iterator out()`
- `void advance_to(iterator it)`
- `basic_format_arg<basic_format_context> arg(size_t id) const noexcept`
- `format_arg_store<Context, Args...> make_format_args(Args&&... args)`
- `format_arg_store<wformat_context, Args...> make_wformat_args(Args&&... args)`
- `string format(format_string<Args...> fmt, Args&&... args)`
- `wstring format(wformat_string<Args...> fmt, Args&&... args)`
- `string format(const locale& loc, format_string<Args...> fmt, Args&&... args)`
- `Out format_to(Out out, format_string<Args...> fmt, Args&&... args)`
- `Out format_to(Out out, wformat_string<Args...> fmt, Args&&... args)`
- `format_to_n_result<Out> format_to_n(Out out, ptrdiff_t n, format_string<Args...> fmt, Args&&... args)`
- `size_t formatted_size(format_string<Args...> fmt, Args&&... args)`
- `size_t formatted_size(wformat_string<Args...> fmt, Args&&... args)`
- `string vformat(string_view fmt, format_args args)`
- `template<class Out> Out vformat_to(Out out, string_view fmt, format_args args)`
- `template<class Out> Out vformat_to(Out out, wstring_view fmt, wformat_args args)`
- `template<class Out> Out vformat_to(Out out, const locale& loc, string_view fmt, format_args args)`
- `template<class Out> Out vformat_to(Out out, const locale& loc, wstring_view fmt, wformat_args args)`
- `format_to_n_result<Out> vformat_to_n(Out out, ptrdiff_t n, string_view fmt, format_args args)`
- `format_to_n_result<Out> vformat_to_n(Out out, ptrdiff_t n, wstring_view fmt, wformat_args args)`
- `Out format_to(Out out, const locale& loc, format_string<Args...> fmt, Args&&... args)`
- `Out format_to(Out out, const locale& loc, wformat_string<Args...> fmt, Args&&... args)`
- `format_to_n_result<Out> format_to_n(Out out, ptrdiff_t n, const locale& loc, format_string<Args...> fmt, Args&&... args)`
- `size_t formatted_size(const locale& loc, format_string<Args...> fmt, Args&&... args)`
- `size_t formatted_size(const locale& loc, wformat_string<Args...> fmt, Args&&... args)`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(E, FormatContext&) const`

### Non-templates

- `string vformat(const locale& loc, string_view fmt, format_args args)`
- `wstring vformat(wstring_view fmt, wformat_args args)`
- `wstring vformat(const locale& loc, wstring_view fmt, wformat_args args)`

## `<forward_list>`

Templates: 66 · non-templates: 0

### Templates

- `explicit forward_list(const Allocator&)`
- `explicit forward_list(size_type, const Allocator& = Allocator())`
- `forward_list(size_type, const T&, const Allocator& = Allocator())`
- `template<class InputIt> forward_list(InputIt, InputIt, const Allocator& = Allocator())`
- `forward_list(const forward_list&)`
- `forward_list(forward_list&&) noexcept`
- `forward_list(initializer_list<T>, const Allocator& = Allocator())`
- `~forward_list()`
- `forward_list& operator=(const forward_list&)`
- `forward_list& operator=(forward_list&&) noexcept`
- `forward_list& operator=(initializer_list<T>)`
- `template<class InputIt> void assign(InputIt, InputIt)`
- `void assign(size_type, const T&)`
- `void assign(initializer_list<T>)`
- `allocator_type get_allocator() const noexcept`
- `iterator before_begin() noexcept`
- `const_iterator before_begin() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cbefore_begin() const noexcept`
- `const_iterator cend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type max_size() const noexcept`
- `reference front()`
- `const_reference front() const`
- `template<class... Args> reference emplace_front(Args&&...)`
- `void push_front(const T&)`
- `void push_front(T&&)`
- `void pop_front()`
- `template<class... Args> iterator emplace_after(const_iterator, Args&&...)`
- `iterator insert_after(const_iterator, const T&)`
- `iterator insert_after(const_iterator, T&&)`
- `iterator insert_after(const_iterator, size_type, const T&)`
- `template<class InputIt> iterator insert_after(const_iterator, InputIt, InputIt)`
- `iterator insert_after(const_iterator, initializer_list<T>)`
- `iterator erase_after(const_iterator)`
- `iterator erase_after(const_iterator, const_iterator)`
- `void resize(size_type)`
- `void resize(size_type, const T&)`
- `void swap(forward_list&) noexcept`
- `void clear() noexcept`
- `void splice_after(const_iterator, forward_list&)`
- `void splice_after(const_iterator, forward_list&&)`
- `void splice_after(const_iterator, forward_list&, const_iterator)`
- `void splice_after(const_iterator, forward_list&&, const_iterator)`
- `void splice_after(const_iterator, forward_list&, const_iterator, const_iterator)`
- `void splice_after(const_iterator, forward_list&&, const_iterator, const_iterator)`
- `size_type remove(const T&)`
- `template<class Predicate> size_type remove_if(Predicate)`
- `size_type unique()`
- `template<class BinaryPredicate> size_type unique(BinaryPredicate)`
- `void merge(forward_list&)`
- `void merge(forward_list&&)`
- `template<class Compare> void merge(forward_list&, Compare)`
- `template<class Compare> void merge(forward_list&&, Compare)`
- `void sort()`
- `template<class Compare> void sort(Compare)`
- `void reverse() noexcept`
- `bool operator==(const forward_list<T, Allocator>&, const forward_list<T, Allocator>&)`
- `auto operator<=>(const forward_list<T, Allocator>&, const forward_list<T, Allocator>&)`
- `void swap(forward_list<T, Allocator>&, forward_list<T, Allocator>&) noexcept`
- `typename forward_list<T, Allocator>::size_type erase(forward_list<T, Allocator>&, const U&)`
- `typename forward_list<T, Allocator>::size_type erase_if(forward_list<T, Allocator>&, Predicate)`

## `<fstream>`

Templates: 45 · non-templates: 0

### Templates

- `basic_filebuf()`
- `basic_filebuf(basic_filebuf&&)`
- `basic_filebuf& operator=(basic_filebuf&&)`
- `void swap(basic_filebuf&)`
- `bool is_open() const`
- `basic_filebuf* open(const char*, ios_base::openmode)`
- `basic_filebuf* open(const string&, ios_base::openmode)`
- `basic_filebuf* open(const filesystem::path&, ios_base::openmode)`
- `basic_filebuf* close()`
- `explicit basic_ifstream(const char* s, ios_base::openmode mode = ios_base::in) : basic_istream<CharT, Traits>(nullptr)`
- `explicit basic_ifstream(const string& s, ios_base::openmode mode = ios_base::in) : basic_istream<CharT, Traits>(nullptr)`
- `explicit basic_ifstream(const filesystem::path&, ios_base::openmode = ios_base::in) : basic_istream<CharT, Traits>(nullptr)`
- `basic_ifstream(basic_ifstream&& other) : basic_istream<CharT, Traits>(nullptr)`
- `basic_ifstream& operator=(basic_ifstream&&)`
- `void swap(basic_ifstream&)`
- `basic_filebuf<CharT, Traits>* rdbuf() const`
- `bool is_open() const`
- `void open(const char*, ios_base::openmode = ios_base::in)`
- `void open(const string&, ios_base::openmode = ios_base::in)`
- `void open(const filesystem::path&, ios_base::openmode = ios_base::in)`
- `void close()`
- `explicit basic_ofstream(const char* s, ios_base::openmode mode = ios_base::out) : basic_ostream<CharT, Traits>(nullptr)`
- `explicit basic_ofstream(const string& s, ios_base::openmode mode = ios_base::out) : basic_ostream<CharT, Traits>(nullptr)`
- `explicit basic_ofstream(const filesystem::path&, ios_base::openmode = ios_base::out) : basic_ostream<CharT, Traits>(nullptr)`
- `basic_ofstream(basic_ofstream&&) : basic_ostream<CharT, Traits>(nullptr)`
- `basic_ofstream& operator=(basic_ofstream&&)`
- `void swap(basic_ofstream&)`
- `basic_filebuf<CharT, Traits>* rdbuf() const`
- `bool is_open() const`
- `void open(const char*, ios_base::openmode = ios_base::out)`
- `void open(const string&, ios_base::openmode = ios_base::out)`
- `void open(const filesystem::path&, ios_base::openmode = ios_base::out)`
- `void close()`
- `explicit basic_fstream(const char* s, ios_base::openmode mode = ios_base::in | ios_base::out) : basic_iostream<CharT, Traits>(nullptr)`
- `explicit basic_fstream(const string& s, ios_base::openmode mode = ios_base::in | ios_base::out) : basic_iostream<CharT, Traits>(nullptr)`
- `explicit basic_fstream(const filesystem::path&, ios_base::openmode = ios_base::in | ios_base::out) : basic_iostream<CharT, Traits>(nullptr)`
- `basic_fstream(basic_fstream&&) : basic_iostream<CharT, Traits>(nullptr)`
- `basic_fstream& operator=(basic_fstream&&)`
- `void swap(basic_fstream&)`
- `basic_filebuf<CharT, Traits>* rdbuf() const`
- `bool is_open() const`
- `void open(const char*, ios_base::openmode = ios_base::in | ios_base::out)`
- `void open(const string&, ios_base::openmode = ios_base::in | ios_base::out)`
- `void open(const filesystem::path&, ios_base::openmode = ios_base::in | ios_base::out)`
- `void close()`

## `<functional>`

Templates: 65 · non-templates: 0

### Templates

- `noexcept(is_nothrow_invocable_v<F, Args...>)`
- `noexcept(is_nothrow_invocable_r_v<R, F, Args...>)`
- `constexpr invoke_result_t<T&, ArgTypes...> operator()(ArgTypes&&... args) const`
- `function(const function&)`
- `function(function&&) noexcept`
- `template<class F> function(F)`
- `~function()`
- `function& operator=(const function&)`
- `function& operator=(function&&)`
- `function& operator=(nullptr_t) noexcept`
- `template<class F> function& operator=(F&&)`
- `template<class F> function& operator=(reference_wrapper<F>) noexcept`
- `void swap(function&) noexcept`
- `explicit operator bool() const noexcept`
- `R operator()(Args...) const`
- `const type_info& target_type() const noexcept`
- `template<class T> T* target() noexcept`
- `template<class T> const T* target() const noexcept`
- `move_only_function(move_only_function&&) noexcept`
- `template<class F> move_only_function(F&&)`
- `template<class T, class... A> explicit move_only_function(in_place_type_t<T>, A&&...)`
- `~move_only_function()`
- `move_only_function& operator=(move_only_function&&)`
- `move_only_function& operator=(nullptr_t) noexcept`
- `template<class F> move_only_function& operator=(F&&)`
- `void swap(move_only_function&) noexcept`
- `explicit operator bool() const noexcept`
- `R operator()(Args...)`
- `template<class F> function_ref(F&&) noexcept`
- `R operator()(Args...) const`
- `size_t operator()(const T& key) const noexcept`
- `template<> struct hash<float> { size_t operator()(float v) const noexcept { throw 0; } };`
- `template<> struct hash<double> { size_t operator()(double v) const noexcept { throw 0; } };`
- `template<> struct hash<long double> { size_t operator()(long double v) const noexcept { throw 0; } };`
- `auto bind_front(T&& f, U&&... args)`
- `auto bind_back(T&& f, U&&... args)`
- `auto bind(F&& f, BoundArgs&&... args)`
- `auto bind(F&& f, BoundArgs&&... args)`
- `template<class R, class T> auto mem_fn(R T::*pm) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...)) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...) const) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...) volatile) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...) const volatile) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...) &) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...) &&) noexcept`
- `template<class R, class T, class... Args> auto mem_fn(R (T::*pm)(Args...) noexcept) noexcept`
- `auto not_fn(F&& f)`
- `template<class F> function_ref(F&&) noexcept`
- `template<class F> function_ref(/* nontype_t<F> */ int) noexcept`
- `template<class F, class U> function_ref(/* nontype_t<F> */ int, U&&) noexcept`
- `R operator()(Args... args) const`
- `template<class F> function_ref(F&&) noexcept`
- `R operator()(Args... args) const noexcept`
- `copyable_function(const copyable_function&)`
- `copyable_function(copyable_function&&) noexcept`
- `template<class F> copyable_function(F&&)`
- `template<class T, class... CArgs> explicit copyable_function(in_place_type_t<T>, CArgs&&...)`
- `copyable_function& operator=(const copyable_function&)`
- `copyable_function& operator=(copyable_function&&) noexcept`
- `copyable_function& operator=(nullptr_t) noexcept`
- `template<class F> copyable_function& operator=(F&&)`
- `~copyable_function()`
- `void swap(copyable_function&) noexcept`
- `explicit operator bool() const noexcept`
- `R operator()(Args... args)`

## `<future>`

Templates: 46 · non-templates: 0

### Templates

- `template<class Alloc> promise(allocator_arg_t, const Alloc&)`
- `promise(promise&&) noexcept`
- `~promise()`
- `promise& operator=(promise&&) noexcept`
- `void swap(promise&) noexcept`
- `future<R> get_future()`
- `void set_value(const R&)`
- `void set_value(R&&)`
- `void set_exception(exception_ptr)`
- `void set_value_at_thread_exit(const R&)`
- `void set_value_at_thread_exit(R&&)`
- `void set_exception_at_thread_exit(exception_ptr)`
- `void swap(promise&) noexcept`
- `future<R&> get_future()`
- `void set_value(R&)`
- `void set_exception(exception_ptr)`
- `void swap(promise&) noexcept`
- `future<void> get_future()`
- `void set_value()`
- `void set_exception(exception_ptr)`
- `future(future&&) noexcept`
- `~future()`
- `future& operator=(future&&) noexcept`
- `shared_future<R> share() noexcept`
- `R get()`
- `bool valid() const noexcept`
- `void wait() const`
- `future_status wait_for(const chrono::duration<Rep, Period>&) const`
- `future_status wait_until(const chrono::time_point<Clock, Duration>&) const`
- `shared_future(future<R>&&) noexcept`
- `const R& get() const`
- `bool valid() const noexcept`
- `void wait() const`
- `future_status wait_for(const chrono::duration<Rep, Period>&) const`
- `future_status wait_until(const chrono::time_point<Clock, Duration>&) const`
- `template<class F> explicit packaged_task(F&&)`
- `packaged_task(packaged_task&&) noexcept`
- `packaged_task& operator=(packaged_task&&) noexcept`
- `bool valid() const noexcept`
- `void swap(packaged_task&) noexcept`
- `future<R> get_future()`
- `void operator()(Args...)`
- `void make_ready_at_thread_exit(Args...)`
- `void reset()`
- `auto async(F&& f, Args&&... args)`
- `auto async(launch policy, F&& f, Args&&... args)`

## `<generator>`

Templates: 8 · non-templates: 7

### Templates

- `auto yield_value(generator<R2, V2, Alloc2>&& g) noexcept`
- `auto yield_value(ranges::elements_of<generator<R2, V2, Alloc2>&&, Unused>) noexcept`
- `auto yield_value(ranges::elements_of<R2, Alloc2>)`
- `generator(generator&& other) noexcept`
- `~generator()`
- `generator& operator=(generator other) noexcept`
- `iterator begin()`
- `generator(coroutine_handle<promise_type>) noexcept`

### Non-templates

- `generator get_return_object() noexcept`
- `suspend_always yield_value(yielded val) noexcept`
- `auto yield_value(const remove_reference_t<yielded>& lval)`
- `void unhandled_exception()`
- `Ref operator*() const noexcept(is_nothrow_copy_constructible_v<Ref>)`
- `iterator& operator++()`
- `friend bool operator==(const iterator&, default_sentinel_t)`

## `<hazard_pointer>`

Templates: 7 · non-templates: 8

### Templates

- `void retire(D d = D()) noexcept`
- `void retire(hazard_pointer_domain& domain, D d = D()) noexcept`
- `template<class T> T* protect(const atomic<T*>& src) noexcept`
- `template<class T> bool try_protect(T*& ptr, const atomic<T*>& src) noexcept`
- `template<class T> void reset_protection(const T* ptr) noexcept`
- `void reset_protection(nullptr_t = nullptr) noexcept`
- `void swap(hazard_pointer&) noexcept`

### Non-templates

- `hazard_pointer_domain& hazard_pointer_default_domain() noexcept`
- `void hazard_pointer_clean_up(hazard_pointer_domain& = hazard_pointer_default_domain()) noexcept`
- `hazard_pointer(hazard_pointer&&) noexcept`
- `hazard_pointer& operator=(hazard_pointer&&) noexcept`
- `~hazard_pointer()`
- `[[nodiscard]] bool empty() const noexcept`
- `hazard_pointer make_hazard_pointer()`
- `hazard_pointer make_hazard_pointer(hazard_pointer_domain&)`

## `<inplace_vector>`

Templates: 69 · non-templates: 0

### Templates

- `constexpr explicit inplace_vector(size_type)`
- `constexpr inplace_vector(size_type, const T&)`
- `template<class InputIt> constexpr inplace_vector(InputIt, InputIt)`
- `template<class R> constexpr inplace_vector(ranges::from_range_t, R&&)`
- `constexpr inplace_vector(const inplace_vector&)`
- `constexpr inplace_vector(inplace_vector&&) noexcept(N == 0 || is_nothrow_move_constructible_v<T>)`
- `constexpr inplace_vector(initializer_list<T>)`
- `constexpr ~inplace_vector()`
- `constexpr inplace_vector& operator=(const inplace_vector&)`
- `constexpr inplace_vector& operator=(inplace_vector&&) noexcept(N == 0 || (is_nothrow_move_assignable_v<T> && is_nothrow_move_constructible_v<T>))`
- `constexpr inplace_vector& operator=(initializer_list<T>)`
- `template<class InputIt> constexpr void assign(InputIt, InputIt)`
- `constexpr void assign(size_type, const T&)`
- `constexpr void assign(initializer_list<T>)`
- `template<class R> constexpr void assign_range(R&&)`
- `constexpr iterator begin() noexcept`
- `constexpr const_iterator begin() const noexcept`
- `constexpr iterator end() noexcept`
- `constexpr const_iterator end() const noexcept`
- `constexpr reverse_iterator rbegin() noexcept`
- `constexpr const_reverse_iterator rbegin() const noexcept`
- `constexpr reverse_iterator rend() noexcept`
- `constexpr const_reverse_iterator rend() const noexcept`
- `constexpr const_iterator cbegin() const noexcept`
- `constexpr const_iterator cend() const noexcept`
- `constexpr const_reverse_iterator crbegin() const noexcept`
- `constexpr const_reverse_iterator crend() const noexcept`
- `[[nodiscard]] constexpr bool empty() const noexcept`
- `constexpr size_type size() const noexcept`
- `constexpr void resize(size_type)`
- `constexpr void resize(size_type, const T&)`
- `static constexpr void reserve(size_type)`
- `constexpr reference operator[](size_type)`
- `constexpr const_reference operator[](size_type) const`
- `constexpr reference at(size_type)`
- `constexpr const_reference at(size_type) const`
- `constexpr reference front()`
- `constexpr const_reference front() const`
- `constexpr reference back()`
- `constexpr const_reference back() const`
- `constexpr T* data() noexcept`
- `constexpr const T* data() const noexcept`
- `template<class... Args> constexpr reference emplace_back(Args&&...)`
- `template<class... Args> constexpr T* try_emplace_back(Args&&...)`
- `template<class... Args> constexpr reference unchecked_emplace_back(Args&&...)`
- `constexpr reference push_back(const T&)`
- `constexpr reference push_back(T&&)`
- `constexpr T* try_push_back(const T&)`
- `constexpr T* try_push_back(T&&)`
- `constexpr reference unchecked_push_back(const T&)`
- `constexpr reference unchecked_push_back(T&&)`
- `template<class R> constexpr void append_range(R&&)`
- `template<class R> constexpr /* iterator */ auto try_append_range(R&&)`
- `constexpr void pop_back()`
- `template<class... Args> constexpr iterator emplace(const_iterator, Args&&...)`
- `constexpr iterator insert(const_iterator, const T&)`
- `constexpr iterator insert(const_iterator, T&&)`
- `constexpr iterator insert(const_iterator, size_type, const T&)`
- `template<class InputIt> constexpr iterator insert(const_iterator, InputIt, InputIt)`
- `constexpr iterator insert(const_iterator, initializer_list<T>)`
- `template<class R> constexpr iterator insert_range(const_iterator, R&&)`
- `constexpr iterator erase(const_iterator)`
- `constexpr iterator erase(const_iterator, const_iterator)`
- `constexpr void swap(inplace_vector&) noexcept(N == 0 || (is_nothrow_swappable_v<T> && is_nothrow_move_constructible_v<T>))`
- `constexpr void clear() noexcept`
- `friend constexpr bool operator==(const inplace_vector&, const inplace_vector&)`
- `friend constexpr auto operator<=>(const inplace_vector&, const inplace_vector&)`
- `constexpr typename inplace_vector<T, N>::size_type erase(inplace_vector<T, N>&, const U&)`
- `constexpr typename inplace_vector<T, N>::size_type erase_if(inplace_vector<T, N>&, Predicate)`

## `<iomanip>`

Templates: 9 · non-templates: 0

### Templates

- `template<class MoneyT> auto get_money(MoneyT& mon, bool intl = false)`
- `template<class MoneyT> auto put_money(const MoneyT& mon, bool intl = false)`
- `template<class CharT> auto get_time(struct tm* tmb, const CharT* fmt)`
- `template<class CharT> auto put_time(const struct tm* tmb, const CharT* fmt)`
- `template<class CharT> auto quoted(const CharT* s, CharT delim = CharT('"'), CharT escape = CharT('\\'))`
- `auto quoted(const basic_string<CharT, Traits, Allocator>& s, CharT delim = CharT('"'), CharT escape = CharT('\\'))`
- `auto quoted(basic_string<CharT, Traits, Allocator>& s, CharT delim = CharT('"'), CharT escape = CharT('\\'))`
- `auto quoted(basic_string_view<CharT, Traits> s, CharT delim = CharT('"'), CharT escape = CharT('\\'))`
- `basic_ostream<CharT, Traits>& operator<<(basic_ostream<CharT, Traits>& os, const __setw&)`

## `<ios>`

Templates: 23 · non-templates: 14

### Templates

- `State state() const`
- `void state(State)`
- `explicit operator bool() const`
- `bool operator!() const`
- `iostate rdstate() const`
- `void clear(iostate = goodbit)`
- `void setstate(iostate state)`
- `bool good() const`
- `bool eof() const`
- `bool fail() const`
- `bool bad() const`
- `iostate exceptions() const`
- `void exceptions(iostate)`
- `basic_ios(basic_streambuf<CharT, Traits>* sb)`
- `basic_ostream<CharT, Traits>* tie() const`
- `basic_ostream<CharT, Traits>* tie(basic_ostream<CharT, Traits>*)`
- `basic_streambuf<CharT, Traits>* rdbuf() const`
- `basic_streambuf<CharT, Traits>* rdbuf(basic_streambuf<CharT, Traits>*)`
- `basic_ios& copyfmt(const basic_ios&)`
- `char_type fill() const`
- `char_type fill(char_type)`
- `char narrow(char_type, char) const`
- `char_type widen(char) const`

### Non-templates

- `fmtflags flags() const`
- `fmtflags flags(fmtflags)`
- `fmtflags setf(fmtflags)`
- `fmtflags setf(fmtflags, fmtflags)`
- `void unsetf(fmtflags)`
- `streamsize precision() const`
- `streamsize precision(streamsize)`
- `streamsize width() const`
- `streamsize width(streamsize)`
- `static int xalloc()`
- `long& iword(int)`
- `void*& pword(int)`
- `void register_callback(event_callback, int)`
- `static bool sync_with_stdio(bool = true)`

## `<istream>`

Templates: 47 · non-templates: 0

### Templates

- `explicit basic_istream(basic_streambuf<CharT, Traits>* sb)`
- `basic_istream& operator>>(basic_istream& (*pf)(basic_istream&))`
- `basic_istream& operator>>(basic_ios<CharT, Traits>& (*pf)(basic_ios<CharT, Traits>&))`
- `basic_istream& operator>>(ios_base& (*pf)(ios_base&))`
- `basic_istream& operator>>(bool&)`
- `basic_istream& operator>>(short&)`
- `basic_istream& operator>>(unsigned short&)`
- `basic_istream& operator>>(int&)`
- `basic_istream& operator>>(unsigned int&)`
- `basic_istream& operator>>(long&)`
- `basic_istream& operator>>(unsigned long&)`
- `basic_istream& operator>>(long long&)`
- `basic_istream& operator>>(unsigned long long&)`
- `basic_istream& operator>>(float&)`
- `basic_istream& operator>>(double&)`
- `basic_istream& operator>>(long double&)`
- `basic_istream& operator>>(void*&)`
- `basic_istream& operator>>(basic_streambuf<CharT, Traits>*)`
- `streamsize gcount() const`
- `int_type get()`
- `basic_istream& get(char_type&)`
- `basic_istream& get(char_type*, streamsize)`
- `basic_istream& get(char_type*, streamsize, char_type)`
- `basic_istream& get(basic_streambuf<CharT, Traits>&)`
- `basic_istream& get(basic_streambuf<CharT, Traits>&, char_type)`
- `basic_istream& getline(char_type*, streamsize)`
- `basic_istream& getline(char_type*, streamsize, char_type)`
- `basic_istream& ignore(streamsize = 1, int_type = Traits::eof())`
- `int_type peek()`
- `basic_istream& read(char_type*, streamsize)`
- `streamsize readsome(char_type*, streamsize)`
- `basic_istream& putback(char_type)`
- `basic_istream& unget()`
- `int sync()`
- `pos_type tellg()`
- `basic_istream& seekg(pos_type)`
- `basic_istream& seekg(off_type, ios_base::seekdir)`
- `basic_istream(basic_istream&&)`
- `basic_istream& operator=(basic_istream&&)`
- `void swap(basic_istream&)`
- `basic_istream<CharT, Traits>& operator>>(basic_istream<CharT, Traits>&& is, T&& x)`
- `basic_istream<CharT, Traits>& operator>>(basic_istream<CharT, Traits>&, CharT&)`
- `basic_istream<CharT, Traits>& operator>>(basic_istream<CharT, Traits>&, CharT*)`
- `explicit basic_iostream(basic_streambuf<CharT, Traits>*)`
- `basic_iostream(basic_iostream&&)`
- `basic_iostream& operator=(basic_iostream&&)`
- `void swap(basic_iostream&)`

## `<iterator>`

Templates: 55 · non-templates: 0

### Templates

- `noexcept(noexcept(iter_move(static_cast<T&&>(t))))`
- `noexcept(noexcept(*static_cast<T&&>(t)))`
- `noexcept(noexcept(iter_swap(static_cast<X&&>(x), static_cast<Y&&>(y))))`
- `constexpr void operator()(X&&, Y&&) const`
- `struct __advance_fn { template<class I, class D> constexpr void operator()(I&, D) const { throw 0; } };`
- `struct __distance_fn { template<class I, class S> constexpr auto operator()(I, S) const { throw 0; } };`
- `struct __next_fn { template<class I> constexpr I operator()(I i) const { throw 0; } };`
- `struct __prev_fn { template<class I> constexpr I operator()(I i) const { throw 0; } };`
- `constexpr void advance(InputIt& it, Distance n)`
- `constexpr typename iterator_traits<InputIt>::difference_type distance(InputIt first, InputIt last)`
- `constexpr InputIt next(InputIt it, typename iterator_traits<InputIt>::difference_type n = 1)`
- `constexpr BidirIt prev(BidirIt it, typename iterator_traits<BidirIt>::difference_type n = 1)`
- `constexpr pointer operator->() const`
- `constexpr auto operator<=>(const reverse_iterator<Iter1>& x, const reverse_iterator<Iter2>& y)`
- `constexpr bool operator==(const move_iterator<I1>&, const move_iterator<I2>&)`
- `constexpr auto operator<=>(const move_iterator<I1>&, const move_iterator<I2>&)`
- `constexpr bool operator==(const move_iterator<I>&, const move_sentinel<S>&)`
- `constexpr iter_difference_t<I> operator-(const move_sentinel<S>&, const move_iterator<I>&)`
- `constexpr iter_difference_t<I> operator-(const move_iterator<I>&, const move_sentinel<S>&)`
- `constexpr iter_difference_t<I1> operator-(const move_iterator<I1>&, const move_iterator<I2>&)`
- `constexpr basic_const_iterator(basic_const_iterator<U> u)`
- `constexpr iter_const_reference_t<I> operator*() const`
- `constexpr const auto* operator->() const requires is_lvalue_reference_v<iter_reference_t<I>>`
- `constexpr iter_const_reference_t<I> operator[](difference_type) const requires random_access_iterator<I>`
- `friend constexpr bool operator==(const basic_const_iterator&, const S&)`
- `friend constexpr auto operator<=>(const basic_const_iterator&, const basic_const_iterator&) requires random_access_iterator<I>`
- `friend constexpr difference_type operator-(const basic_const_iterator&, const basic_const_iterator&)`
- `constexpr common_iterator(const common_iterator<I2, S2>& other)`
- `common_iterator& operator=(const common_iterator<I2, S2>&)`
- `constexpr auto operator->() const requires has_arrow_helper<I>`
- `constexpr decltype(auto) operator++(int)`
- `friend constexpr bool operator==(const common_iterator& x, const common_iterator<I2, S2>& y)`
- `requires equality_comparable_with<I, I2>`
- `friend constexpr iter_difference_t<I2> operator-(const common_iterator& x, const common_iterator<I2, S2>& y)`
- `requires input_iterator<I>`
- `noexcept(noexcept(ranges::iter_swap(declval<const I&>(), declval<const I2&>())))`
- `constexpr counted_iterator(const counted_iterator<I2>& other)`
- `constexpr counted_iterator& operator=(const counted_iterator<I2>&)`
- `constexpr auto operator->() const noexcept requires contiguous_iterator<I>`
- `constexpr decltype(auto) operator++(int)`
- `requires input_iterator<I>`
- `noexcept(noexcept(ranges::iter_swap(declval<const I&>(), declval<const I2&>())))`
- `istream_iterator(istream_type& s) : stream_(&s)`
- `istream_iterator& operator++()`
- `istream_iterator operator++(int)`
- `ostream_iterator& operator=(const T&)`
- `istreambuf_iterator(istream_type& s) noexcept`
- `CharT operator*() const`
- `istreambuf_iterator& operator++()`
- `auto operator++(int)`
- `bool equal(const istreambuf_iterator&) const`
- `ostreambuf_iterator(ostream_type& s) noexcept`
- `ostreambuf_iterator& operator=(CharT)`
- `bool failed() const noexcept`
- `template<class C> constexpr auto ssize(const C& c) -> common_type_t<ptrdiff_t, decltype(c.size())>`

## `<latch>`

Templates: 0 · non-templates: 4

### Non-templates

- `void count_down(ptrdiff_t update = 1)`
- `[[nodiscard]] bool try_wait() const noexcept`
- `void wait() const`
- `void arrive_and_wait(ptrdiff_t update = 1)`

## `<linalg>`

Templates: 54 · non-templates: 0

### Templates

- `template<class T, class InOutMdspan> void scale(T alpha, InOutMdspan inout)`
- `template<class ExPo, class T, class InOutMdspan> void scale(ExPo&&, T alpha, InOutMdspan inout)`
- `template<class InMdspan, class OutMdspan> void copy(InMdspan x, OutMdspan y)`
- `template<class ExPo, class InMdspan, class OutMdspan> void copy(ExPo&&, InMdspan x, OutMdspan y)`
- `template<class InMdspan1, class InMdspan2, class OutMdspan> void add(InMdspan1 x, InMdspan2 y, OutMdspan z)`
- `template<class ExPo, class InMdspan1, class InMdspan2, class OutMdspan> void add(ExPo&&, InMdspan1 x, InMdspan2 y, OutMdspan z)`
- `template<class InVec1, class InVec2, class Scalar> Scalar dot(InVec1 x, InVec2 y, Scalar init)`
- `template<class InVec1, class InVec2> auto dot(InVec1 x, InVec2 y)`
- `template<class InVec1, class InVec2, class Scalar> Scalar dotc(InVec1 x, InVec2 y, Scalar init)`
- `template<class InVec1, class InVec2> auto dotc(InVec1 x, InVec2 y)`
- `template<class ExPo, class InVec1, class InVec2, class Scalar> Scalar dot(ExPo&&, InVec1, InVec2, Scalar)`
- `template<class ExPo, class InVec1, class InVec2, class Scalar> Scalar dotc(ExPo&&, InVec1, InVec2, Scalar)`
- `auto vector_sum_of_squares(InVec, Scalar /* scaled_sum_of_squares_result<Scalar> */)`
- `template<class InVec, class Scalar> Scalar vector_two_norm(InVec, Scalar)`
- `template<class InVec> auto vector_two_norm(InVec)`
- `template<class InVec, class Scalar> Scalar vector_abs_sum(InVec, Scalar)`
- `template<class InVec> auto vector_abs_sum(InVec)`
- `template<class InVec> auto vector_idx_abs_max(InVec)`
- `template<class InMat, class Scalar> Scalar matrix_frob_norm(InMat, Scalar)`
- `template<class InMat> auto matrix_frob_norm(InMat)`
- `template<class InMat, class Scalar> Scalar matrix_one_norm(InMat, Scalar)`
- `template<class InMat> auto matrix_one_norm(InMat)`
- `template<class InMat, class Scalar> Scalar matrix_inf_norm(InMat, Scalar)`
- `template<class InMat> auto matrix_inf_norm(InMat)`
- `template<class InMat, class InVec, class OutVec> void matrix_vector_product(InMat A, InVec x, OutVec y)`
- `template<class InMat, class InVec1, class InVec2, class OutVec> void matrix_vector_product(InMat A, InVec1 x, InVec2 y, OutVec z)`
- `template<class ExPo, class InMat, class InVec, class OutVec> void matrix_vector_product(ExPo&&, InMat, InVec, OutVec)`
- `template<class InMat, class Triangle, class InVec, class OutVec> void symmetric_matrix_vector_product(InMat, Triangle, InVec, OutVec)`
- `template<class InMat, class Triangle, class InVec, class OutVec> void hermitian_matrix_vector_product(InMat, Triangle, InVec, OutVec)`
- `void triangular_matrix_vector_product(InMat, Triangle, DiagonalStorage, InVec, OutVec)`
- `void triangular_matrix_vector_solve(InMat, Triangle, DiagonalStorage, InOutVec)`
- `template<class InVec1, class InVec2, class InOutMat> void matrix_rank_1_update(InVec1, InVec2, InOutMat)`
- `template<class InVec1, class InVec2, class InOutMat> void matrix_rank_1_update_c(InVec1, InVec2, InOutMat)`
- `template<class InMat1, class InMat2, class OutMat> void matrix_product(InMat1 A, InMat2 B, OutMat C)`
- `template<class InMat1, class InMat2, class InMat3, class OutMat> void matrix_product(InMat1 A, InMat2 B, InMat3 E, OutMat C)`
- `template<class InMat1, class Triangle, class InMat2, class OutMat> void symmetric_matrix_product(InMat1, Triangle, InMat2, OutMat)`
- `template<class InMat1, class Triangle, class InMat2, class OutMat> void hermitian_matrix_product(InMat1, Triangle, InMat2, OutMat)`
- `void triangular_matrix_product(InMat1, Triangle, DiagonalStorage, InMat2, OutMat)`
- `void triangular_matrix_matrix_left_solve(InMat1, Triangle, DiagonalStorage, InOutMat)`
- `void triangular_matrix_matrix_right_solve(InMat1, Triangle, DiagonalStorage, InOutMat)`
- `template<class InVec, class InOutMat, class Triangle> void symmetric_matrix_rank_1_update(InVec, InOutMat, Triangle)`
- `template<class Scalar, class InVec, class InOutMat, class Triangle> void symmetric_matrix_rank_1_update(Scalar, InVec, InOutMat, Triangle)`
- `template<class InVec, class InOutMat, class Triangle> void hermitian_matrix_rank_1_update(InVec, InOutMat, Triangle)`
- `template<class Scalar, class InVec, class InOutMat, class Triangle> void hermitian_matrix_rank_1_update(Scalar, InVec, InOutMat, Triangle)`
- `template<class Scalar, class InMat, class InOutMat, class Triangle> void symmetric_matrix_rank_k_update(Scalar, InMat, InOutMat, Triangle)`
- `template<class InMat, class InOutMat, class Triangle> void symmetric_matrix_rank_k_update(InMat, InOutMat, Triangle)`
- `template<class Scalar, class InMat, class InOutMat, class Triangle> void hermitian_matrix_rank_k_update(Scalar, InMat, InOutMat, Triangle)`
- `template<class InMat, class InOutMat, class Triangle> void hermitian_matrix_rank_k_update(InMat, InOutMat, Triangle)`
- `template<class InMat1, class InMat2, class InOutMat, class Triangle> void symmetric_matrix_rank_2k_update(InMat1, InMat2, InOutMat, Triangle)`
- `template<class InMat1, class InMat2, class InOutMat, class Triangle> void hermitian_matrix_rank_2k_update(InMat1, InMat2, InOutMat, Triangle)`
- `template<class T, class Mdspan> auto scaled(T alpha, Mdspan m)`
- `template<class Mdspan> auto conjugated(Mdspan m)`
- `template<class Mdspan> auto transposed(Mdspan m)`
- `template<class Mdspan> auto conjugate_transposed(Mdspan m)`

## `<list>`

Templates: 75 · non-templates: 0

### Templates

- `explicit list(const Allocator&)`
- `explicit list(size_type, const Allocator& = Allocator())`
- `list(size_type, const T&, const Allocator& = Allocator())`
- `template<class InputIt> list(InputIt, InputIt, const Allocator& = Allocator())`
- `list(const list&)`
- `list(list&&) noexcept`
- `list(initializer_list<T>, const Allocator& = Allocator())`
- `~list()`
- `list& operator=(const list&)`
- `list& operator=(list&&) noexcept`
- `list& operator=(initializer_list<T>)`
- `template<class InputIt> void assign(InputIt, InputIt)`
- `void assign(size_type, const T&)`
- `void assign(initializer_list<T>)`
- `allocator_type get_allocator() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `reverse_iterator rbegin() noexcept`
- `const_reverse_iterator rbegin() const noexcept`
- `reverse_iterator rend() noexcept`
- `const_reverse_iterator rend() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `const_reverse_iterator crbegin() const noexcept`
- `const_reverse_iterator crend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `void resize(size_type)`
- `void resize(size_type, const T&)`
- `reference front()`
- `const_reference front() const`
- `reference back()`
- `const_reference back() const`
- `template<class... Args> reference emplace_front(Args&&...)`
- `template<class... Args> reference emplace_back(Args&&...)`
- `void push_front(const T&)`
- `void push_front(T&&)`
- `void pop_front()`
- `void push_back(const T&)`
- `void push_back(T&&)`
- `void pop_back()`
- `template<class... Args> iterator emplace(const_iterator, Args&&...)`
- `iterator insert(const_iterator, const T&)`
- `iterator insert(const_iterator, T&&)`
- `iterator insert(const_iterator, size_type, const T&)`
- `template<class InputIt> iterator insert(const_iterator, InputIt, InputIt)`
- `iterator insert(const_iterator, initializer_list<T>)`
- `iterator erase(const_iterator)`
- `iterator erase(const_iterator, const_iterator)`
- `void swap(list&) noexcept`
- `void clear() noexcept`
- `void splice(const_iterator, list&)`
- `void splice(const_iterator, list&&)`
- `void splice(const_iterator, list&, const_iterator)`
- `void splice(const_iterator, list&&, const_iterator)`
- `void splice(const_iterator, list&, const_iterator, const_iterator)`
- `void splice(const_iterator, list&&, const_iterator, const_iterator)`
- `size_type remove(const T&)`
- `template<class Predicate> size_type remove_if(Predicate)`
- `size_type unique()`
- `template<class BinaryPredicate> size_type unique(BinaryPredicate)`
- `void merge(list&)`
- `void merge(list&&)`
- `template<class Compare> void merge(list&, Compare)`
- `template<class Compare> void merge(list&&, Compare)`
- `void sort()`
- `template<class Compare> void sort(Compare)`
- `void reverse() noexcept`
- `bool operator==(const list<T, Allocator>&, const list<T, Allocator>&)`
- `auto operator<=>(const list<T, Allocator>&, const list<T, Allocator>&)`
- `typename list<T, Allocator>::size_type erase(list<T, Allocator>&, const U&)`
- `typename list<T, Allocator>::size_type erase_if(list<T, Allocator>&, Predicate)`

## `<locale>`

Templates: 139 · non-templates: 5

### Templates

- `template<class Facet> locale(const locale&, Facet*)`
- `locale(const locale&, const locale&, category)`
- `template<class Facet> locale combine(const locale&) const`
- `string name() const`
- `bool operator==(const locale&) const`
- `bool operator()(const basic_string<CharT, Traits, Allocator>&, const basic_string<CharT, Traits, Allocator>&) const`
- `static locale global(const locale&)`
- `template<class Facet> bool has_facet(const locale&) noexcept`
- `template<class Facet> const Facet& use_facet(const locale&)`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, bool& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, long& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, long long& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, unsigned short& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, unsigned int& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, unsigned long& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, unsigned long long& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, float& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, double& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, long double& v) const`
- `iter_type get(iter_type b, iter_type e, ios_base&, ios_base::iostate& err, void*& v) const`
- `virtual iter_type do_get(iter_type, iter_type, ios_base&, ios_base::iostate&, bool&) const`
- `virtual iter_type do_get(iter_type, iter_type, ios_base&, ios_base::iostate&, long&) const`
- `virtual iter_type do_get(iter_type, iter_type, ios_base&, ios_base::iostate&, double&) const`
- `virtual iter_type do_get(iter_type, iter_type, ios_base&, ios_base::iostate&, void*&) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, bool v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, long v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, long long v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, unsigned long v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, unsigned long long v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, double v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, long double v) const`
- `iter_type put(iter_type s, ios_base&, char_type fill, const void* v) const`
- `virtual iter_type do_put(iter_type, ios_base&, char_type, bool) const`
- `virtual iter_type do_put(iter_type, ios_base&, char_type, long) const`
- `virtual iter_type do_put(iter_type, ios_base&, char_type, double) const`
- `virtual iter_type do_put(iter_type, ios_base&, char_type, const void*) const`
- `virtual char_type do_decimal_point() const`
- `virtual char_type do_thousands_sep() const`
- `virtual string do_grouping() const`
- `virtual string_type do_truename() const`
- `virtual string_type do_falsename() const`
- `int compare(const char_type* lo1, const char_type* hi1, const char_type* lo2, const char_type* hi2) const`
- `string_type transform(const char_type* lo, const char_type* hi) const`
- `long hash(const char_type* lo, const char_type* hi) const`
- `virtual int do_compare(const char_type*, const char_type*, const char_type*, const char_type*) const`
- `virtual string_type do_transform(const char_type*, const char_type*) const`
- `virtual long do_hash(const char_type*, const char_type*) const`
- `iter_type get_time(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `iter_type get_date(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `iter_type get_weekday(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `iter_type get_monthname(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `iter_type get_year(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `iter_type get(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*, char fmt, char modifier = 0) const`
- `iter_type get(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*, const char_type* fmt, const char_type* end) const`
- `virtual dateorder do_date_order() const`
- `virtual iter_type do_get_time(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `virtual iter_type do_get_date(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `virtual iter_type do_get_weekday(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `virtual iter_type do_get_monthname(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `virtual iter_type do_get_year(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*) const`
- `virtual iter_type do_get(iter_type, iter_type, ios_base&, ios_base::iostate&, struct tm*, char, char) const`
- `iter_type put(iter_type, ios_base&, char_type fill, const struct tm*, const char_type* pat, const char_type* pat_end) const`
- `iter_type put(iter_type, ios_base&, char_type fill, const struct tm*, char fmt, char modifier = 0) const`
- `virtual iter_type do_put(iter_type, ios_base&, char_type, const struct tm*, char, char) const`
- `iter_type get(iter_type, iter_type, bool intl, ios_base&, ios_base::iostate&, long double&) const`
- `iter_type get(iter_type, iter_type, bool intl, ios_base&, ios_base::iostate&, string_type&) const`
- `virtual iter_type do_get(iter_type, iter_type, bool, ios_base&, ios_base::iostate&, long double&) const`
- `virtual iter_type do_get(iter_type, iter_type, bool, ios_base&, ios_base::iostate&, string_type&) const`
- `iter_type put(iter_type, bool intl, ios_base&, char_type fill, long double units) const`
- `iter_type put(iter_type, bool intl, ios_base&, char_type fill, const string_type& digits) const`
- `virtual iter_type do_put(iter_type, bool, ios_base&, char_type, long double) const`
- `virtual iter_type do_put(iter_type, bool, ios_base&, char_type, const string_type&) const`
- `virtual char_type do_decimal_point() const`
- `virtual char_type do_thousands_sep() const`
- `virtual string do_grouping() const`
- `virtual string_type do_curr_symbol() const`
- `virtual string_type do_positive_sign() const`
- `virtual string_type do_negative_sign() const`
- `virtual int do_frac_digits() const`
- `virtual pattern do_pos_format() const`
- `virtual pattern do_neg_format() const`
- `virtual catalog do_open(const string&, const locale&) const`
- `virtual string_type do_get(catalog, int, int, const string_type&) const`
- `virtual void do_close(catalog) const`
- `template<class CharT> bool isspace(CharT, const locale&)`
- `template<class CharT> bool isalpha(CharT, const locale&)`
- `template<class CharT> bool isdigit(CharT, const locale&)`
- `template<class CharT> bool isxdigit(CharT, const locale&)`
- `template<class CharT> bool isupper(CharT, const locale&)`
- `template<class CharT> bool islower(CharT, const locale&)`
- `template<class CharT> bool isalnum(CharT, const locale&)`
- `template<class CharT> bool iscntrl(CharT, const locale&)`
- `template<class CharT> bool ispunct(CharT, const locale&)`
- `template<class CharT> bool isgraph(CharT, const locale&)`
- `template<class CharT> bool isprint(CharT, const locale&)`
- `template<class CharT> bool isblank(CharT, const locale&)`
- `template<class CharT> CharT tolower(CharT, const locale&)`
- `template<class CharT> CharT toupper(CharT, const locale&)`
- `explicit wbuffer_convert(streambuf* bytebuf, Codecvt* pcvt = new Codecvt, state_type state = state_type())`
- `streambuf* rdbuf() const`
- `streambuf* rdbuf(streambuf*)`
- `state_type state() const`
- `explicit wstring_convert(Codecvt*)`
- `wide_string from_bytes(char)`
- `wide_string from_bytes(const char*)`
- `wide_string from_bytes(const byte_string&)`
- `byte_string to_bytes(Elem)`
- `byte_string to_bytes(const Elem*)`
- `byte_string to_bytes(const wide_string&)`
- `virtual bool do_is(mask, CharT) const`
- `virtual const CharT* do_is(const CharT*, const CharT*, mask*) const`
- `virtual const CharT* do_scan_is(mask, const CharT*, const CharT*) const`
- `virtual const CharT* do_scan_not(mask, const CharT*, const CharT*) const`
- `virtual CharT do_toupper(CharT) const`
- `virtual const CharT* do_toupper(CharT*, const CharT*) const`
- `virtual CharT do_tolower(CharT) const`
- `virtual const CharT* do_tolower(CharT*, const CharT*) const`
- `virtual CharT do_widen(char) const`
- `virtual const char* do_widen(const char*, const char*, CharT*) const`
- `virtual char do_narrow(CharT, char) const`
- `virtual const CharT* do_narrow(const CharT*, const CharT*, char, char*) const`
- `const char* is(const char* lo, const char* hi, mask* vec) const`
- `const char* scan_is(mask m, const char* lo, const char* hi) const`
- `const char* scan_not(mask m, const char* lo, const char* hi) const`
- `const mask* table() const noexcept`
- `static const mask* classic_table() noexcept`
- `virtual char do_toupper(char) const`
- `virtual const char* do_toupper(char*, const char*) const`
- `virtual char do_tolower(char) const`
- `virtual const char* do_tolower(char*, const char*) const`
- `virtual const char* do_widen(const char*, const char*, char*) const`
- `virtual const char* do_narrow(const char*, const char*, char, char*) const`
- `result out(state_type& s, const intern_type* from, const intern_type* from_end, const intern_type*& from_next, extern_type* to, extern_type* to_end, extern_type*& to_next) const`
- `result in(state_type& s, const extern_type* from, const extern_type* from_end, const extern_type*& from_next, intern_type* to, intern_type* to_end, intern_type*& to_next) const`
- `result unshift(state_type&, extern_type*, extern_type*, extern_type*&) const`
- `int length(state_type&, const extern_type*, const extern_type*, size_t) const`
- `int encoding() const noexcept`
- `bool always_noconv() const noexcept`
- `int max_length() const noexcept`

### Non-templates

- `explicit locale(const char*)`
- `explicit locale(const string&)`
- `locale(const locale&, const char*, category)`
- `locale(const locale&, const string&, category)`
- `static const locale& classic()`

## `<map>`

Templates: 108 · non-templates: 5

### Templates

- `explicit map(const Compare&, const Allocator& = Allocator())`
- `template<class InputIt> map(InputIt, InputIt, const Compare& = Compare(), const Allocator& = Allocator())`
- `map(const map&)`
- `map(map&&) noexcept`
- `explicit map(const Allocator&)`
- `map(initializer_list<value_type>, const Compare& = Compare(), const Allocator& = Allocator())`
- `~map()`
- `map& operator=(const map&)`
- `map& operator=(map&&) noexcept`
- `map& operator=(initializer_list<value_type>)`
- `allocator_type get_allocator() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `reverse_iterator rbegin() noexcept`
- `const_reverse_iterator rbegin() const noexcept`
- `reverse_iterator rend() noexcept`
- `const_reverse_iterator rend() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `const_reverse_iterator crbegin() const noexcept`
- `const_reverse_iterator crend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `mapped_type& operator[](const key_type&)`
- `mapped_type& operator[](key_type&&)`
- `mapped_type& at(const key_type&)`
- `const mapped_type& at(const key_type&) const`
- `template<class... Args> pair<iterator, bool> emplace(Args&&...)`
- `template<class... Args> iterator emplace_hint(const_iterator, Args&&...)`
- `pair<iterator, bool> insert(const value_type&)`
- `pair<iterator, bool> insert(value_type&&)`
- `template<class P> pair<iterator, bool> insert(P&&)`
- `iterator insert(const_iterator, const value_type&)`
- `iterator insert(const_iterator, value_type&&)`
- `template<class P> iterator insert(const_iterator, P&&)`
- `template<class InputIt> void insert(InputIt, InputIt)`
- `void insert(initializer_list<value_type>)`
- `template<class... Args> pair<iterator, bool> try_emplace(const key_type&, Args&&...)`
- `template<class... Args> pair<iterator, bool> try_emplace(key_type&&, Args&&...)`
- `template<class M> pair<iterator, bool> insert_or_assign(const key_type&, M&&)`
- `template<class M> pair<iterator, bool> insert_or_assign(key_type&&, M&&)`
- `iterator erase(iterator)`
- `iterator erase(const_iterator)`
- `size_type erase(const key_type&)`
- `iterator erase(const_iterator, const_iterator)`
- `void swap(map&) noexcept`
- `void clear() noexcept`
- `node_type extract(const_iterator position)`
- `node_type extract(const key_type& k)`
- `insert_return_type insert(node_type&& nh)`
- `iterator insert(const_iterator hint, node_type&& nh)`
- `template<class Compare2> void merge(map<Key, T, Compare2, Allocator>&)`
- `template<class Compare2> void merge(map<Key, T, Compare2, Allocator>&&)`
- `template<class Compare2> void merge(multimap<Key, T, Compare2, Allocator>&)`
- `template<class Compare2> void merge(multimap<Key, T, Compare2, Allocator>&&)`
- `key_compare key_comp() const`
- `value_compare value_comp() const`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `template<class K> iterator find(const K&)`
- `template<class K> const_iterator find(const K&) const`
- `size_type count(const key_type&) const`
- `template<class K> size_type count(const K&) const`
- `bool contains(const key_type&) const`
- `template<class K> bool contains(const K&) const`
- `iterator lower_bound(const key_type&)`
- `const_iterator lower_bound(const key_type&) const`
- `template<class K> iterator lower_bound(const K&)`
- `template<class K> const_iterator lower_bound(const K&) const`
- `iterator upper_bound(const key_type&)`
- `const_iterator upper_bound(const key_type&) const`
- `template<class K> iterator upper_bound(const K&)`
- `template<class K> const_iterator upper_bound(const K&) const`
- `pair<iterator, iterator> equal_range(const key_type&)`
- `pair<const_iterator, const_iterator> equal_range(const key_type&) const`
- `template<class K> pair<iterator, iterator> equal_range(const K&)`
- `template<class K> pair<const_iterator, const_iterator> equal_range(const K&) const`
- `bool operator==(const map<Key, T, Compare, Allocator>&, const map<Key, T, Compare, Allocator>&)`
- `auto operator<=>(const map<Key, T, Compare, Allocator>&, const map<Key, T, Compare, Allocator>&)`
- `typename map<Key, T, Compare, Allocator>::size_type erase_if(map<Key, T, Compare, Allocator>&, Predicate)`
- `explicit multimap(const Compare&, const Allocator& = Allocator())`
- `template<class InputIt> multimap(InputIt, InputIt, const Compare& = Compare(), const Allocator& = Allocator())`
- `multimap(const multimap&)`
- `multimap(multimap&&) noexcept`
- `multimap(initializer_list<value_type>, const Compare& = Compare(), const Allocator& = Allocator())`
- `~multimap()`
- `multimap& operator=(const multimap&)`
- `multimap& operator=(multimap&&) noexcept`
- `iterator begin() noexcept`
- `iterator end() noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `template<class... Args> iterator emplace(Args&&...)`
- `iterator insert(const value_type&)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(multimap&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `bool operator==(const multimap<Key, T, Compare, Allocator>&, const multimap<Key, T, Compare, Allocator>&)`
- `auto operator<=>(const multimap<Key, T, Compare, Allocator>&, const multimap<Key, T, Compare, Allocator>&)`
- `typename multimap<Key, T, Compare, Allocator>::size_type erase_if(multimap<Key, T, Compare, Allocator>&, Predicate)`

### Non-templates

- `allocator_type get_allocator() const`
- `key_type& key() const`
- `mapped_type& mapped() const`
- `void swap(node_type&) noexcept`
- `bool operator()(const value_type&, const value_type&) const`

## `<mdspan>`

Templates: 67 · non-templates: 0

### Templates

- `static constexpr size_t static_extent(rank_type) noexcept`
- `constexpr index_type extent(rank_type) const noexcept`
- `constexpr extents(const extents<OtherIndexType, OtherExtents...>&) noexcept`
- `constexpr explicit extents(OtherIndexTypes...) noexcept`
- `constexpr explicit extents(span<OtherIndexType, N>) noexcept`
- `constexpr explicit extents(const array<OtherIndexType, N>&) noexcept`
- `constexpr mapping(const extents_type&) noexcept`
- `constexpr const extents_type& extents() const noexcept`
- `constexpr index_type required_span_size() const noexcept`
- `template<class... Indices> constexpr index_type operator()(Indices...) const noexcept`
- `constexpr index_type stride(rank_type) const noexcept`
- `constexpr auto submdspan_mapping(SliceSpecifiers...) const`
- `constexpr mapping(const extents_type&) noexcept`
- `constexpr const extents_type& extents() const noexcept`
- `constexpr index_type required_span_size() const noexcept`
- `template<class... Indices> constexpr index_type operator()(Indices...) const noexcept`
- `constexpr index_type stride(rank_type) const noexcept`
- `constexpr auto submdspan_mapping(SliceSpecifiers...) const`
- `constexpr mapping(const extents_type&, const array<OtherIndexType, Extents::rank()>&) noexcept`
- `constexpr mapping(const extents_type&, const span<OtherIndexType, Extents::rank()>&) noexcept`
- `constexpr const extents_type& extents() const noexcept`
- `constexpr auto strides() const noexcept`
- `constexpr index_type required_span_size() const noexcept`
- `template<class... Indices> constexpr index_type operator()(Indices...) const noexcept`
- `constexpr bool is_exhaustive() const noexcept`
- `constexpr index_type stride(rank_type) const noexcept`
- `constexpr auto submdspan_mapping(SliceSpecifiers...) const`
- `template<class... OtherIndexTypes> constexpr explicit mdspan(data_handle_type, OtherIndexTypes...)`
- `constexpr mdspan(data_handle_type, const extents_type&)`
- `constexpr mdspan(data_handle_type, const mapping_type&)`
- `constexpr mdspan(data_handle_type, const mapping_type&, const accessor_type&)`
- `template<class OtherIndexType, size_t N> constexpr explicit mdspan(data_handle_type, span<OtherIndexType, N>)`
- `template<class OtherIndexType, size_t N> constexpr explicit mdspan(data_handle_type, const array<OtherIndexType, N>&)`
- `constexpr mdspan(const mdspan<OtherElementType, OtherExtents, OtherLayoutPolicy, OtherAccessor>&)`
- `template<class... OtherIndexTypes> constexpr reference operator[](OtherIndexTypes...) const`
- `template<class... OtherIndexTypes> constexpr reference at(OtherIndexTypes...) const`
- `constexpr size_type size() const noexcept`
- `[[nodiscard]] constexpr bool empty() const noexcept`
- `constexpr const extents_type& extents() const noexcept`
- `constexpr const data_handle_type& data_handle() const noexcept`
- `constexpr const mapping_type& mapping() const noexcept`
- `constexpr const accessor_type& accessor() const noexcept`
- `constexpr index_type extent(rank_type r) const noexcept`
- `constexpr auto submdspan(const mdspan<ElementType, Extents, LayoutPolicy, AccessorPolicy>& src, SliceSpecifiers... slices)`
- `constexpr auto submdspan_extents(const extents<IndexType, Extents...>& src, SliceSpecifiers... slices)`
- `constexpr mapping(const Extents&) noexcept`
- `constexpr mapping(const Extents&, size_t padding_value)`
- `template<class OtherExtents> constexpr mapping(const layout_left_padded<PaddingValue>::template mapping<OtherExtents>&)`
- `template<class OtherExtents> constexpr mapping(const mapping<OtherExtents>&)`
- `constexpr const extents_type& extents() const noexcept`
- `constexpr index_type required_span_size() const noexcept`
- `template<class... Indices> constexpr index_type operator()(Indices...) const noexcept`
- `static constexpr bool is_always_exhaustive() noexcept`
- `constexpr bool is_exhaustive() const noexcept`
- `constexpr index_type stride(rank_type) const noexcept`
- `constexpr auto submdspan_mapping(SliceSpecifiers...) const`
- `constexpr mapping(const Extents&) noexcept`
- `constexpr mapping(const Extents&, size_t padding_value)`
- `template<class OtherExtents> constexpr mapping(const layout_right_padded<PaddingValue>::template mapping<OtherExtents>&)`
- `template<class OtherExtents> constexpr mapping(const mapping<OtherExtents>&)`
- `constexpr const extents_type& extents() const noexcept`
- `constexpr index_type required_span_size() const noexcept`
- `template<class... Indices> constexpr index_type operator()(Indices...) const noexcept`
- `static constexpr bool is_always_exhaustive() noexcept`
- `constexpr bool is_exhaustive() const noexcept`
- `constexpr index_type stride(rank_type) const noexcept`
- `constexpr auto submdspan_mapping(SliceSpecifiers...) const`

## `<memory>`

Templates: 186 · non-templates: 0

### Templates

- `static pointer pointer_to(element_type& r)`
- `constexpr auto to_address(const Ptr& p) noexcept`
- `[[nodiscard]] constexpr T* allocate(size_t n)`
- `[[nodiscard]] constexpr allocation_result<T*> allocate_at_least(size_t n)`
- `constexpr void deallocate(T* p, size_t n)`
- `[[nodiscard]] static constexpr pointer allocate(Alloc& a, size_type n)`
- `[[nodiscard]] static constexpr pointer allocate(Alloc& a, size_type n, const_void_pointer hint)`
- `[[nodiscard]] static constexpr allocation_result<pointer, size_type> allocate_at_least(Alloc& a, size_type n)`
- `static constexpr void deallocate(Alloc& a, pointer p, size_type n)`
- `template<class T, class... Args> static constexpr void construct(Alloc& a, T* p, Args&&... args)`
- `template<class T> static constexpr void destroy(Alloc& a, T* p)`
- `static constexpr size_type max_size(const Alloc& a) noexcept`
- `static constexpr Alloc select_on_container_copy_construction(const Alloc& rhs)`
- `constexpr auto uses_allocator_construction_args(const Alloc& alloc, Args&&... args) noexcept`
- `constexpr T make_obj_using_allocator(const Alloc& alloc, Args&&... args)`
- `constexpr T* uninitialized_construct_using_allocator(T* p, const Alloc& alloc, Args&&... args)`
- `template<class T, class... Args> constexpr T* construct_at(T* p, Args&&... args)`
- `template<class InputIt> constexpr void destroy(InputIt first, InputIt last)`
- `template<class InputIt, class Size> constexpr InputIt destroy_n(InputIt first, Size n)`
- `ForwardIt uninitialized_copy(InputIt first, InputIt last, ForwardIt d_first)`
- `ForwardIt uninitialized_copy_n(InputIt first, Size count, ForwardIt d_first)`
- `ForwardIt uninitialized_move(InputIt first, InputIt last, ForwardIt d_first)`
- `pair<InputIt, ForwardIt> uninitialized_move_n(InputIt first, Size count, ForwardIt d_first)`
- `template<class ForwardIt> void uninitialized_default_construct(ForwardIt first, ForwardIt last)`
- `template<class ForwardIt, class Size> ForwardIt uninitialized_default_construct_n(ForwardIt first, Size n)`
- `template<class ForwardIt> void uninitialized_value_construct(ForwardIt first, ForwardIt last)`
- `template<class ForwardIt, class Size> ForwardIt uninitialized_value_construct_n(ForwardIt first, Size n)`
- `template<class ForwardIt, class T> void uninitialized_fill(ForwardIt first, ForwardIt last, const T& x)`
- `template<class ForwardIt, class Size, class T> ForwardIt uninitialized_fill_n(ForwardIt first, Size n, const T& x)`
- `unique_ptr(unique_ptr<U, E>&& u) noexcept`
- `unique_ptr& operator=(unique_ptr<U, E>&& u) noexcept`
- `unique_ptr& operator=(unique_ptr&&) noexcept`
- `unique_ptr<T> make_unique(size_t n)`
- `unique_ptr<T> make_unique_for_overwrite()`
- `unique_ptr<T> make_unique_for_overwrite(size_t n)`
- `auto operator<=>(const unique_ptr<T1, D1>& x, const unique_ptr<T2, D2>& y)`
- `template<class Y> explicit shared_ptr(Y* p) : ptr_(p)`
- `template<class Y, class D> shared_ptr(Y* p, D d)`
- `template<class Y, class D, class A> shared_ptr(Y* p, D d, A a)`
- `template<class D> shared_ptr(nullptr_t p, D d)`
- `template<class D, class A> shared_ptr(nullptr_t p, D d, A a)`
- `template<class Y> shared_ptr(const shared_ptr<Y>& r, element_type* p) noexcept`
- `template<class Y> shared_ptr(shared_ptr<Y>&& r, element_type* p) noexcept`
- `shared_ptr(const shared_ptr& r) noexcept`
- `template<class Y> shared_ptr(const shared_ptr<Y>& r) noexcept`
- `shared_ptr(shared_ptr&& r) noexcept`
- `template<class Y> shared_ptr(shared_ptr<Y>&& r) noexcept`
- `template<class Y> explicit shared_ptr(const weak_ptr<Y>& r)`
- `template<class Y, class D> shared_ptr(unique_ptr<Y, D>&& r)`
- `~shared_ptr()`
- `shared_ptr& operator=(const shared_ptr& r) noexcept`
- `template<class Y> shared_ptr& operator=(const shared_ptr<Y>& r) noexcept`
- `shared_ptr& operator=(shared_ptr&& r) noexcept`
- `template<class Y> shared_ptr& operator=(shared_ptr<Y>&& r) noexcept`
- `template<class Y, class D> shared_ptr& operator=(unique_ptr<Y, D>&& r)`
- `void reset() noexcept`
- `template<class Y> void reset(Y* p)`
- `template<class Y, class D> void reset(Y* p, D d)`
- `template<class Y, class D, class A> void reset(Y* p, D d, A a)`
- `void swap(shared_ptr& r) noexcept`
- `long use_count() const noexcept`
- `template<class U> bool owner_before(const shared_ptr<U>& other) const noexcept`
- `template<class U> bool owner_before(const weak_ptr<U>& other) const noexcept`
- `size_t owner_hash() const noexcept`
- `template<class U> bool owner_equal(const shared_ptr<U>& other) const noexcept`
- `template<class U> bool owner_equal(const weak_ptr<U>& other) const noexcept`
- `template<class T, class... Args> shared_ptr<T> make_shared(Args&&... args)`
- `template<class T> shared_ptr<T> make_shared(size_t n)`
- `template<class T> shared_ptr<T> make_shared()`
- `template<class T> shared_ptr<T> make_shared_for_overwrite()`
- `template<class T, class A, class... Args> shared_ptr<T> allocate_shared(const A& a, Args&&... args)`
- `template<class T, class A> shared_ptr<T> allocate_shared(const A& a, size_t n)`
- `template<class T, class A> shared_ptr<T> allocate_shared_for_overwrite(const A& a)`
- `template<class T, class U> shared_ptr<T> static_pointer_cast(const shared_ptr<U>& r) noexcept`
- `template<class T, class U> shared_ptr<T> dynamic_pointer_cast(const shared_ptr<U>& r) noexcept`
- `template<class T, class U> shared_ptr<T> const_pointer_cast(const shared_ptr<U>& r) noexcept`
- `template<class T, class U> shared_ptr<T> reinterpret_pointer_cast(const shared_ptr<U>& r) noexcept`
- `template<class T, class U> shared_ptr<T> static_pointer_cast(shared_ptr<U>&& r) noexcept`
- `template<class T, class U> shared_ptr<T> dynamic_pointer_cast(shared_ptr<U>&& r) noexcept`
- `template<class T, class U> shared_ptr<T> const_pointer_cast(shared_ptr<U>&& r) noexcept`
- `template<class T, class U> shared_ptr<T> reinterpret_pointer_cast(shared_ptr<U>&& r) noexcept`
- `template<class D, class T> D* get_deleter(const shared_ptr<T>& p) noexcept`
- `bool operator==(const shared_ptr<T>&, const shared_ptr<U>&) noexcept`
- `auto operator<=>(const shared_ptr<T>&, const shared_ptr<U>&) noexcept`
- `bool operator==(const shared_ptr<T>&, nullptr_t) noexcept`
- `auto operator<=>(const shared_ptr<T>&, nullptr_t) noexcept`
- `template<class T> [[deprecated]] bool atomic_is_lock_free(const shared_ptr<T>* p)`
- `template<class T> [[deprecated]] shared_ptr<T> atomic_load(const shared_ptr<T>* p)`
- `template<class T> [[deprecated]] shared_ptr<T> atomic_load_explicit(const shared_ptr<T>* p, int order)`
- `template<class T> [[deprecated]] void atomic_store(shared_ptr<T>* p, shared_ptr<T> r)`
- `template<class T> [[deprecated]] void atomic_store_explicit(shared_ptr<T>* p, shared_ptr<T> r, int order)`
- `template<class T> [[deprecated]] shared_ptr<T> atomic_exchange(shared_ptr<T>* p, shared_ptr<T> r)`
- `template<class T> [[deprecated]] shared_ptr<T> atomic_exchange_explicit(shared_ptr<T>* p, shared_ptr<T> r, int order)`
- `template<class T> [[deprecated]] bool atomic_compare_exchange_weak(shared_ptr<T>* p, shared_ptr<T>* expected, shared_ptr<T> desired)`
- `template<class T> [[deprecated]] bool atomic_compare_exchange_strong(shared_ptr<T>* p, shared_ptr<T>* expected, shared_ptr<T> desired)`
- `template<class T> [[deprecated]] bool atomic_compare_exchange_weak_explicit(shared_ptr<T>* p, shared_ptr<T>* expected, shared_ptr<T> desired, int success, int failure)`
- `template<class T> [[deprecated]] bool atomic_compare_exchange_strong_explicit(shared_ptr<T>* p, shared_ptr<T>* expected, shared_ptr<T> desired, int success, int failure)`
- `template<class Y> weak_ptr(const shared_ptr<Y>& r) noexcept`
- `weak_ptr(const weak_ptr& r) noexcept`
- `template<class Y> weak_ptr(const weak_ptr<Y>& r) noexcept`
- `weak_ptr(weak_ptr&& r) noexcept`
- `template<class Y> weak_ptr(weak_ptr<Y>&& r) noexcept`
- `~weak_ptr()`
- `weak_ptr& operator=(const weak_ptr&) noexcept`
- `template<class Y> weak_ptr& operator=(const weak_ptr<Y>&) noexcept`
- `template<class Y> weak_ptr& operator=(const shared_ptr<Y>&) noexcept`
- `template<class Y> weak_ptr& operator=(shared_ptr<Y>&&) noexcept`
- `weak_ptr& operator=(weak_ptr&&) noexcept`
- `template<class Y> weak_ptr& operator=(weak_ptr<Y>&&) noexcept`
- `void reset() noexcept`
- `void swap(weak_ptr&) noexcept`
- `long use_count() const noexcept`
- `bool expired() const noexcept`
- `shared_ptr<T> lock() const noexcept`
- `template<class U> bool owner_before(const weak_ptr<U>& other) const noexcept`
- `template<class U> bool owner_before(const shared_ptr<U>& other) const noexcept`
- `size_t owner_hash() const noexcept`
- `template<class U> bool owner_equal(const weak_ptr<U>& other) const noexcept`
- `template<class U> bool owner_equal(const shared_ptr<U>& other) const noexcept`
- `shared_ptr<T> shared_from_this()`
- `shared_ptr<const T> shared_from_this() const`
- `weak_ptr<T> weak_from_this() noexcept`
- `weak_ptr<const T> weak_from_this() const noexcept`
- `template<class T, class D> struct hash<unique_ptr<T, D>> { size_t operator()(const unique_ptr<T, D>& p) const noexcept { throw 0; } };`
- `template<class T> struct hash<shared_ptr<T>> { size_t operator()(const shared_ptr<T>& p) const noexcept { throw 0; } };`
- `constexpr void* align(size_t alignment, size_t size, void*& ptr, size_t& space)`
- `template<class T> T* start_lifetime_as(void* p) noexcept`
- `template<class T> const T* start_lifetime_as(const void* p) noexcept`
- `template<class T> volatile T* start_lifetime_as(volatile void* p) noexcept`
- `template<class T> const volatile T* start_lifetime_as(const volatile void* p) noexcept`
- `template<class T> T* start_lifetime_as_array(void* p, size_t n) noexcept`
- `template<class T> const T* start_lifetime_as_array(const void* p, size_t n) noexcept`
- `template<class T> volatile T* start_lifetime_as_array(volatile void* p, size_t n) noexcept`
- `template<class T> const volatile T* start_lifetime_as_array(const volatile void* p, size_t n) noexcept`
- `~out_ptr_t()`
- `~inout_ptr_t()`
- `auto out_ptr(Smart& s, Args&&... args)`
- `auto inout_ptr(Smart& s, Args&&... args)`
- `constexpr indirect()`
- `constexpr explicit indirect(allocator_arg_t, const Allocator&)`
- `constexpr indirect(const indirect&)`
- `constexpr indirect(indirect&&) noexcept`
- `constexpr indirect(allocator_arg_t, const Allocator&, const indirect&)`
- `constexpr indirect(allocator_arg_t, const Allocator&, indirect&&) noexcept`
- `template<class U = T> constexpr explicit indirect(U&&)`
- `template<class... Us> constexpr explicit indirect(in_place_t, Us&&...)`
- `template<class I, class... Us> constexpr explicit indirect(in_place_t, initializer_list<I>, Us&&...)`
- `template<class U = T> constexpr indirect(allocator_arg_t, const Allocator&, U&&)`
- `template<class... Us> constexpr indirect(allocator_arg_t, const Allocator&, in_place_t, Us&&...)`
- `constexpr ~indirect()`
- `constexpr indirect& operator=(const indirect&)`
- `constexpr indirect& operator=(indirect&&) noexcept`
- `template<class U = T> constexpr indirect& operator=(U&&)`
- `constexpr const T& operator*() const & noexcept`
- `constexpr T& operator*() & noexcept`
- `constexpr T&& operator*() && noexcept`
- `constexpr const T&& operator*() const && noexcept`
- `constexpr const_pointer operator->() const noexcept`
- `constexpr pointer operator->() noexcept`
- `constexpr bool valueless_after_move() const noexcept`
- `constexpr void swap(indirect&) noexcept`
- `friend constexpr bool operator==(const indirect&, const indirect&)`
- `template<class U> friend constexpr bool operator==(const indirect&, const U&)`
- `friend constexpr auto operator<=>(const indirect&, const indirect&)`
- `template<class U> friend constexpr auto operator<=>(const indirect&, const U&)`
- `struct hash<indirect<T, Alloc>> { size_t operator()(const indirect<T, Alloc>&) const { throw 0; } };`
- `constexpr polymorphic()`
- `constexpr explicit polymorphic(allocator_arg_t, const Allocator&)`
- `constexpr polymorphic(const polymorphic&)`
- `constexpr polymorphic(polymorphic&&) noexcept`
- `constexpr polymorphic(allocator_arg_t, const Allocator&, const polymorphic&)`
- `constexpr polymorphic(allocator_arg_t, const Allocator&, polymorphic&&) noexcept`
- `template<class U> constexpr explicit polymorphic(U&&)`
- `template<class U, class... Us> constexpr explicit polymorphic(in_place_type_t<U>, Us&&...)`
- `template<class U, class I, class... Us> constexpr explicit polymorphic(in_place_type_t<U>, initializer_list<I>, Us&&...)`
- `template<class U> constexpr polymorphic(allocator_arg_t, const Allocator&, U&&)`
- `template<class U, class... Us> constexpr polymorphic(allocator_arg_t, const Allocator&, in_place_type_t<U>, Us&&...)`
- `constexpr ~polymorphic()`
- `constexpr polymorphic& operator=(const polymorphic&)`
- `constexpr polymorphic& operator=(polymorphic&&) noexcept`
- `constexpr const T& operator*() const noexcept`
- `constexpr T& operator*() noexcept`
- `constexpr const_pointer operator->() const noexcept`
- `constexpr pointer operator->() noexcept`
- `constexpr bool valueless_after_move() const noexcept`
- `constexpr void swap(polymorphic&) noexcept`

## `<memory_resource>`

Templates: 11 · non-templates: 26

### Templates

- `[[nodiscard]] T* allocate(size_t n)`
- `[[nodiscard]] allocation_result<T*> allocate_at_least(size_t n)`
- `void deallocate(T* p, size_t n)`
- `[[nodiscard]] void* allocate_bytes(size_t nbytes, size_t alignment = alignof(max_align_t))`
- `void deallocate_bytes(void* p, size_t nbytes, size_t alignment = alignof(max_align_t))`
- `template<class U> [[nodiscard]] U* allocate_object(size_t n = 1)`
- `template<class U> void deallocate_object(U* p, size_t n = 1)`
- `template<class U, class... Args> [[nodiscard]] U* new_object(Args&&... args)`
- `template<class U> void delete_object(U* p)`
- `template<class U, class... Args> void construct(U* p, Args&&... args)`
- `polymorphic_allocator select_on_container_copy_construction() const`

### Non-templates

- `memory_resource* new_delete_resource() noexcept`
- `memory_resource* null_memory_resource() noexcept`
- `memory_resource* set_default_resource(memory_resource* r) noexcept`
- `memory_resource* get_default_resource() noexcept`
- `synchronized_pool_resource(const pool_options& opts, memory_resource* upstream)`
- `void release()`
- `memory_resource* upstream_resource() const`
- `pool_options options() const`
- `void* do_allocate(size_t, size_t) override`
- `void do_deallocate(void*, size_t, size_t) override`
- `bool do_is_equal(const memory_resource&) const noexcept override`
- `unsynchronized_pool_resource(const pool_options& opts, memory_resource* upstream)`
- `void release()`
- `memory_resource* upstream_resource() const`
- `pool_options options() const`
- `void* do_allocate(size_t, size_t) override`
- `void do_deallocate(void*, size_t, size_t) override`
- `bool do_is_equal(const memory_resource&) const noexcept override`
- `explicit monotonic_buffer_resource(memory_resource* upstream)`
- `monotonic_buffer_resource(size_t initial_size, memory_resource* upstream)`
- `monotonic_buffer_resource(void* buffer, size_t buffer_size, memory_resource* upstream)`
- `void release()`
- `memory_resource* upstream_resource() const`
- `void* do_allocate(size_t, size_t) override`
- `void do_deallocate(void*, size_t, size_t) override`
- `bool do_is_equal(const memory_resource&) const noexcept override`

## `<meta>`

Templates: 7 · non-templates: 104

### Templates

- `template<class T> consteval info reflect_value(const T&)`
- `template<class T> consteval info reflect_object(T&)`
- `template<class F> consteval info reflect_function(F&)`
- `template<class T> consteval T extract(info r)`
- `consteval string_view name_of(info r)`
- `template<class T> consteval optional<T> annotation_of_type(info r)`
- `consteval vector<info> attributes_of(info r)`

### Non-templates

- `consteval info reflect_invoke(info target, span<const info> args)`
- `consteval info reflect_invoke(info target, span<const info> tmpl_args, span<const info> args)`
- `consteval string_view qualified_name_of(info r)`
- `consteval string_view display_name_of(info r)`
- `consteval u8string_view u8name_of(info r)`
- `consteval u8string_view u8qualified_name_of(info r)`
- `consteval u8string_view u8display_name_of(info r)`
- `consteval bool has_identifier(info r)`
- `consteval string_view identifier_of(info r)`
- `consteval u8string_view u8identifier_of(info r)`
- `consteval info parent_of(info r)`
- `consteval info type_of(info r)`
- `consteval info object_of(info r)`
- `consteval info value_of(info r)`
- `consteval info template_of(info r)`
- `consteval vector<info> template_arguments_of(info r)`
- `consteval vector<info> members_of(info r)`
- `consteval vector<info> bases_of(info r)`
- `consteval vector<info> static_data_members_of(info r)`
- `consteval vector<info> nonstatic_data_members_of(info r)`
- `consteval vector<info> subobjects_of(info r)`
- `consteval vector<info> enumerators_of(info r)`
- `consteval info substitute(info templ, span<const info> args)`
- `consteval bool is_public(info r)`
- `consteval bool is_protected(info r)`
- `consteval bool is_private(info r)`
- `consteval bool is_accessible(info r)`
- `consteval bool is_virtual(info r)`
- `consteval bool is_pure_virtual(info r)`
- `consteval bool is_override(info r)`
- `consteval bool is_deleted(info r)`
- `consteval bool is_defaulted(info r)`
- `consteval bool is_explicit(info r)`
- `consteval bool is_noexcept(info r)`
- `consteval bool is_bit_field(info r)`
- `consteval bool is_enumerator(info r)`
- `consteval bool is_const(info r)`
- `consteval bool is_volatile(info r)`
- `consteval bool is_mutable_member(info r)`
- `consteval bool is_lvalue_reference_qualified(info r)`
- `consteval bool is_rvalue_reference_qualified(info r)`
- `consteval bool has_static_storage_duration(info r)`
- `consteval bool has_thread_local_storage_duration(info r)`
- `consteval bool has_automatic_storage_duration(info r)`
- `consteval bool has_internal_linkage(info r)`
- `consteval bool has_module_linkage(info r)`
- `consteval bool has_external_linkage(info r)`
- `consteval bool has_linkage(info r)`
- `consteval bool is_class_member(info r)`
- `consteval bool is_namespace_member(info r)`
- `consteval bool is_nonstatic_data_member(info r)`
- `consteval bool is_static_member(info r)`
- `consteval bool is_base(info r)`
- `consteval bool is_data_member_spec(info r)`
- `consteval bool is_namespace(info r)`
- `consteval bool is_function(info r)`
- `consteval bool is_variable(info r)`
- `consteval bool is_type(info r)`
- `consteval bool is_alias(info r)`
- `consteval bool is_complete_type(info r)`
- `consteval bool is_enumerable_type(info r)`
- `consteval bool is_template(info r)`
- `consteval bool is_function_template(info r)`
- `consteval bool is_variable_template(info r)`
- `consteval bool is_class_template(info r)`
- `consteval bool is_alias_template(info r)`
- `consteval bool is_conversion_function_template(info r)`
- `consteval bool is_operator_function_template(info r)`
- `consteval bool is_literal_operator_template(info r)`
- `consteval bool is_constructor_template(info r)`
- `consteval bool is_concept(info r)`
- `consteval bool is_structured_binding(info r)`
- `consteval bool is_value(info r)`
- `consteval bool is_object(info r)`
- `consteval bool is_constructor(info r)`
- `consteval bool is_destructor(info r)`
- `consteval bool is_special_member_function(info r)`
- `consteval bool is_user_provided(info r)`
- `consteval bool is_user_declared(info r)`
- `consteval bool is_inline(info r)`
- `consteval bool is_constexpr(info r)`
- `consteval bool is_consteval(info r)`
- `consteval bool is_constinit(info r)`
- `consteval bool is_template_specialization(info r)`
- `consteval bool is_partial_specialization(info r)`
- `consteval bool has_default_argument(info r)`
- `consteval bool is_lvalue(info r)`
- `consteval bool is_xvalue(info r)`
- `consteval bool is_prvalue(info r)`
- `consteval info dealias(info r)`
- `consteval info return_type_of(info r)`
- `consteval vector<info> parameters_of(info r)`
- `consteval vector<info> template_parameters_of(info r)`
- `consteval info reflect_constant_array(span<const info>)`
- `consteval info reflect_constant_string(string_view)`
- `consteval vector<info> annotations_of(info r)`
- `consteval vector<info> annotations_of(info r, info type)`
- `consteval info data_member_spec(info type, data_member_options options = {})`
- `consteval info define_aggregate(info type_class, span<const info> members)`
- `consteval info designating_class() const noexcept`
- `static consteval access_context current() noexcept`
- `static consteval access_context unprivileged() noexcept`
- `static consteval access_context unchecked() noexcept`
- `consteval bool operator==(info a, info b)`

## `<mutex>`

Templates: 18 · non-templates: 12

### Templates

- `template<class Rep, class Period> bool try_lock_for(const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> bool try_lock_until(const chrono::time_point<Clock, Duration>&)`
- `void unlock()`
- `native_handle_type native_handle()`
- `template<class Rep, class Period> bool try_lock_for(const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> bool try_lock_until(const chrono::time_point<Clock, Duration>&)`
- `void unlock()`
- `native_handle_type native_handle()`
- `explicit scoped_lock(MutexTypes&...)`
- `~scoped_lock()`
- `template<class Rep, class Period> unique_lock(Mutex&, const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> unique_lock(Mutex&, const chrono::time_point<Clock, Duration>&)`
- `unique_lock& operator=(unique_lock&&) noexcept`
- `template<class Rep, class Period> bool try_lock_for(const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> bool try_lock_until(const chrono::time_point<Clock, Duration>&)`
- `int try_lock(L1&, L2&, L3&...)`
- `void lock(L1&, L2&, L3&...)`
- `void call_once(once_flag&, Callable&&, Args&&...)`

### Non-templates

- `void lock()`
- `bool try_lock()`
- `void unlock()`
- `native_handle_type native_handle()`
- `void lock()`
- `bool try_lock() noexcept`
- `void unlock()`
- `native_handle_type native_handle()`
- `void lock()`
- `bool try_lock()`
- `void lock()`
- `bool try_lock() noexcept`

## `<new>`

Templates: 0 · non-templates: 2

### Non-templates

- `new_handler get_new_handler() noexcept`
- `new_handler set_new_handler(new_handler new_p) noexcept`

## `<numeric>`

Templates: 48 · non-templates: 0

### Templates

- `template<class InputIt, class T> constexpr T accumulate(InputIt, InputIt, T)`
- `template<class InputIt, class T, class BinaryOp> constexpr T accumulate(InputIt, InputIt, T, BinaryOp)`
- `template<class InputIt, class T> constexpr T reduce(InputIt, InputIt, T)`
- `template<class InputIt, class T, class BinaryOp> constexpr T reduce(InputIt, InputIt, T, BinaryOp)`
- `template<class InputIt> constexpr typename iterator_traits<InputIt>::value_type reduce(InputIt, InputIt)`
- `template<class InputIt1, class InputIt2, class T> constexpr T inner_product(InputIt1, InputIt1, InputIt2, T)`
- `template<class InputIt1, class InputIt2, class T, class Op1, class Op2> constexpr T inner_product(InputIt1, InputIt1, InputIt2, T, Op1, Op2)`
- `template<class InputIt1, class InputIt2, class T> constexpr T transform_reduce(InputIt1, InputIt1, InputIt2, T)`
- `template<class InputIt, class T, class BinaryOp, class UnaryOp> constexpr T transform_reduce(InputIt, InputIt, T, BinaryOp, UnaryOp)`
- `template<class InputIt, class OutputIt> constexpr OutputIt adjacent_difference(InputIt, InputIt, OutputIt)`
- `template<class InputIt, class OutputIt, class BinaryOp> constexpr OutputIt adjacent_difference(InputIt, InputIt, OutputIt, BinaryOp)`
- `template<class InputIt, class OutputIt> constexpr OutputIt partial_sum(InputIt, InputIt, OutputIt)`
- `template<class InputIt, class OutputIt, class BinaryOp> constexpr OutputIt partial_sum(InputIt, InputIt, OutputIt, BinaryOp)`
- `template<class InputIt, class OutputIt, class T> constexpr OutputIt exclusive_scan(InputIt, InputIt, OutputIt, T)`
- `template<class InputIt, class OutputIt, class T, class BinaryOp> constexpr OutputIt exclusive_scan(InputIt, InputIt, OutputIt, T, BinaryOp)`
- `template<class InputIt, class OutputIt> constexpr OutputIt inclusive_scan(InputIt, InputIt, OutputIt)`
- `template<class InputIt, class OutputIt, class BinaryOp> constexpr OutputIt inclusive_scan(InputIt, InputIt, OutputIt, BinaryOp)`
- `template<class InputIt, class OutputIt, class BinaryOp, class T> constexpr OutputIt inclusive_scan(InputIt, InputIt, OutputIt, BinaryOp, T)`
- `template<class InputIt, class OutputIt, class T, class UnaryOp, class BinaryOp> constexpr OutputIt transform_exclusive_scan(InputIt, InputIt, OutputIt, T, BinaryOp, UnaryOp)`
- `template<class InputIt, class OutputIt, class BinaryOp, class UnaryOp> constexpr OutputIt transform_inclusive_scan(InputIt, InputIt, OutputIt, BinaryOp, UnaryOp)`
- `template<class InputIt, class OutputIt, class BinaryOp, class UnaryOp, class T> constexpr OutputIt transform_inclusive_scan(InputIt, InputIt, OutputIt, BinaryOp, UnaryOp, T)`
- `template<class ForwardIt, class T> constexpr void iota(ForwardIt, ForwardIt, T)`
- `template<class M, class N> constexpr common_type_t<M, N> gcd(M m, N n)`
- `template<class M, class N> constexpr common_type_t<M, N> lcm(M m, N n)`
- `template<class T> constexpr T midpoint(T a, T b) noexcept`
- `template<class T> constexpr T* midpoint(T* a, T* b)`
- `template<class ExPo, class FwdIt> auto reduce(ExPo&&, FwdIt, FwdIt)`
- `template<class ExPo, class FwdIt, class T> T reduce(ExPo&&, FwdIt, FwdIt, T)`
- `template<class ExPo, class FwdIt, class T, class BinOp> T reduce(ExPo&&, FwdIt, FwdIt, T, BinOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class T> T transform_reduce(ExPo&&, FwdIt1, FwdIt1, FwdIt2, T)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class T, class BinOp1, class BinOp2> T transform_reduce(ExPo&&, FwdIt1, FwdIt1, FwdIt2, T, BinOp1, BinOp2)`
- `template<class ExPo, class FwdIt, class T, class BinOp, class UnaryOp> T transform_reduce(ExPo&&, FwdIt, FwdIt, T, BinOp, UnaryOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2> FwdIt2 adjacent_difference(ExPo&&, FwdIt1, FwdIt1, FwdIt2)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class BinOp> FwdIt2 adjacent_difference(ExPo&&, FwdIt1, FwdIt1, FwdIt2, BinOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class T> FwdIt2 exclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, T)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class T, class BinOp> FwdIt2 exclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, T, BinOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2> FwdIt2 inclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class BinOp> FwdIt2 inclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, BinOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class BinOp, class T> FwdIt2 inclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, BinOp, T)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class T, class UnaryOp, class BinOp> FwdIt2 transform_exclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, T, BinOp, UnaryOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class BinOp, class UnaryOp> FwdIt2 transform_inclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, BinOp, UnaryOp)`
- `template<class ExPo, class FwdIt1, class FwdIt2, class BinOp, class UnaryOp, class T> FwdIt2 transform_inclusive_scan(ExPo&&, FwdIt1, FwdIt1, FwdIt2, BinOp, UnaryOp, T)`
- `inline constexpr auto iota = [](auto&&...)`
- `template<class T> constexpr T add_sat(T x, T y) noexcept`
- `template<class T> constexpr T sub_sat(T x, T y) noexcept`
- `template<class T> constexpr T mul_sat(T x, T y) noexcept`
- `template<class T> constexpr T div_sat(T x, T y) noexcept`
- `template<class R, class T> constexpr R saturate_cast(T x) noexcept`

## `<optional>`

Templates: 59 · non-templates: 0

### Templates

- `constexpr optional(const optional&)`
- `constexpr optional(optional&&) noexcept`
- `template<class U> constexpr optional(const optional<U>&)`
- `template<class U> constexpr optional(optional<U>&&)`
- `template<class... Args> constexpr explicit optional(in_place_t, Args&&... args)`
- `template<class U, class... Args> constexpr explicit optional(in_place_t, initializer_list<U> il, Args&&... args)`
- `template<class U = T> constexpr optional(U&& v)`
- `~optional()`
- `optional& operator=(nullopt_t) noexcept`
- `optional& operator=(const optional&)`
- `optional& operator=(optional&&) noexcept`
- `template<class U = T> optional& operator=(U&& v)`
- `template<class U> optional& operator=(const optional<U>&)`
- `template<class U> optional& operator=(optional<U>&&)`
- `template<class... Args> T& emplace(Args&&...)`
- `template<class U, class... Args> T& emplace(initializer_list<U>, Args&&...)`
- `void swap(optional&) noexcept`
- `void reset() noexcept`
- `constexpr const T* operator->() const noexcept`
- `constexpr T* operator->() noexcept`
- `constexpr const T& operator*() const& noexcept`
- `constexpr T& operator*() & noexcept`
- `constexpr const T&& operator*() const&& noexcept`
- `constexpr T&& operator*() && noexcept`
- `constexpr T& value() &`
- `constexpr const T& value() const&`
- `constexpr T&& value() &&`
- `constexpr const T&& value() const&&`
- `template<class U> constexpr T value_or(U&& v) const&`
- `template<class U> constexpr T value_or(U&& v) &&`
- `template<class F> constexpr auto and_then(F&& f) &`
- `template<class F> constexpr auto and_then(F&& f) const&`
- `template<class F> constexpr auto and_then(F&& f) &&`
- `template<class F> constexpr auto and_then(F&& f) const&&`
- `template<class F> constexpr auto transform(F&& f) &`
- `template<class F> constexpr auto transform(F&& f) const&`
- `template<class F> constexpr auto transform(F&& f) &&`
- `template<class F> constexpr auto transform(F&& f) const&&`
- `template<class F> constexpr optional or_else(F&& f) const&`
- `template<class F> constexpr optional or_else(F&& f) &&`
- `constexpr bool operator==(const optional<T>& lhs, const optional<U>& rhs)`
- `constexpr auto operator<=>(const optional<T>& lhs, const optional<U>& rhs)`
- `constexpr bool operator==(const optional<T>& opt, nullopt_t) noexcept`
- `constexpr auto operator<=>(const optional<T>& opt, nullopt_t) noexcept`
- `constexpr bool operator==(const optional<T>&, const U&)`
- `constexpr auto operator<=>(const optional<T>&, const U&)`
- `constexpr optional<T> make_optional(Args&&... args)`
- `constexpr optional<T> make_optional(initializer_list<U> il, Args&&... args)`
- `template<class T> struct hash<optional<T>> { size_t operator()(const optional<T>& o) const { throw 0; } };`
- `template<class U = T> constexpr optional(U&& u) noexcept : val_(addressof(u))`
- `template<class U> constexpr explicit optional(const optional<U&>&) noexcept`
- `template<class U = T> constexpr optional& operator=(U&& u) noexcept`
- `template<class U> constexpr optional& operator=(const optional<U&>&) noexcept`
- `template<class U = T> constexpr T& emplace(U&&) noexcept`
- `constexpr T& value() const`
- `template<class U> constexpr T value_or(U&& default_value) const`
- `template<class F> constexpr auto and_then(F&& f) const`
- `template<class F> constexpr auto transform(F&& f) const`
- `template<class F> constexpr optional or_else(F&& f) const`

## `<ostream>`

Templates: 42 · non-templates: 2

### Templates

- `explicit basic_ostream(basic_streambuf<CharT, Traits>* sb)`
- `basic_ostream& operator<<(basic_ostream& (*pf)(basic_ostream&))`
- `basic_ostream& operator<<(basic_ios<CharT, Traits>& (*pf)(basic_ios<CharT, Traits>&))`
- `basic_ostream& operator<<(ios_base& (*pf)(ios_base&))`
- `basic_ostream& operator<<(bool)`
- `basic_ostream& operator<<(short)`
- `basic_ostream& operator<<(unsigned short)`
- `basic_ostream& operator<<(int)`
- `basic_ostream& operator<<(unsigned int)`
- `basic_ostream& operator<<(long)`
- `basic_ostream& operator<<(unsigned long)`
- `basic_ostream& operator<<(long long)`
- `basic_ostream& operator<<(unsigned long long)`
- `basic_ostream& operator<<(float)`
- `basic_ostream& operator<<(double)`
- `basic_ostream& operator<<(long double)`
- `basic_ostream& operator<<(const void*)`
- `basic_ostream& operator<<(nullptr_t)`
- `basic_ostream& operator<<(basic_streambuf<CharT, Traits>*)`
- `basic_ostream& put(char_type)`
- `basic_ostream& write(const char_type*, streamsize)`
- `basic_ostream& flush()`
- `pos_type tellp()`
- `basic_ostream& seekp(pos_type)`
- `basic_ostream& seekp(off_type, ios_base::seekdir)`
- `basic_ostream(basic_ostream&&)`
- `basic_ostream& operator=(basic_ostream&&)`
- `void swap(basic_ostream&)`
- `basic_ostream<CharT, Traits>& operator<<(basic_ostream<CharT, Traits>&, CharT)`
- `basic_ostream<CharT, Traits>& operator<<(basic_ostream<CharT, Traits>&, const CharT*)`
- `basic_ostream<CharT, Traits>& operator<<(basic_ostream<CharT, Traits>&, char)`
- `basic_ostream<CharT, Traits>& operator<<(basic_ostream<CharT, Traits>&, const char*)`
- `basic_ostream<char, Traits>& operator<<(basic_ostream<char, Traits>&, signed char)`
- `basic_ostream<char, Traits>& operator<<(basic_ostream<char, Traits>&, unsigned char)`
- `basic_ostream<char, Traits>& operator<<(basic_ostream<char, Traits>&, const signed char*)`
- `basic_ostream<char, Traits>& operator<<(basic_ostream<char, Traits>&, const unsigned char*)`
- `basic_ostream<CharT, Traits>& operator<<(basic_ostream<CharT, Traits>&& os, const T& v)`
- `void print(ostream& os, format_string<Args...> fmt, Args&&... args)`
- `void println(ostream& os, format_string<Args...> fmt, Args&&... args)`
- `inline void println(ostream& os)`
- `void vprint_unicode(ostream& os, string_view fmt, format_args args)`
- `void vprint_nonunicode(ostream& os, string_view fmt, format_args args)`

### Non-templates

- `explicit sentry(basic_ostream& os) : ok_(false), os_(os)`
- `~sentry()`

## `<print>`

Templates: 8 · non-templates: 8

### Templates

- `void print(format_string<Args...> fmt, Args&&... args)`
- `void print(FILE* stream, format_string<Args...> fmt, Args&&... args)`
- `void print(ostream& os, format_string<Args...> fmt, Args&&... args)`
- `void println(format_string<Args...> fmt, Args&&... args)`
- `void println(FILE* stream, format_string<Args...> fmt, Args&&... args)`
- `void println(ostream& os, format_string<Args...> fmt, Args&&... args)`
- `inline void println()`
- `inline void println(FILE* stream)`

### Non-templates

- `inline void println(ostream& os)`
- `void vprint_unicode(string_view fmt, format_args args)`
- `void vprint_unicode(FILE* stream, string_view fmt, format_args args)`
- `void vprint_unicode(ostream& os, string_view fmt, format_args args)`
- `void vprint_unicode_buffered(FILE* stream, string_view fmt, format_args args)`
- `void vprint_nonunicode(string_view fmt, format_args args)`
- `void vprint_nonunicode(FILE* stream, string_view fmt, format_args args)`
- `void vprint_nonunicode(ostream& os, string_view fmt, format_args args)`

## `<queue>`

Templates: 35 · non-templates: 0

### Templates

- `template<class InputIt> queue(InputIt first, InputIt last)`
- `template<class Alloc> explicit queue(const Alloc& a)`
- `template<class Alloc> queue(const Container& c, const Alloc& a)`
- `template<class Alloc> queue(Container&& c, const Alloc& a)`
- `template<class Alloc> queue(const queue& q, const Alloc& a)`
- `template<class Alloc> queue(queue&& q, const Alloc& a)`
- `[[nodiscard]] bool empty() const`
- `size_type size() const`
- `reference front()`
- `const_reference front() const`
- `reference back()`
- `const_reference back() const`
- `void push(const value_type& x)`
- `void push(value_type&& x)`
- `template<class... Args> decltype(auto) emplace(Args&&... args)`
- `template<class R> void push_range(R&&)`
- `void pop()`
- `void swap(queue& q) noexcept`
- `bool operator==(const queue<T, Container>&, const queue<T, Container>&)`
- `auto operator<=>(const queue<T, Container>&, const queue<T, Container>&)`
- `explicit priority_queue(const Compare& x)`
- `priority_queue(const Compare& x, const Container& y)`
- `priority_queue(const Compare& x, Container&& y)`
- `template<class InputIt> priority_queue(InputIt, InputIt, const Compare& = Compare())`
- `template<class InputIt> priority_queue(InputIt, InputIt, const Compare&, const Container&)`
- `template<class InputIt> priority_queue(InputIt, InputIt, const Compare&, Container&&)`
- `[[nodiscard]] bool empty() const`
- `size_type size() const`
- `const_reference top() const`
- `void push(const value_type&)`
- `void push(value_type&&)`
- `template<class... Args> void emplace(Args&&...)`
- `template<class R> void push_range(R&&)`
- `void pop()`
- `void swap(priority_queue&) noexcept`

## `<random>`

Templates: 275 · non-templates: 3

### Templates

- `explicit linear_congruential_engine(result_type s)`
- `template<class Sseq> explicit linear_congruential_engine(Sseq& q)`
- `void seed(result_type = default_seed)`
- `template<class Sseq> void seed(Sseq&)`
- `result_type operator()()`
- `void discard(unsigned long long)`
- `static constexpr result_type max() noexcept`
- `explicit mersenne_twister_engine(result_type s)`
- `template<class Sseq> explicit mersenne_twister_engine(Sseq& q)`
- `void seed(result_type = default_seed)`
- `result_type operator()()`
- `void discard(unsigned long long)`
- `explicit subtract_with_carry_engine(result_type s)`
- `void seed(result_type = default_seed)`
- `result_type operator()()`
- `void discard(unsigned long long)`
- `template<class T> seed_seq(initializer_list<T>)`
- `template<class InputIt> seed_seq(InputIt, InputIt)`
- `template<class RandomIt> void generate(RandomIt, RandomIt)`
- `size_t size() const noexcept`
- `template<class OutputIt> void param(OutputIt) const`
- `template<class RealType, class URBG> RealType generate_canonical(URBG&)`
- `explicit uniform_int_distribution(IntType a, IntType b = numeric_limits<IntType>::max())`
- `explicit uniform_int_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `result_type min() const`
- `result_type max() const`
- `IntType a() const`
- `IntType b() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit uniform_real_distribution(RealType a, RealType b = 1.0)`
- `explicit uniform_real_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `result_type min() const`
- `result_type max() const`
- `RealType a() const`
- `RealType b() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit bernoulli_distribution(double p)`
- `explicit bernoulli_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `double p() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit binomial_distribution(IntType t, double p = 0.5)`
- `explicit binomial_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `IntType t() const`
- `double p() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit geometric_distribution(double p)`
- `explicit geometric_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `double p() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit negative_binomial_distribution(IntType k, double p = 0.5)`
- `explicit negative_binomial_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `IntType k() const`
- `double p() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit poisson_distribution(double mean)`
- `explicit poisson_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `double mean() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit exponential_distribution(RealType lambda)`
- `explicit exponential_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType lambda() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit gamma_distribution(RealType alpha, RealType beta = 1.0)`
- `explicit gamma_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType alpha() const`
- `RealType beta() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit weibull_distribution(RealType a, RealType b = 1.0)`
- `explicit weibull_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType a() const`
- `RealType b() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit extreme_value_distribution(RealType a, RealType b = 1.0)`
- `explicit extreme_value_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType a() const`
- `RealType b() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit normal_distribution(RealType mean, RealType stddev = 1.0)`
- `explicit normal_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType mean() const`
- `RealType stddev() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit lognormal_distribution(RealType m, RealType s = 1.0)`
- `explicit lognormal_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType m() const`
- `RealType s() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit chi_squared_distribution(RealType n)`
- `explicit chi_squared_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType n() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit cauchy_distribution(RealType a, RealType b = 1.0)`
- `explicit cauchy_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType a() const`
- `RealType b() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit fisher_f_distribution(RealType m, RealType n = 1.0)`
- `explicit fisher_f_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType m() const`
- `RealType n() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `explicit student_t_distribution(RealType n)`
- `explicit student_t_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `RealType n() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `template<class InputIt> param_type(InputIt, InputIt)`
- `param_type(initializer_list<double>)`
- `template<class UnaryOp> param_type(size_t, double, double, UnaryOp)`
- `vector<double> probabilities() const`
- `template<class InputIt> discrete_distribution(InputIt, InputIt)`
- `discrete_distribution(initializer_list<double>)`
- `template<class UnaryOp> discrete_distribution(size_t, double, double, UnaryOp)`
- `explicit discrete_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `vector<double> probabilities() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `template<class InputIt1, class InputIt2> param_type(InputIt1, InputIt1, InputIt2)`
- `template<class UnaryOp> param_type(initializer_list<RealType>, UnaryOp)`
- `template<class UnaryOp> param_type(size_t, RealType, RealType, UnaryOp)`
- `vector<RealType> intervals() const`
- `vector<RealType> densities() const`
- `template<class InputIt1, class InputIt2> piecewise_constant_distribution(InputIt1, InputIt1, InputIt2)`
- `template<class UnaryOp> piecewise_constant_distribution(initializer_list<RealType>, UnaryOp)`
- `template<class UnaryOp> piecewise_constant_distribution(size_t, RealType, RealType, UnaryOp)`
- `explicit piecewise_constant_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `vector<RealType> intervals() const`
- `vector<RealType> densities() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `template<class InputIt1, class InputIt2> param_type(InputIt1, InputIt1, InputIt2)`
- `template<class UnaryOp> param_type(initializer_list<RealType>, UnaryOp)`
- `template<class UnaryOp> param_type(size_t, RealType, RealType, UnaryOp)`
- `vector<RealType> intervals() const`
- `vector<RealType> densities() const`
- `template<class InputIt1, class InputIt2> piecewise_linear_distribution(InputIt1, InputIt1, InputIt2)`
- `template<class UnaryOp> piecewise_linear_distribution(initializer_list<RealType>, UnaryOp)`
- `template<class UnaryOp> piecewise_linear_distribution(size_t, RealType, RealType, UnaryOp)`
- `explicit piecewise_linear_distribution(const param_type&)`
- `template<class URBG> result_type operator()(URBG&)`
- `template<class URBG> result_type operator()(URBG&, const param_type&)`
- `vector<RealType> intervals() const`
- `vector<RealType> densities() const`
- `result_type min() const`
- `result_type max() const`
- `param_type param() const`
- `void param(const param_type&)`
- `discard_block_engine()`
- `explicit discard_block_engine(const Engine&)`
- `explicit discard_block_engine(Engine&&)`
- `explicit discard_block_engine(result_type)`
- `template<class Sseq> explicit discard_block_engine(Sseq&)`
- `void seed()`
- `void seed(result_type)`
- `template<class Sseq> void seed(Sseq&)`
- `const Engine& base() const noexcept`
- `result_type operator()()`
- `void discard(unsigned long long)`
- `static constexpr result_type max()`
- `independent_bits_engine()`
- `explicit independent_bits_engine(const Engine&)`
- `explicit independent_bits_engine(Engine&&)`
- `explicit independent_bits_engine(result_type)`
- `template<class Sseq> explicit independent_bits_engine(Sseq&)`
- `void seed()`
- `void seed(result_type)`
- `template<class Sseq> void seed(Sseq&)`
- `const Engine& base() const noexcept`
- `result_type operator()()`
- `void discard(unsigned long long)`
- `shuffle_order_engine()`
- `explicit shuffle_order_engine(const Engine&)`
- `explicit shuffle_order_engine(Engine&&)`
- `explicit shuffle_order_engine(result_type)`
- `template<class Sseq> explicit shuffle_order_engine(Sseq&)`
- `void seed()`
- `void seed(result_type)`
- `template<class Sseq> void seed(Sseq&)`
- `const Engine& base() const noexcept`
- `result_type operator()()`
- `void discard(unsigned long long)`
- `static constexpr result_type max() noexcept`
- `explicit philox_engine(result_type)`
- `template<class Sseq> explicit philox_engine(Sseq&)`
- `void seed(result_type = default_seed)`
- `template<class Sseq> void seed(Sseq&)`
- `template<class It> void set_counter(It, It)`
- `result_type operator()()`
- `void discard(unsigned long long)`

### Non-templates

- `explicit random_device(const string&)`
- `result_type operator()()`
- `double entropy() const noexcept`

## `<ranges>`

Templates: 411 · non-templates: 64

### Templates

- `constexpr auto operator()(T&& t) const noexcept(noexcept(t.begin()))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(begin(static_cast<T&&>(t))))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(t.end()))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(end(static_cast<T&&>(t))))`
- `struct __cbegin_fn { template<class T> constexpr auto operator()(T&& t) const { throw 0; } };`
- `struct __cend_fn { template<class T> constexpr auto operator()(T&& t) const { throw 0; } };`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(t.rbegin()))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(rbegin(static_cast<T&&>(t))))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(t.rend()))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(rend(static_cast<T&&>(t))))`
- `struct __crbegin_fn { template<class T> constexpr auto operator()(T&& t) const { throw 0; } };`
- `struct __crend_fn { template<class T> constexpr auto operator()(T&& t) const { throw 0; } };`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(t.size()))`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(size(static_cast<T&&>(t))))`
- `struct __ssize_fn { template<class T> constexpr auto operator()(T&& t) const { throw 0; } };`
- `constexpr bool operator()(T&& t) const noexcept(noexcept(bool(t.empty())))`
- `template<class T> constexpr bool operator()(T&&) const`
- `constexpr auto operator()(T&& t) const noexcept(noexcept(t.data()))`
- `template<class T> constexpr auto operator()(T&& t) const`
- `struct __cdata_fn { template<class T> constexpr auto operator()(T&& t) const { throw 0; } };`
- `constexpr bool empty()`
- `constexpr bool empty() const`
- `constexpr explicit operator bool()`
- `constexpr explicit operator bool() const`
- `constexpr auto data()`
- `constexpr auto data() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr auto front()`
- `constexpr auto front() const`
- `constexpr auto back()`
- `constexpr auto back() const`
- `template<class T> constexpr auto operator[](T&& t)`
- `template<class T> constexpr auto operator[](T&& t) const`
- `constexpr subrange(I i, S s)`
- `template<class R> constexpr subrange(R&& r)`
- `constexpr I begin() const`
- `constexpr S end() const`
- `constexpr bool empty() const`
- `constexpr auto size() const`
- `constexpr subrange next(iter_difference_t<I> n = 1) const`
- `constexpr subrange prev(iter_difference_t<I> n = 1) const`
- `constexpr subrange& advance(iter_difference_t<I> n)`
- `constexpr auto end() const`
- `constexpr auto size() const`
- `constexpr explicit repeat_view(piecewise_construct_t, tuple<TArgs...>, tuple<BoundArgs...> = {})`
- `constexpr iterator begin() const`
- `constexpr iterator end() const requires (!same_as<Bound, unreachable_sentinel_t>)`
- `constexpr auto size() const requires (!same_as<Bound, unreachable_sentinel_t>)`
- `constexpr iterator_t<R> begin() const`
- `constexpr sentinel_t<R> end() const`
- `constexpr bool empty() const requires requires { ranges::empty(*r_); }`
- `constexpr auto size() const requires sized_range<R>`
- `constexpr auto data() const requires contiguous_range<R>`
- `constexpr iterator_t<R> begin()`
- `constexpr sentinel_t<R> end()`
- `constexpr iterator_t<const R> begin() const requires range<const R>`
- `constexpr sentinel_t<const R> end() const requires range<const R>`
- `constexpr bool empty() requires requires { ranges::empty(r_); }`
- `constexpr bool empty() const requires requires { ranges::empty(r_); }`
- `constexpr auto size() requires sized_range<R>`
- `constexpr auto size() const requires sized_range<const R>`
- `constexpr auto data() requires contiguous_range<R>`
- `constexpr auto data() const requires contiguous_range<const R>`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr reverse_iterator<iterator_t<V>> begin()`
- `constexpr reverse_iterator<iterator_t<V>> end()`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator begin()`
- `constexpr auto end()`
- `constexpr decltype(auto) operator*() const`
- `constexpr iterator begin()`
- `constexpr const_iterator begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `template<bool OtherConst> friend constexpr bool operator==(const counted_iterator<iterator_t<conditional_t<OtherConst, const V, V>>>&, const sentinel&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `friend constexpr bool operator==(const iterator_t<Base>& x, const sentinel& y)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr iterator_t<V> begin()`
- `constexpr iterator_t<const V> begin() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator_t<V> begin()`
- `constexpr iterator_t<const V> begin() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr decltype(auto) operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&) requires forward_range<Base>`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `template<class R> constexpr split_view(R&& r, range_value_t<R>)`
- `constexpr iterator begin()`
- `constexpr auto end()`
- `constexpr iterator(iterator<!Const>)`
- `friend constexpr bool operator==(const iterator&, const iterator&) requires equality_comparable<iterator_t<Base>>`
- `friend constexpr auto operator<=>(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(const iterator&, const iterator&) requires random_access_range<Base>`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr range_difference_t<conditional_t<OtherConst, const V, V>> operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr range_difference_t<conditional_t<OtherConst, const V, V>> operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr outer_iterator(outer_iterator<!Const>)`
- `constexpr value_type operator*() const`
- `constexpr outer_iterator& operator++()`
- `friend constexpr bool operator==(const outer_iterator&, const outer_iterator&) requires forward_range<Base>`
- `friend constexpr bool operator==(const outer_iterator&, default_sentinel_t)`
- `constexpr decltype(auto) operator*() const`
- `constexpr inner_iterator& operator++()`
- `friend constexpr bool operator==(const inner_iterator&, const inner_iterator&) requires forward_range<Base>`
- `friend constexpr bool operator==(const inner_iterator&, default_sentinel_t)`
- `template<class R> constexpr lazy_split_view(R&& r, range_value_t<R>)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr move_iterator<iterator_t<V>> begin()`
- `constexpr move_iterator<iterator_t<const V>> begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const> i)`
- `constexpr auto operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires (bidirectional_range<conditional_t<Const, const Vs, Vs>> && ...)`
- `constexpr iterator& operator+=(difference_type) requires (random_access_range<conditional_t<Const, const Vs, Vs>> && ...)`
- `constexpr iterator& operator-=(difference_type) requires (random_access_range<conditional_t<Const, const Vs, Vs>> && ...)`
- `constexpr auto operator[](difference_type n) const requires (random_access_range<conditional_t<Const, const Vs, Vs>> && ...)`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&)`
- `friend constexpr difference_type operator-(const iterator&, const iterator&)`
- `constexpr sentinel(sentinel<!Const> s)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const> i)`
- `constexpr decltype(auto) operator*() const`
- `constexpr decltype(auto) operator[](difference_type) const requires (random_access_range<conditional_t<Const, const Vs, Vs>> && ...)`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&)`
- `friend constexpr difference_type operator-(const iterator&, const iterator&)`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const> i)`
- `constexpr auto operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<Base>`
- `constexpr iterator& operator+=(difference_type) requires random_access_range<Base>`
- `constexpr iterator& operator-=(difference_type) requires random_access_range<Base>`
- `constexpr auto operator[](difference_type n) const requires random_access_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(const iterator&, const iterator&)`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr decltype(auto) operator*() const`
- `constexpr decltype(auto) operator[](difference_type) const requires random_access_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(const iterator&, const iterator&)`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr auto operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr value_type operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<Base>`
- `constexpr iterator& operator+=(difference_type) requires random_access_range<Base>`
- `constexpr iterator& operator-=(difference_type) requires random_access_range<Base>`
- `constexpr value_type operator[](difference_type) const requires random_access_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr bool operator==(const iterator&, default_sentinel_t)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(default_sentinel_t, const iterator&)`
- `friend constexpr difference_type operator-(const iterator&, default_sentinel_t)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator begin()`
- `constexpr auto end()`
- `constexpr iterator(iterator<!Const>)`
- `constexpr value_type operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<Base>`
- `constexpr iterator& operator+=(difference_type) requires random_access_range<Base>`
- `constexpr iterator& operator-=(difference_type) requires random_access_range<Base>`
- `constexpr value_type operator[](difference_type) const requires random_access_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(const iterator&, const iterator&) requires random_access_range<Base>`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr range_difference_t<conditional_t<OtherConst, const V, V>> operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr range_difference_t<conditional_t<OtherConst, const V, V>> operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<Base>`
- `constexpr iterator& operator+=(difference_type) requires random_access_range<Base>`
- `constexpr iterator& operator-=(difference_type) requires random_access_range<Base>`
- `constexpr decltype(auto) operator[](difference_type) const requires random_access_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&) requires equality_comparable<iterator_t<Base>>`
- `friend constexpr bool operator==(const iterator&, default_sentinel_t)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&) requires random_access_range<Base>`
- `friend constexpr difference_type operator-(const iterator&, const iterator&)`
- `friend constexpr difference_type operator-(default_sentinel_t, const iterator&)`
- `friend constexpr difference_type operator-(const iterator&, default_sentinel_t)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr decltype(auto) operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<Base>`
- `friend constexpr bool operator==(const iterator&, const iterator&) requires forward_range<Base>`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<class R> constexpr join_with_view(R&& r, range_value_t<range_reference_t<R>>)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr auto operator*() const`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--()`
- `constexpr iterator& operator+=(difference_type)`
- `constexpr iterator& operator-=(difference_type)`
- `constexpr auto operator[](difference_type) const`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr bool operator==(const iterator&, default_sentinel_t)`
- `friend constexpr auto operator<=>(const iterator&, const iterator&)`
- `friend constexpr difference_type operator-(const iterator&, const iterator&)`
- `friend constexpr difference_type operator-(const iterator&, default_sentinel_t)`
- `friend constexpr difference_type operator-(default_sentinel_t, const iterator&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr iterator(iterator<!Const>)`
- `constexpr auto operator*() const`
- `constexpr auto operator[](difference_type) const requires random_access_range<Base>`
- `constexpr sentinel(sentinel<!Const>)`
- `template<bool OtherConst> friend constexpr bool operator==(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr range_difference_t<conditional_t<OtherConst, const V, V>> operator-(const iterator<OtherConst>&, const sentinel&)`
- `template<bool OtherConst> friend constexpr range_difference_t<conditional_t<OtherConst, const V, V>> operator-(const sentinel&, const iterator<OtherConst>&)`
- `constexpr auto begin()`
- `constexpr auto begin() const`
- `constexpr auto end()`
- `constexpr auto end() const`
- `constexpr auto size()`
- `constexpr auto size() const`
- `constexpr auto begin()`
- `template<class R> constexpr auto operator()(R&&) const`
- `template<class R> constexpr auto operator()(R&&) &&`
- `template<class R> constexpr auto operator()(R&& r) const`
- `constexpr auto operator()(Pred pred) const`
- `constexpr auto operator()(R&& r, Pred pred) const`
- `constexpr auto operator()(F f) const`
- `constexpr auto operator()(R&& r, F f) const`
- `constexpr auto operator()(D count) const`
- `constexpr auto operator()(R&& r, D count) const`
- `constexpr auto operator()(Pred pred) const`
- `constexpr auto operator()(R&& r, Pred pred) const`
- `constexpr auto operator()(D count) const`
- `constexpr auto operator()(R&& r, D count) const`
- `constexpr auto operator()(Pred pred) const`
- `constexpr auto operator()(R&& r, Pred pred) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class P> constexpr auto operator()(P pattern) const`
- `template<class R, class P> constexpr auto operator()(R&& r, P pattern) const`
- `template<class P> constexpr auto operator()(P pattern) const`
- `template<class R, class P> constexpr auto operator()(R&& r, P pattern) const`
- `template<class P> constexpr auto operator()(P pattern) const`
- `template<class R, class P> constexpr auto operator()(R&& r, P pattern) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class... Rs> constexpr auto operator()(Rs&&... rs) const`
- `template<class F, class... Rs> constexpr auto operator()(F f, Rs&&... rs) const`
- `template<class R> constexpr auto operator()(R&& r) const`
- `template<class F> constexpr auto operator()(F f) const`
- `template<class R, class F> constexpr auto operator()(R&& r, F f) const`
- `template<class D> constexpr auto operator()(D n) const`
- `template<class R, class D> constexpr auto operator()(R&& r, D n) const`
- `template<class Pred> constexpr auto operator()(Pred pred) const`
- `template<class R, class Pred> constexpr auto operator()(R&& r, Pred pred) const`
- `template<class D> constexpr auto operator()(D n) const`
- `template<class R, class D> constexpr auto operator()(R&& r, D n) const`
- `template<class D> constexpr auto operator()(D n) const`
- `template<class R, class D> constexpr auto operator()(R&& r, D n) const`
- `template<class... Rs> constexpr auto operator()(Rs&&... rs) const`
- `template<class I, class D> constexpr auto operator()(I i, D n) const`
- `template<class T> constexpr auto operator()(T&& t) const`
- `template<class W> constexpr auto operator()(W w) const`
- `template<class W, class B> constexpr auto operator()(W w, B b) const`
- `template<class T> constexpr auto operator()(T&& t) const`
- `template<class T, class B> constexpr auto operator()(T&& t, B b) const`
- `template<class T> constexpr auto operator()(basic_istream<CharT, Traits>& s) const`
- `inline constexpr auto single = [](auto&& v)`
- `friend constexpr auto operator|(R&& r, const D& closure)`
- `friend constexpr auto operator|(R&& r, D&& closure)`
- `friend constexpr auto operator|(const D& lhs, const E& rhs)`
- `constexpr auto operator|(R&& r, C&& c)`
- `constexpr auto operator|(C1&& c1, C2&& c2)`
- `constexpr auto to(R&& r)`
- `constexpr C to(R&& r, Args&&... args)`
- `constexpr auto to(R&& r, Args&&... args)`
- `constexpr explicit concat_view(Views...)`
- `constexpr auto begin()`
- `constexpr auto end()`
- `constexpr auto size()`
- `constexpr explicit cache_latest_view(V)`
- `constexpr V base() const&`
- `constexpr V base() &&`
- `constexpr auto begin()`
- `constexpr auto end()`
- `constexpr auto size()`
- `constexpr explicit to_input_view(V)`
- `constexpr V base() const&`
- `constexpr V base() &&`
- `constexpr auto begin()`
- `constexpr auto end()`
- `constexpr auto size()`
- `inline constexpr auto concat = [](auto&&... rs)`
- `inline constexpr auto cache_latest = [](auto&& r)`
- `inline constexpr auto to_input = [](auto&& r)`
- `struct __generate_random_fn { template<class... A> auto operator()(A&&...) const { throw 0; } };`

### Non-templates

- `friend constexpr bool operator==(const iterator&, const sentinel&) { throw 0; } \`
- `constexpr auto begin() { throw 0; } \`
- `constexpr auto begin() const { throw 0; } \`
- `constexpr auto end() { throw 0; } \`
- `constexpr auto end() const { throw 0; } \`
- `constexpr auto size() { throw 0; } \`
- `constexpr auto size() const { throw 0; } \`
- `constexpr iterator& operator++()`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr bool operator==(const iterator&, const sentinel&)`
- `constexpr iterator& operator++()`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr bool operator==(const iterator&, const sentinel&)`
- `constexpr auto begin() const`
- `constexpr auto begin() const`
- `constexpr auto size() const`
- `constexpr value_type operator*() const`
- `constexpr outer_iterator& operator++()`
- `friend constexpr bool operator==(const outer_iterator&, default_sentinel_t)`
- `friend constexpr difference_type operator-(default_sentinel_t, const outer_iterator&)`
- `friend constexpr difference_type operator-(const outer_iterator&, default_sentinel_t)`
- `constexpr range_reference_t<V> operator*() const`
- `constexpr inner_iterator& operator++()`
- `friend constexpr bool operator==(const inner_iterator&, default_sentinel_t)`
- `friend constexpr difference_type operator-(default_sentinel_t, const inner_iterator&)`
- `friend constexpr difference_type operator-(const inner_iterator&, default_sentinel_t)`
- `constexpr iterator& operator++()`
- `constexpr iterator& operator--() requires bidirectional_range<V>`
- `friend constexpr bool operator==(const iterator&, const iterator&)`
- `friend constexpr bool operator==(const iterator&, default_sentinel_t)`
- `iterator& operator++()`
- `friend bool operator==(const iterator&, default_sentinel_t)`
- `inline constexpr auto __all_legacy = [](auto&& r)`
- `inline constexpr auto iota = [](auto v, auto... bound)`
- `inline constexpr auto repeat = [](auto v, auto... bound)`
- `inline constexpr auto counted = [](auto i, auto n)`
- `inline constexpr auto filter = [](auto&& pred)`
- `inline constexpr auto transform = [](auto&& f)`
- `inline constexpr auto take = [](auto n)`
- `inline constexpr auto take_while = [](auto&& pred)`
- `inline constexpr auto drop = [](auto n)`
- `inline constexpr auto drop_while = [](auto&& pred)`
- `inline constexpr auto join = []()`
- `inline constexpr auto join_with = [](auto p)`
- `inline constexpr auto split = [](auto p)`
- `inline constexpr auto lazy_split = [](auto p)`
- `inline constexpr auto common = []()`
- `inline constexpr auto reverse = []()`
- `inline constexpr auto elements = [](auto i)`
- `inline constexpr auto keys = []()`
- `inline constexpr auto values = []()`
- `inline constexpr auto enumerate = []()`
- `inline constexpr auto zip = [](auto&&... r)`
- `inline constexpr auto zip_transform = [](auto&& f, auto&&... r)`
- `inline constexpr auto adjacent = []()`
- `inline constexpr auto adjacent_transform = [](auto&& f)`
- `inline constexpr auto chunk = [](auto n)`
- `inline constexpr auto chunk_by = [](auto&& pred)`
- `inline constexpr auto slide = [](auto n)`
- `inline constexpr auto stride = [](auto n)`
- `inline constexpr auto cartesian_product = [](auto&&... r)`
- `inline constexpr auto as_const = []()`
- `inline constexpr auto as_rvalue = []()`
- `inline constexpr auto istream = [](auto& s)`

## `<rcu>`

Templates: 2 · non-templates: 5

### Templates

- `void retire(D d = D()) noexcept`
- `void rcu_retire(T* p, D d = D(), rcu_domain& dom = rcu_default_domain())`

### Non-templates

- `void lock() noexcept`
- `void unlock() noexcept`
- `rcu_domain& rcu_default_domain() noexcept`
- `void rcu_synchronize(rcu_domain& dom = rcu_default_domain()) noexcept`
- `void rcu_barrier(rcu_domain& dom = rcu_default_domain()) noexcept`

## `<regex>`

Templates: 100 · non-templates: 0

### Templates

- `static size_t length(const char_type*)`
- `char_type translate_nocase(char_type) const`
- `template<class ForwardIt> string_type transform(ForwardIt, ForwardIt) const`
- `template<class ForwardIt> string_type transform_primary(ForwardIt, ForwardIt) const`
- `template<class ForwardIt> string_type lookup_collatename(ForwardIt, ForwardIt) const`
- `template<class ForwardIt> char_class_type lookup_classname(ForwardIt, ForwardIt, bool icase = false) const`
- `bool isctype(char_type, char_class_type) const`
- `int value(char_type, int radix) const`
- `locale_type imbue(locale_type)`
- `locale_type getloc() const`
- `explicit basic_regex(const CharT*, flag_type = ECMAScript)`
- `basic_regex(const CharT*, size_t, flag_type = ECMAScript)`
- `basic_regex(const basic_regex&)`
- `basic_regex(basic_regex&&) noexcept`
- `basic_regex(const string_type&, flag_type = ECMAScript)`
- `template<class InputIt> basic_regex(InputIt, InputIt, flag_type = ECMAScript)`
- `basic_regex(initializer_list<CharT>, flag_type = ECMAScript)`
- `basic_regex& operator=(const basic_regex&)`
- `basic_regex& operator=(basic_regex&&) noexcept`
- `basic_regex& operator=(const CharT*)`
- `basic_regex& operator=(initializer_list<CharT>)`
- `basic_regex& operator=(const string_type&)`
- `basic_regex& assign(const basic_regex&)`
- `basic_regex& assign(basic_regex&&) noexcept`
- `basic_regex& assign(const CharT*, flag_type = ECMAScript)`
- `basic_regex& assign(const CharT*, size_t, flag_type = ECMAScript)`
- `basic_regex& assign(const string_type&, flag_type = ECMAScript)`
- `template<class InputIt> basic_regex& assign(InputIt, InputIt, flag_type = ECMAScript)`
- `basic_regex& assign(initializer_list<CharT>, flag_type = ECMAScript)`
- `unsigned mark_count() const`
- `flag_type flags() const`
- `locale_type imbue(locale_type)`
- `locale_type getloc() const`
- `void swap(basic_regex&)`
- `difference_type length() const`
- `operator string_type() const`
- `string_type str() const`
- `int compare(const sub_match&) const`
- `int compare(const string_type&) const`
- `int compare(const value_type*) const`
- `bool operator==(const sub_match<BidirIt>&, const sub_match<BidirIt>&)`
- `auto operator<=>(const sub_match<BidirIt>&, const sub_match<BidirIt>&)`
- `bool operator==(const sub_match<BidirIt>&, const basic_string<typename iterator_traits<BidirIt>::value_type, ST, SA>&)`
- `auto operator<=>(const sub_match<BidirIt>&, const basic_string<typename iterator_traits<BidirIt>::value_type, ST, SA>&)`
- `bool operator==(const sub_match<BidirIt>&, const typename iterator_traits<BidirIt>::value_type*)`
- `auto operator<=>(const sub_match<BidirIt>&, const typename iterator_traits<BidirIt>::value_type*)`
- `bool operator==(const sub_match<BidirIt>&, const typename iterator_traits<BidirIt>::value_type&)`
- `auto operator<=>(const sub_match<BidirIt>&, const typename iterator_traits<BidirIt>::value_type&)`
- `bool operator==(const match_results<BidirIt, Allocator>&, const match_results<BidirIt, Allocator>&)`
- `bool ready() const`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `difference_type length(size_type = 0) const`
- `difference_type position(size_type = 0) const`
- `string_type str(size_type = 0) const`
- `const_reference operator[](size_type) const`
- `const_reference prefix() const`
- `const_reference suffix() const`
- `const_iterator begin() const`
- `const_iterator end() const`
- `const_iterator cbegin() const`
- `const_iterator cend() const`
- `template<class OutputIt> OutputIt format(OutputIt, const char_type*, const char_type*, regex_constants::match_flag_type = regex_constants::format_default) const`
- `template<class OutputIt> OutputIt format(OutputIt, const string_type&, regex_constants::match_flag_type = regex_constants::format_default) const`
- `allocator_type get_allocator() const`
- `void swap(match_results&)`
- `bool regex_match(BidirIt, BidirIt, match_results<BidirIt, Allocator>&, const basic_regex<CharT, Traits>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_match(BidirIt, BidirIt, const basic_regex<CharT, Traits>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_match(const CharT*, match_results<const CharT*, Allocator>&, const basic_regex<CharT, Traits>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_match(const basic_string<CharT, STraits, SAlloc>&, match_results<typename basic_string<CharT, STraits, SAlloc>::const_iterator, Alloc>&, const basic_regex<CharT, Traits>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_search(BidirIt, BidirIt, match_results<BidirIt, Allocator>&, const basic_regex<CharT, Traits>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_search(BidirIt first, BidirIt last, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_search(const CharT* s, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_search(const CharT* s, match_results<const CharT*, Alloc>& m, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_search(const basic_string<CharT, STraits, SAlloc>& s, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_search(const basic_string<CharT, STraits, SAlloc>& s, match_results<typename basic_string<CharT, STraits, SAlloc>::const_iterator, Alloc>& m, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `OutputIt regex_replace(OutputIt, BidirIt, BidirIt, const basic_regex<CharT, Traits>&, const basic_string<CharT>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `OutputIt regex_replace(OutputIt, BidirIt, BidirIt, const basic_regex<CharT, Traits>&, const basic_string<CharT, STraits, SAlloc>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `OutputIt regex_replace(OutputIt, BidirIt, BidirIt, const basic_regex<CharT, Traits>&, const CharT*, regex_constants::match_flag_type = regex_constants::match_default)`
- `basic_string<CharT, STraits, SAlloc> regex_replace(const basic_string<CharT, STraits, SAlloc>& s, const basic_regex<CharT, Traits>& re, const basic_string<CharT, STraits2, SAlloc2>& fmt, regex_constants::match_flag_type = regex_constants::match_default)`
- `basic_string<CharT> regex_replace(const CharT* s, const basic_regex<CharT, Traits>& re, const CharT* fmt, regex_constants::match_flag_type = regex_constants::match_default)`
- `basic_string<CharT> regex_replace(const CharT* s, const basic_regex<CharT, Traits>& re, const basic_string<CharT, STraits, SAlloc>& fmt, regex_constants::match_flag_type = regex_constants::match_default)`
- `basic_string<CharT, STraits, SAlloc> regex_replace(const basic_string<CharT, STraits, SAlloc>& s, const basic_regex<CharT, Traits>& re, const CharT* fmt, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_match(const CharT* s, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool regex_match(const basic_string<CharT, STraits, SAlloc>& s, const basic_regex<CharT, Traits>& re, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool operator==(const regex_iterator&) const`
- `const value_type& operator*() const`
- `const value_type* operator->() const`
- `regex_iterator& operator++()`
- `regex_iterator operator++(int)`
- `regex_token_iterator(BidirIt, BidirIt, const regex_type&, int = 0, regex_constants::match_flag_type = regex_constants::match_default)`
- `regex_token_iterator(BidirIt, BidirIt, const regex_type&, const vector<int>&, regex_constants::match_flag_type = regex_constants::match_default)`
- `template<size_t N> regex_token_iterator(BidirIt, BidirIt, const regex_type&, const int (&)[N], regex_constants::match_flag_type = regex_constants::match_default)`
- `regex_token_iterator(BidirIt, BidirIt, const regex_type&, initializer_list<int>, regex_constants::match_flag_type = regex_constants::match_default)`
- `bool operator==(const regex_token_iterator&) const`
- `const value_type& operator*() const`
- `const value_type* operator->() const`
- `regex_token_iterator& operator++()`
- `regex_token_iterator operator++(int)`

## `<scoped_allocator>`

Templates: 14 · non-templates: 0

### Templates

- `template<class OuterA2> scoped_allocator_adaptor(OuterA2&&, const InnerAllocs&...) noexcept`
- `inner_allocator_type& inner_allocator() noexcept`
- `const inner_allocator_type& inner_allocator() const noexcept`
- `outer_allocator_type& outer_allocator() noexcept`
- `const outer_allocator_type& outer_allocator() const noexcept`
- `pointer allocate(size_type n)`
- `pointer allocate(size_type n, const_pointer hint)`
- `void deallocate(pointer p, size_type n)`
- `size_type max_size() const`
- `template<class T, class... Args> void construct(T* p, Args&&... args)`
- `template<class T> void destroy(T* p)`
- `scoped_allocator_adaptor select_on_container_copy_construction() const`
- `template<class OuterA2> scoped_allocator_adaptor(OuterA2&&) noexcept`
- `bool operator==(const scoped_allocator_adaptor<OuterA1, InnerAllocs...>&, const scoped_allocator_adaptor<OuterA2, InnerAllocs...>&) noexcept`

## `<semaphore>`

Templates: 5 · non-templates: 0

### Templates

- `void release(ptrdiff_t update = 1)`
- `void acquire()`
- `bool try_acquire() noexcept`
- `bool try_acquire_for(const chrono::duration<Rep, Period>&)`
- `bool try_acquire_until(const chrono::time_point<Clock, Duration>&)`

## `<set>`

Templates: 88 · non-templates: 3

### Templates

- `explicit set(const Compare&, const Allocator& = Allocator())`
- `template<class InputIt> set(InputIt, InputIt, const Compare& = Compare(), const Allocator& = Allocator())`
- `set(const set&)`
- `set(set&&) noexcept`
- `explicit set(const Allocator&)`
- `set(initializer_list<value_type>, const Compare& = Compare(), const Allocator& = Allocator())`
- `~set()`
- `set& operator=(const set&)`
- `set& operator=(set&&) noexcept`
- `set& operator=(initializer_list<value_type>)`
- `allocator_type get_allocator() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `reverse_iterator rbegin() noexcept`
- `const_reverse_iterator rbegin() const noexcept`
- `reverse_iterator rend() noexcept`
- `const_reverse_iterator rend() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `const_reverse_iterator crbegin() const noexcept`
- `const_reverse_iterator crend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `template<class... Args> pair<iterator, bool> emplace(Args&&...)`
- `template<class... Args> iterator emplace_hint(const_iterator, Args&&...)`
- `pair<iterator, bool> insert(const value_type&)`
- `pair<iterator, bool> insert(value_type&&)`
- `iterator insert(const_iterator, const value_type&)`
- `iterator insert(const_iterator, value_type&&)`
- `template<class InputIt> void insert(InputIt, InputIt)`
- `void insert(initializer_list<value_type>)`
- `iterator erase(iterator)`
- `iterator erase(const_iterator)`
- `size_type erase(const key_type&)`
- `iterator erase(const_iterator, const_iterator)`
- `void swap(set&) noexcept`
- `void clear() noexcept`
- `node_type extract(const_iterator)`
- `node_type extract(const key_type&)`
- `insert_return_type insert(node_type&&)`
- `iterator insert(const_iterator, node_type&&)`
- `template<class Compare2> void merge(set<Key, Compare2, Allocator>&)`
- `template<class Compare2> void merge(set<Key, Compare2, Allocator>&&)`
- `template<class Compare2> void merge(multiset<Key, Compare2, Allocator>&)`
- `template<class Compare2> void merge(multiset<Key, Compare2, Allocator>&&)`
- `key_compare key_comp() const`
- `value_compare value_comp() const`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `iterator lower_bound(const key_type&)`
- `const_iterator lower_bound(const key_type&) const`
- `iterator upper_bound(const key_type&)`
- `const_iterator upper_bound(const key_type&) const`
- `pair<iterator, iterator> equal_range(const key_type&)`
- `pair<const_iterator, const_iterator> equal_range(const key_type&) const`
- `bool operator==(const set<Key, Compare, Allocator>&, const set<Key, Compare, Allocator>&)`
- `auto operator<=>(const set<Key, Compare, Allocator>&, const set<Key, Compare, Allocator>&)`
- `typename set<Key, Compare, Allocator>::size_type erase_if(set<Key, Compare, Allocator>&, Predicate)`
- `explicit multiset(const Compare&, const Allocator& = Allocator())`
- `template<class InputIt> multiset(InputIt, InputIt, const Compare& = Compare(), const Allocator& = Allocator())`
- `multiset(const multiset&)`
- `multiset(multiset&&) noexcept`
- `multiset(initializer_list<value_type>, const Compare& = Compare(), const Allocator& = Allocator())`
- `~multiset()`
- `multiset& operator=(const multiset&)`
- `multiset& operator=(multiset&&) noexcept`
- `iterator begin() noexcept`
- `iterator end() noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `template<class... Args> iterator emplace(Args&&...)`
- `iterator insert(const value_type&)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(multiset&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `bool operator==(const multiset<Key, Compare, Allocator>&, const multiset<Key, Compare, Allocator>&)`
- `auto operator<=>(const multiset<Key, Compare, Allocator>&, const multiset<Key, Compare, Allocator>&)`
- `typename multiset<Key, Compare, Allocator>::size_type erase_if(multiset<Key, Compare, Allocator>&, Predicate)`

### Non-templates

- `allocator_type get_allocator() const`
- `value_type& value() const`
- `void swap(node_type&) noexcept`

## `<shared_mutex>`

Templates: 15 · non-templates: 9

### Templates

- `template<class Rep, class Period> bool try_lock_for(const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> bool try_lock_until(const chrono::time_point<Clock, Duration>&)`
- `void unlock()`
- `void lock_shared()`
- `bool try_lock_shared()`
- `template<class Rep, class Period> bool try_lock_shared_for(const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> bool try_lock_shared_until(const chrono::time_point<Clock, Duration>&)`
- `void unlock_shared()`
- `template<class Clock, class Duration> shared_lock(Mutex&, const chrono::time_point<Clock, Duration>&)`
- `template<class Rep, class Period> shared_lock(Mutex&, const chrono::duration<Rep, Period>&)`
- `shared_lock(shared_lock&&) noexcept`
- `shared_lock& operator=(shared_lock&&) noexcept`
- `template<class Rep, class Period> bool try_lock_for(const chrono::duration<Rep, Period>&)`
- `template<class Clock, class Duration> bool try_lock_until(const chrono::time_point<Clock, Duration>&)`
- `void swap(shared_lock&) noexcept`

### Non-templates

- `void lock()`
- `bool try_lock()`
- `void unlock()`
- `void lock_shared()`
- `bool try_lock_shared()`
- `void unlock_shared()`
- `native_handle_type native_handle()`
- `void lock()`
- `bool try_lock()`

## `<simd>`

Templates: 49 · non-templates: 0

### Templates

- `static constexpr size_t size() noexcept`
- `template<class U> constexpr basic_simd(U&&) noexcept`
- `template<class G> constexpr explicit basic_simd(G&& gen)`
- `template<class U, class Flags> constexpr basic_simd(const U*, Flags)`
- `template<class U, class Flags> constexpr void copy_from(const U*, Flags)`
- `template<class U, class Flags> constexpr void copy_to(U*, Flags) const`
- `constexpr T operator[](size_t) const`
- `constexpr basic_simd& operator++() noexcept`
- `constexpr basic_simd operator++(int) noexcept`
- `constexpr basic_simd& operator--() noexcept`
- `constexpr basic_simd operator--(int) noexcept`
- `constexpr mask_type operator!() const noexcept`
- `constexpr basic_simd operator~() const noexcept`
- `constexpr basic_simd operator+() const noexcept`
- `constexpr basic_simd operator-() const noexcept`
- `static constexpr size_t size() noexcept`
- `constexpr explicit basic_simd_mask(bool) noexcept`
- `constexpr bool operator[](size_t) const`
- `constexpr basic_simd_mask operator!() const noexcept`
- `template<class T, class Abi> constexpr basic_simd<T, Abi> operator OP (const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr basic_simd_mask<T, Abi> operator==(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr basic_simd_mask<T, Abi> operator!=(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr basic_simd_mask<T, Abi> operator<(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr basic_simd_mask<T, Abi> operator>(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr basic_simd_mask<T, Abi> operator<=(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr basic_simd_mask<T, Abi> operator>=(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&)`
- `template<class T, class Abi, class BinaryOp> constexpr T reduce(const basic_simd<T, Abi>&, BinaryOp)`
- `template<class T, class Abi> constexpr T reduce(const basic_simd<T, Abi>&)`
- `template<class T, class Abi> constexpr T hmin(const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> constexpr T hmax(const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> constexpr basic_simd<T, Abi> min(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> constexpr basic_simd<T, Abi> max(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> constexpr basic_simd<T, Abi> abs(const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> constexpr basic_simd<T, Abi> sqrt(const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> NAME(const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> pow(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> atan2(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> hypot(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> fmod(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> remainder(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> fma(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `template<class T, class Abi> basic_simd<T, Abi> copysign(const basic_simd<T, Abi>&, const basic_simd<T, Abi>&) noexcept`
- `constexpr basic_simd<T, Abi> select(const basic_simd_mask<T, Abi>& mask, const basic_simd<T, Abi>& a, const basic_simd<T, Abi>& b) noexcept`
- `constexpr basic_simd_mask<T, Abi> select(const basic_simd_mask<T, Abi>& mask, const basic_simd_mask<T, Abi>& a, const basic_simd_mask<T, Abi>& b) noexcept`
- `where_expression<T, Abi> where(const basic_simd_mask<T, Abi>& mask, basic_simd<T, Abi>& v) noexcept`
- `where_expression<T, Abi> where(const basic_simd_mask<T, Abi>& mask, basic_simd<T, Abi>&& v) noexcept`
- `auto simd_cat(const basic_simd<T, Abis>&...) noexcept`
- `auto split(const basic_simd<T, Abi>&) noexcept`
- `auto split(const basic_simd<T, Abi>&) noexcept`

## `<span>`

Templates: 7 · non-templates: 0

### Templates

- `template<class R> constexpr explicit(Extent != dynamic_extent) span(R&& r)`
- `template<class U, size_t N> constexpr explicit(Extent != dynamic_extent && N == dynamic_extent) span(const span<U, N>& s) noexcept`
- `constexpr reference at(size_type idx) const`
- `template<size_t Offset, size_t Count = dynamic_extent> constexpr auto subspan() const`
- `constexpr span<element_type, dynamic_extent> subspan(size_type offset, size_type count = dynamic_extent) const`
- `as_bytes(span<T, E> s) noexcept`
- `as_writable_bytes(span<T, E> s) noexcept`

## `<spanstream>`

Templates: 18 · non-templates: 0

### Templates

- `basic_spanbuf(basic_spanbuf&&)`
- `basic_spanbuf& operator=(basic_spanbuf&&)`
- `void swap(basic_spanbuf&)`
- `span<CharT> span() const noexcept`
- `void span(std::span<CharT>) noexcept`
- `template<class ROS> explicit basic_ispanstream(ROS&&) : basic_istream<CharT, Traits>(nullptr)`
- `basic_ispanstream(basic_ispanstream&&) : basic_istream<CharT, Traits>(nullptr)`
- `basic_spanbuf<CharT, Traits>* rdbuf() const noexcept`
- `std::span<const CharT> span() const noexcept`
- `void span(std::span<CharT>) noexcept`
- `basic_ospanstream(basic_ospanstream&&) : basic_ostream<CharT, Traits>(nullptr)`
- `basic_spanbuf<CharT, Traits>* rdbuf() const noexcept`
- `std::span<CharT> span() const noexcept`
- `void span(std::span<CharT>) noexcept`
- `basic_spanstream(basic_spanstream&&) : basic_iostream<CharT, Traits>(nullptr)`
- `basic_spanbuf<CharT, Traits>* rdbuf() const noexcept`
- `std::span<CharT> span() const noexcept`
- `void span(std::span<CharT>) noexcept`

## `<sstream>`

Templates: 28 · non-templates: 0

### Templates

- `basic_stringbuf(basic_stringbuf&&)`
- `basic_stringbuf& operator=(basic_stringbuf&&)`
- `void swap(basic_stringbuf&)`
- `basic_string<CharT, Traits, Allocator> str() const`
- `basic_string<CharT, Traits, Allocator> str() &&`
- `void str(const basic_string<CharT, Traits, Allocator>&)`
- `basic_string_view<CharT, Traits> view() const noexcept`
- `basic_istringstream(basic_istringstream&&) : basic_istream<CharT, Traits>(nullptr)`
- `basic_istringstream& operator=(basic_istringstream&&)`
- `void swap(basic_istringstream&)`
- `basic_stringbuf<CharT, Traits, Allocator>* rdbuf() const`
- `basic_string<CharT, Traits, Allocator> str() const`
- `void str(const basic_string<CharT, Traits, Allocator>&)`
- `basic_string_view<CharT, Traits> view() const noexcept`
- `basic_ostringstream(basic_ostringstream&&) : basic_ostream<CharT, Traits>(nullptr)`
- `basic_ostringstream& operator=(basic_ostringstream&&)`
- `void swap(basic_ostringstream&)`
- `basic_stringbuf<CharT, Traits, Allocator>* rdbuf() const`
- `basic_string<CharT, Traits, Allocator> str() const`
- `void str(const basic_string<CharT, Traits, Allocator>&)`
- `basic_string_view<CharT, Traits> view() const noexcept`
- `basic_stringstream(basic_stringstream&&) : basic_iostream<CharT, Traits>(nullptr)`
- `basic_stringstream& operator=(basic_stringstream&&)`
- `void swap(basic_stringstream&)`
- `basic_stringbuf<CharT, Traits, Allocator>* rdbuf() const`
- `basic_string<CharT, Traits, Allocator> str() const`
- `void str(const basic_string<CharT, Traits, Allocator>&)`
- `basic_string_view<CharT, Traits> view() const noexcept`

## `<stack>`

Templates: 18 · non-templates: 0

### Templates

- `template<class InputIt> stack(InputIt, InputIt)`
- `template<class Alloc> explicit stack(const Alloc&)`
- `template<class Alloc> stack(const Container&, const Alloc&)`
- `template<class Alloc> stack(Container&&, const Alloc&)`
- `template<class Alloc> stack(const stack&, const Alloc&)`
- `template<class Alloc> stack(stack&&, const Alloc&)`
- `[[nodiscard]] bool empty() const`
- `size_type size() const`
- `reference top()`
- `const_reference top() const`
- `void push(const value_type&)`
- `void push(value_type&&)`
- `template<class... Args> decltype(auto) emplace(Args&&...)`
- `template<class R> void push_range(R&&)`
- `void pop()`
- `void swap(stack&) noexcept`
- `bool operator==(const stack<T, Container>&, const stack<T, Container>&)`
- `auto operator<=>(const stack<T, Container>&, const stack<T, Container>&)`

## `<stacktrace>`

Templates: 28 · non-templates: 5

### Templates

- `static basic_stacktrace current(const allocator_type& = allocator_type()) noexcept`
- `static basic_stacktrace current(size_type skip, const allocator_type& = allocator_type()) noexcept`
- `static basic_stacktrace current(size_type skip, size_type max_depth, const allocator_type& = allocator_type()) noexcept`
- `allocator_type get_allocator() const noexcept`
- `const_iterator begin() const noexcept`
- `const_iterator end() const noexcept`
- `const_reverse_iterator rbegin() const noexcept`
- `const_reverse_iterator rend() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `const_reverse_iterator crbegin() const noexcept`
- `const_reverse_iterator crend() const noexcept`
- `bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `const_reference operator[](size_type) const`
- `const_reference at(size_type) const`
- `void swap(basic_stacktrace&) noexcept`
- `friend bool operator==(const basic_stacktrace& lhs, const basic_stacktrace<Allocator2>& rhs) noexcept`
- `friend strong_ordering operator<=>(const basic_stacktrace& lhs, const basic_stacktrace<Allocator2>& rhs) noexcept`
- `void swap(basic_stacktrace<Allocator>& a, basic_stacktrace<Allocator>& b) noexcept`
- `string to_string(const basic_stacktrace<Allocator>& st)`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const stacktrace_entry&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const basic_stacktrace<Allocator>&, FormatContext&) const`
- `template<> struct hash<stacktrace_entry> { size_t operator()(const stacktrace_entry& f) const noexcept { throw 0; } };`
- `template<class Allocator> struct hash<basic_stacktrace<Allocator>> { size_t operator()(const basic_stacktrace<Allocator>& s) const noexcept { throw 0; } };`

### Non-templates

- `string description() const`
- `string source_file() const`
- `uint_least32_t source_line() const`
- `friend constexpr strong_ordering operator<=>(const stacktrace_entry&, const stacktrace_entry&) noexcept`
- `string to_string(const stacktrace_entry& f)`

## `<stop_token>`

Templates: 6 · non-templates: 5

### Templates

- `void swap(stop_token&) noexcept`
- `[[nodiscard]] bool stop_requested() const noexcept`
- `[[nodiscard]] bool stop_possible() const noexcept`
- `template<class C> explicit stop_callback(const stop_token&, C&&) noexcept(is_nothrow_constructible_v<Callback, C>)`
- `template<class C> explicit stop_callback(stop_token&&, C&&) noexcept(is_nothrow_constructible_v<Callback, C>)`
- `~stop_callback()`

### Non-templates

- `void swap(stop_source&) noexcept`
- `[[nodiscard]] stop_token get_token() const noexcept`
- `[[nodiscard]] bool stop_possible() const noexcept`
- `[[nodiscard]] bool stop_requested() const noexcept`
- `bool request_stop() noexcept`

## `<streambuf>`

Templates: 35 · non-templates: 0

### Templates

- `basic_streambuf* pubsetbuf(char_type*, streamsize)`
- `pos_type pubseekoff(off_type, ios_base::seekdir, ios_base::openmode = ios_base::in | ios_base::out)`
- `pos_type pubseekpos(pos_type, ios_base::openmode = ios_base::in | ios_base::out)`
- `int pubsync()`
- `streamsize in_avail()`
- `int_type snextc()`
- `int_type sbumpc()`
- `int_type sgetc()`
- `streamsize sgetn(char_type*, streamsize)`
- `int_type sputbackc(char_type)`
- `int_type sungetc()`
- `int_type sputc(char_type)`
- `streamsize sputn(const char_type*, streamsize)`
- `void swap(basic_streambuf&)`
- `char_type* eback() const`
- `char_type* gptr() const`
- `char_type* egptr() const`
- `void gbump(int)`
- `void setg(char_type*, char_type*, char_type*)`
- `char_type* pbase() const`
- `char_type* pptr() const`
- `char_type* epptr() const`
- `void pbump(int)`
- `void setp(char_type*, char_type*)`
- `virtual basic_streambuf* setbuf(char_type*, streamsize)`
- `virtual pos_type seekoff(off_type, ios_base::seekdir, ios_base::openmode = ios_base::in | ios_base::out)`
- `virtual pos_type seekpos(pos_type, ios_base::openmode = ios_base::in | ios_base::out)`
- `virtual int sync()`
- `virtual streamsize showmanyc()`
- `virtual streamsize xsgetn(char_type*, streamsize)`
- `virtual int_type underflow()`
- `virtual int_type uflow()`
- `virtual int_type pbackfail(int_type = Traits::eof())`
- `virtual streamsize xsputn(const char_type*, streamsize)`
- `virtual int_type overflow(int_type = Traits::eof())`

## `<string>`

Templates: 226 · non-templates: 34

### Templates

- `static char_type* assign(char_type* p, size_t n, char_type c)`
- `static constexpr int compare(const char_type* s1, const char_type* s2, size_t n)`
- `static constexpr size_t length(const char_type* s)`
- `static constexpr const char_type* find(const char_type* s, size_t n, const char_type& a)`
- `static char_type* move(char_type* s1, const char_type* s2, size_t n)`
- `static char_type* copy(char_type* s1, const char_type* s2, size_t n)`
- `static constexpr int_type not_eof(int_type c) noexcept`
- `static char_type* assign(char_type* p, size_t n, char_type c)`
- `static constexpr int compare(const char_type*, const char_type*, size_t)`
- `static constexpr size_t length(const char_type*)`
- `static constexpr const char_type* find(const char_type*, size_t, const char_type&)`
- `static char_type* move(char_type*, const char_type*, size_t)`
- `static char_type* copy(char_type*, const char_type*, size_t)`
- `static char_type* assign(char_type*, size_t, char_type)`
- `static constexpr int compare(const char_type*, const char_type*, size_t)`
- `static constexpr size_t length(const char_type*)`
- `static constexpr const char_type* find(const char_type*, size_t, const char_type&)`
- `static char_type* move(char_type*, const char_type*, size_t)`
- `static char_type* copy(char_type*, const char_type*, size_t)`
- `static char_type* assign(char_type*, size_t, char_type)`
- `static constexpr int compare(const char_type*, const char_type*, size_t)`
- `static constexpr size_t length(const char_type*)`
- `static constexpr const char_type* find(const char_type*, size_t, const char_type&)`
- `static char_type* move(char_type*, const char_type*, size_t)`
- `static char_type* copy(char_type*, const char_type*, size_t)`
- `static char_type* assign(char_type*, size_t, char_type)`
- `static constexpr int compare(const char_type*, const char_type*, size_t)`
- `static constexpr size_t length(const char_type*)`
- `static constexpr const char_type* find(const char_type*, size_t, const char_type&)`
- `static char_type* move(char_type*, const char_type*, size_t)`
- `static char_type* copy(char_type*, const char_type*, size_t)`
- `static char_type* assign(char_type*, size_t, char_type)`
- `static constexpr int compare(const char_type*, const char_type*, size_t)`
- `static constexpr size_t length(const char_type*)`
- `static constexpr const char_type* find(const char_type*, size_t, const char_type&)`
- `static char_type* move(char_type*, const char_type*, size_t)`
- `static char_type* copy(char_type*, const char_type*, size_t)`
- `constexpr explicit basic_string(const Allocator&) noexcept`
- `constexpr basic_string(const basic_string&)`
- `constexpr basic_string(basic_string&&) noexcept`
- `constexpr basic_string(const basic_string&, size_type, const Allocator& = Allocator())`
- `constexpr basic_string(const basic_string&, size_type, size_type, const Allocator& = Allocator())`
- `constexpr basic_string(basic_string&&, size_type, const Allocator& = Allocator())`
- `constexpr basic_string(basic_string&&, size_type, size_type, const Allocator& = Allocator())`
- `constexpr basic_string(const CharT* s, size_type n, const Allocator& = Allocator())`
- `constexpr basic_string(const CharT* s, const Allocator& = Allocator())`
- `constexpr basic_string(size_type n, CharT c, const Allocator& = Allocator())`
- `template<class InputIt> constexpr basic_string(InputIt, InputIt, const Allocator& = Allocator())`
- `constexpr basic_string(initializer_list<CharT>, const Allocator& = Allocator())`
- `template<class T> constexpr explicit basic_string(const T&, size_type, size_type, const Allocator& = Allocator())`
- `template<class T> constexpr explicit basic_string(const T&, const Allocator& = Allocator())`
- `constexpr ~basic_string()`
- `constexpr basic_string& operator=(const basic_string&)`
- `constexpr basic_string& operator=(basic_string&&) noexcept`
- `constexpr basic_string& operator=(const CharT* s)`
- `constexpr basic_string& operator=(CharT c)`
- `constexpr basic_string& operator=(initializer_list<CharT>)`
- `template<class T> constexpr basic_string& operator=(const T&)`
- `constexpr iterator begin() noexcept`
- `constexpr const_iterator begin() const noexcept`
- `constexpr iterator end() noexcept`
- `constexpr const_iterator end() const noexcept`
- `constexpr reverse_iterator rbegin() noexcept`
- `constexpr const_reverse_iterator rbegin() const noexcept`
- `constexpr reverse_iterator rend() noexcept`
- `constexpr const_reverse_iterator rend() const noexcept`
- `constexpr const_iterator cbegin() const noexcept`
- `constexpr const_iterator cend() const noexcept`
- `constexpr const_reverse_iterator crbegin() const noexcept`
- `constexpr const_reverse_iterator crend() const noexcept`
- `constexpr size_type size() const noexcept`
- `constexpr size_type length() const noexcept`
- `constexpr size_type max_size() const noexcept`
- `constexpr void resize(size_type)`
- `constexpr void resize(size_type, CharT)`
- `template<class Operation> constexpr void resize_and_overwrite(size_type n, Operation op)`
- `constexpr size_type capacity() const noexcept`
- `constexpr void reserve(size_type res_arg)`
- `constexpr void shrink_to_fit()`
- `constexpr void clear() noexcept`
- `[[nodiscard]] constexpr bool empty() const noexcept`
- `constexpr const_reference operator[](size_type) const`
- `constexpr reference operator[](size_type)`
- `constexpr const_reference at(size_type) const`
- `constexpr reference at(size_type)`
- `constexpr const CharT& front() const`
- `constexpr CharT& front()`
- `constexpr const CharT& back() const`
- `constexpr CharT& back()`
- `constexpr basic_string& operator+=(const basic_string&)`
- `constexpr basic_string& operator+=(const CharT*)`
- `constexpr basic_string& operator+=(CharT)`
- `constexpr basic_string& operator+=(initializer_list<CharT>)`
- `template<class T> constexpr basic_string& operator+=(const T&)`
- `constexpr basic_string& append(const basic_string&)`
- `constexpr basic_string& append(const basic_string&, size_type, size_type = npos)`
- `constexpr basic_string& append(const CharT*, size_type)`
- `constexpr basic_string& append(const CharT*)`
- `constexpr basic_string& append(size_type, CharT)`
- `template<class InputIt> constexpr basic_string& append(InputIt, InputIt)`
- `constexpr basic_string& append(initializer_list<CharT>)`
- `constexpr void push_back(CharT)`
- `constexpr basic_string& assign(const basic_string&)`
- `constexpr basic_string& assign(basic_string&&) noexcept`
- `constexpr basic_string& assign(const basic_string&, size_type, size_type = npos)`
- `constexpr basic_string& assign(const CharT*, size_type)`
- `constexpr basic_string& assign(const CharT*)`
- `constexpr basic_string& assign(size_type, CharT)`
- `template<class InputIt> constexpr basic_string& assign(InputIt, InputIt)`
- `constexpr basic_string& assign(initializer_list<CharT>)`
- `constexpr basic_string& insert(size_type, const basic_string&)`
- `constexpr basic_string& insert(size_type, const basic_string&, size_type, size_type = npos)`
- `constexpr basic_string& insert(size_type, const CharT*, size_type)`
- `constexpr basic_string& insert(size_type, const CharT*)`
- `constexpr basic_string& insert(size_type, size_type, CharT)`
- `constexpr iterator insert(const_iterator, CharT)`
- `constexpr iterator insert(const_iterator, size_type, CharT)`
- `template<class InputIt> constexpr iterator insert(const_iterator, InputIt, InputIt)`
- `constexpr iterator insert(const_iterator, initializer_list<CharT>)`
- `constexpr basic_string& erase(size_type = 0, size_type = npos)`
- `constexpr iterator erase(const_iterator)`
- `constexpr iterator erase(const_iterator, const_iterator)`
- `constexpr void pop_back()`
- `constexpr basic_string& replace(size_type, size_type, const basic_string&)`
- `constexpr basic_string& replace(size_type, size_type, const basic_string&, size_type, size_type = npos)`
- `constexpr basic_string& replace(size_type, size_type, const CharT*, size_type)`
- `constexpr basic_string& replace(size_type, size_type, const CharT*)`
- `constexpr basic_string& replace(size_type, size_type, size_type, CharT)`
- `constexpr basic_string& replace(const_iterator, const_iterator, const basic_string&)`
- `constexpr basic_string& replace(const_iterator, const_iterator, const CharT*, size_type)`
- `constexpr basic_string& replace(const_iterator, const_iterator, const CharT*)`
- `constexpr basic_string& replace(const_iterator, const_iterator, size_type, CharT)`
- `template<class InputIt> constexpr basic_string& replace(const_iterator, const_iterator, InputIt, InputIt)`
- `constexpr basic_string& replace(const_iterator, const_iterator, initializer_list<CharT>)`
- `constexpr size_type copy(CharT*, size_type, size_type = 0) const`
- `constexpr void swap(basic_string&) noexcept`
- `constexpr const CharT* c_str() const noexcept`
- `constexpr const CharT* data() const noexcept`
- `constexpr CharT* data() noexcept`
- `constexpr allocator_type get_allocator() const noexcept`
- `constexpr size_type find(const basic_string&, size_type = 0) const noexcept`
- `constexpr size_type find(const CharT*, size_type, size_type) const`
- `constexpr size_type find(const CharT*, size_type = 0) const`
- `constexpr size_type find(CharT, size_type = 0) const noexcept`
- `constexpr size_type rfind(const basic_string&, size_type = npos) const noexcept`
- `constexpr size_type rfind(const CharT*, size_type, size_type) const`
- `constexpr size_type rfind(const CharT*, size_type = npos) const`
- `constexpr size_type rfind(CharT, size_type = npos) const noexcept`
- `constexpr size_type find_first_of(const basic_string&, size_type = 0) const noexcept`
- `constexpr size_type find_first_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_first_of(const CharT*, size_type = 0) const`
- `constexpr size_type find_first_of(CharT, size_type = 0) const noexcept`
- `constexpr size_type find_last_of(const basic_string&, size_type = npos) const noexcept`
- `constexpr size_type find_last_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_last_of(const CharT*, size_type = npos) const`
- `constexpr size_type find_last_of(CharT, size_type = npos) const noexcept`
- `constexpr size_type find_first_not_of(const basic_string&, size_type = 0) const noexcept`
- `constexpr size_type find_first_not_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_first_not_of(const CharT*, size_type = 0) const`
- `constexpr size_type find_first_not_of(CharT, size_type = 0) const noexcept`
- `constexpr size_type find_last_not_of(const basic_string&, size_type = npos) const noexcept`
- `constexpr size_type find_last_not_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_last_not_of(const CharT*, size_type = npos) const`
- `constexpr size_type find_last_not_of(CharT, size_type = npos) const noexcept`
- `constexpr basic_string substr(size_type = 0, size_type = npos) const &`
- `constexpr basic_string substr(size_type = 0, size_type = npos) &&`
- `constexpr int compare(const basic_string&) const noexcept`
- `constexpr int compare(size_type, size_type, const basic_string&) const`
- `constexpr int compare(size_type, size_type, const basic_string&, size_type, size_type = npos) const`
- `constexpr int compare(const CharT*) const`
- `constexpr int compare(size_type, size_type, const CharT*) const`
- `constexpr int compare(size_type, size_type, const CharT*, size_type) const`
- `constexpr bool starts_with(CharT c) const noexcept`
- `constexpr bool starts_with(const CharT* s) const`
- `constexpr bool ends_with(CharT c) const noexcept`
- `constexpr bool ends_with(const CharT* s) const`
- `constexpr bool contains(CharT c) const noexcept`
- `constexpr bool contains(const CharT* s) const`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(const basic_string<CharT, Traits, Allocator>&, const basic_string<CharT, Traits, Allocator>&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(basic_string<CharT, Traits, Allocator>&&, const basic_string<CharT, Traits, Allocator>&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(const basic_string<CharT, Traits, Allocator>&, basic_string<CharT, Traits, Allocator>&&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(basic_string<CharT, Traits, Allocator>&&, basic_string<CharT, Traits, Allocator>&&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(const CharT*, const basic_string<CharT, Traits, Allocator>&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(CharT, const basic_string<CharT, Traits, Allocator>&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(const basic_string<CharT, Traits, Allocator>&, const CharT*)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(const basic_string<CharT, Traits, Allocator>&, CharT)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(basic_string<CharT, Traits, Allocator>&&, const CharT*)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(const CharT*, basic_string<CharT, Traits, Allocator>&&)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(basic_string<CharT, Traits, Allocator>&&, CharT)`
- `constexpr basic_string<CharT, Traits, Allocator> operator+(CharT, basic_string<CharT, Traits, Allocator>&&)`
- `constexpr bool operator==(const basic_string<CharT, Traits, Allocator>&, const basic_string<CharT, Traits, Allocator>&) noexcept`
- `constexpr auto operator<=>(const basic_string<CharT, Traits, Allocator>&, const basic_string<CharT, Traits, Allocator>&) noexcept`
- `constexpr bool operator==(const basic_string<CharT, Traits, Allocator>&, const CharT*)`
- `constexpr auto operator<=>(const basic_string<CharT, Traits, Allocator>&, const CharT*)`
- `constexpr typename basic_string<CharT, Traits, Allocator>::size_type erase(basic_string<CharT, Traits, Allocator>&, const U&)`
- `constexpr typename basic_string<CharT, Traits, Allocator>::size_type erase_if(basic_string<CharT, Traits, Allocator>&, Predicate)`
- `template<> struct hash<string> { size_t operator()(const string&) const noexcept { throw 0; } };`
- `template<> struct hash<u8string> { size_t operator()(const u8string&) const noexcept { throw 0; } };`
- `template<> struct hash<u16string> { size_t operator()(const u16string&) const noexcept { throw 0; } };`
- `template<> struct hash<u32string> { size_t operator()(const u32string&) const noexcept { throw 0; } };`
- `template<> struct hash<wstring> { size_t operator()(const wstring&) const noexcept { throw 0; } };`
- `inline string operator""s(const char* str, size_t len)`
- `inline u8string operator""s(const char8_t* str, size_t len)`
- `inline u16string operator""s(const char16_t* str, size_t len)`
- `inline u32string operator""s(const char32_t* str, size_t len)`
- `inline wstring operator""s(const wchar_t* str, size_t len)`
- `constexpr basic_fixed_string(const CharT (&str)[N + 1]) noexcept`
- `constexpr const_reference operator[](size_type) const noexcept`
- `constexpr reference operator[](size_type) noexcept`
- `constexpr const_reference at(size_type) const`
- `constexpr reference at(size_type)`
- `constexpr const_reference front() const noexcept`
- `constexpr reference front() noexcept`
- `constexpr const_reference back() const noexcept`
- `constexpr reference back() noexcept`
- `constexpr reverse_iterator rbegin() noexcept`
- `constexpr const_reverse_iterator rbegin() const noexcept`
- `constexpr reverse_iterator rend() noexcept`
- `constexpr const_reverse_iterator rend() const noexcept`
- `constexpr const_reverse_iterator crbegin() const noexcept`
- `constexpr const_reverse_iterator crend() const noexcept`
- `constexpr operator basic_string_view<CharT>() const noexcept`
- `friend constexpr basic_fixed_string<CharT, N + M> operator+(const basic_fixed_string& a, const basic_fixed_string<CharT, M>& b)`
- `template<size_t M> friend constexpr bool operator==(const basic_fixed_string&, const basic_fixed_string<CharT, M>&)`
- `friend constexpr auto operator<=>(const basic_fixed_string&, const basic_fixed_string&)`
- `size_t operator()(const basic_fixed_string<CharT, N>&) const noexcept`

### Non-templates

- `int stoi(const string& s, size_t* pos = nullptr, int base = 10)`
- `long stol(const string& s, size_t* pos = nullptr, int base = 10)`
- `unsigned long stoul(const string& s, size_t* pos = nullptr, int base = 10)`
- `long long stoll(const string& s, size_t* pos = nullptr, int base = 10)`
- `unsigned long long stoull(const string& s, size_t* pos = nullptr, int base = 10)`
- `float stof(const string& s, size_t* pos = nullptr)`
- `double stod(const string& s, size_t* pos = nullptr)`
- `long double stold(const string& s, size_t* pos = nullptr)`
- `string to_string(int)`
- `string to_string(long)`
- `string to_string(long long)`
- `string to_string(unsigned)`
- `string to_string(unsigned long)`
- `string to_string(unsigned long long)`
- `string to_string(float)`
- `string to_string(double)`
- `string to_string(long double)`
- `int stoi(const wstring& s, size_t* pos = nullptr, int base = 10)`
- `long stol(const wstring& s, size_t* pos = nullptr, int base = 10)`
- `unsigned long stoul(const wstring& s, size_t* pos = nullptr, int base = 10)`
- `long long stoll(const wstring& s, size_t* pos = nullptr, int base = 10)`
- `unsigned long long stoull(const wstring& s, size_t* pos = nullptr, int base = 10)`
- `float stof(const wstring& s, size_t* pos = nullptr)`
- `double stod(const wstring& s, size_t* pos = nullptr)`
- `long double stold(const wstring& s, size_t* pos = nullptr)`
- `wstring to_wstring(int)`
- `wstring to_wstring(long)`
- `wstring to_wstring(long long)`
- `wstring to_wstring(unsigned)`
- `wstring to_wstring(unsigned long)`
- `wstring to_wstring(unsigned long long)`
- `wstring to_wstring(float)`
- `wstring to_wstring(double)`
- `wstring to_wstring(long double)`

## `<string_view>`

Templates: 51 · non-templates: 0

### Templates

- `template<class R> constexpr explicit basic_string_view(R&& r)`
- `constexpr size_type max_size() const noexcept`
- `constexpr const_reference at(size_type pos) const`
- `constexpr size_type copy(CharT* s, size_type n, size_type pos = 0) const`
- `constexpr basic_string_view substr(size_type pos = 0, size_type n = npos) const`
- `constexpr int compare(basic_string_view s) const noexcept`
- `constexpr int compare(size_type, size_type, basic_string_view) const`
- `constexpr int compare(size_type, size_type, basic_string_view, size_type, size_type) const`
- `constexpr int compare(const CharT*) const`
- `constexpr int compare(size_type, size_type, const CharT*) const`
- `constexpr int compare(size_type, size_type, const CharT*, size_type) const`
- `constexpr bool starts_with(basic_string_view) const noexcept`
- `constexpr bool starts_with(CharT) const noexcept`
- `constexpr bool starts_with(const CharT*) const`
- `constexpr bool ends_with(basic_string_view) const noexcept`
- `constexpr bool ends_with(CharT) const noexcept`
- `constexpr bool ends_with(const CharT*) const`
- `constexpr bool contains(basic_string_view) const noexcept`
- `constexpr bool contains(CharT) const noexcept`
- `constexpr bool contains(const CharT*) const`
- `constexpr size_type find(basic_string_view, size_type = 0) const noexcept`
- `constexpr size_type find(CharT, size_type = 0) const noexcept`
- `constexpr size_type find(const CharT*, size_type, size_type) const`
- `constexpr size_type find(const CharT*, size_type = 0) const`
- `constexpr size_type rfind(basic_string_view, size_type = npos) const noexcept`
- `constexpr size_type rfind(CharT, size_type = npos) const noexcept`
- `constexpr size_type rfind(const CharT*, size_type, size_type) const`
- `constexpr size_type rfind(const CharT*, size_type = npos) const`
- `constexpr size_type find_first_of(basic_string_view, size_type = 0) const noexcept`
- `constexpr size_type find_first_of(CharT, size_type = 0) const noexcept`
- `constexpr size_type find_first_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_first_of(const CharT*, size_type = 0) const`
- `constexpr size_type find_last_of(basic_string_view, size_type = npos) const noexcept`
- `constexpr size_type find_last_of(CharT, size_type = npos) const noexcept`
- `constexpr size_type find_last_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_last_of(const CharT*, size_type = npos) const`
- `constexpr size_type find_first_not_of(basic_string_view, size_type = 0) const noexcept`
- `constexpr size_type find_first_not_of(CharT, size_type = 0) const noexcept`
- `constexpr size_type find_first_not_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_first_not_of(const CharT*, size_type = 0) const`
- `constexpr size_type find_last_not_of(basic_string_view, size_type = npos) const noexcept`
- `constexpr size_type find_last_not_of(CharT, size_type = npos) const noexcept`
- `constexpr size_type find_last_not_of(const CharT*, size_type, size_type) const`
- `constexpr size_type find_last_not_of(const CharT*, size_type = npos) const`
- `constexpr bool operator==(basic_string_view<CharT, Traits>, basic_string_view<CharT, Traits>) noexcept`
- `constexpr auto operator<=>(basic_string_view<CharT, Traits>, basic_string_view<CharT, Traits>) noexcept`
- `template<> struct hash<string_view> { size_t operator()(string_view) const noexcept { throw 0; } };`
- `template<> struct hash<u8string_view> { size_t operator()(u8string_view) const noexcept { throw 0; } };`
- `template<> struct hash<u16string_view> { size_t operator()(u16string_view) const noexcept { throw 0; } };`
- `template<> struct hash<u32string_view> { size_t operator()(u32string_view) const noexcept { throw 0; } };`
- `template<> struct hash<wstring_view> { size_t operator()(wstring_view) const noexcept { throw 0; } };`

## `<strstream>`

Templates: 0 · non-templates: 13

### Non-templates

- `void freeze(bool freezefl = true)`
- `char* str()`
- `int pcount() const`
- `strstreambuf* rdbuf() const`
- `char* str()`
- `strstreambuf* rdbuf() const`
- `void freeze(bool = true)`
- `char* str()`
- `int pcount() const`
- `strstreambuf* rdbuf() const`
- `void freeze(bool = true)`
- `int pcount() const`
- `char* str()`

## `<syncstream>`

Templates: 13 · non-templates: 0

### Templates

- `basic_syncbuf(basic_syncbuf&&)`
- `basic_syncbuf& operator=(basic_syncbuf&&)`
- `void swap(basic_syncbuf&)`
- `bool emit()`
- `streambuf_type* get_wrapped() const noexcept`
- `allocator_type get_allocator() const noexcept`
- `void set_emit_on_sync(bool) noexcept`
- `void swap(basic_syncbuf<CharT, Traits, Allocator>&, basic_syncbuf<CharT, Traits, Allocator>&)`
- `basic_osyncstream(basic_osyncstream&&) : basic_ostream<CharT, Traits>(nullptr)`
- `basic_osyncstream& operator=(basic_osyncstream&&)`
- `syncbuf_type* rdbuf() const noexcept`
- `streambuf_type* get_wrapped() const noexcept`
- `void emit()`

## `<system_error>`

Templates: 11 · non-templates: 11

### Templates

- `auto operator<=>(const error_category& rhs) const noexcept`
- `error_code(ErrorCodeEnum e) noexcept`
- `error_code& operator=(ErrorCodeEnum e) noexcept`
- `error_condition(ErrorConditionEnum e) noexcept`
- `error_condition& operator=(ErrorConditionEnum e) noexcept`
- `template<> struct hash<error_code> { size_t operator()(const error_code& ec) const noexcept { throw 0; } };`
- `template<> struct hash<error_condition> { size_t operator()(const error_condition& ec) const noexcept { throw 0; } };`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const error_code&, FormatContext&) const`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const error_condition&, FormatContext&) const`

### Non-templates

- `const error_category& generic_category() noexcept`
- `const error_category& system_category() noexcept`
- `string message() const`
- `string message() const`
- `bool operator==(const error_code& lhs, const error_code& rhs) noexcept`
- `bool operator==(const error_code& lhs, const error_condition& rhs) noexcept`
- `bool operator==(const error_condition& lhs, const error_condition& rhs) noexcept`
- `auto operator<=>(const error_code& lhs, const error_code& rhs) noexcept`
- `auto operator<=>(const error_condition& lhs, const error_condition& rhs) noexcept`
- `error_code make_error_code(errc e) noexcept`
- `error_condition make_error_condition(errc e) noexcept`

## `<text_encoding>`

Templates: 3 · non-templates: 16

### Templates

- `template<id ID> static bool environment_is()`
- `friend constexpr bool operator==(const text_encoding& a, const text_encoding& b) noexcept`
- `friend constexpr bool operator==(const text_encoding& a, id b) noexcept`

### Non-templates

- `constexpr explicit text_encoding(string_view name)`
- `constexpr text_encoding(id i) noexcept`
- `constexpr const char* operator*() const noexcept`
- `constexpr iterator& operator++() noexcept`
- `constexpr iterator operator++(int) noexcept`
- `constexpr iterator& operator--() noexcept`
- `constexpr iterator operator--(int) noexcept`
- `constexpr iterator begin() const noexcept`
- `constexpr iterator end() const noexcept`
- `constexpr bool empty() const noexcept`
- `constexpr size_t size() const noexcept`
- `constexpr id mib() const noexcept`
- `constexpr const char* name() const noexcept`
- `constexpr aliases_view aliases() const noexcept`
- `static consteval text_encoding literal() noexcept`
- `static text_encoding environment()`

## `<thread>`

Templates: 11 · non-templates: 22

### Templates

- `template<class F, class... Args> explicit thread(F&& f, Args&&... args)`
- `~thread()`
- `thread(thread&&) noexcept`
- `void sleep_until(const chrono::time_point<Clock, Duration>&)`
- `void sleep_for(const chrono::duration<Rep, Period>&)`
- `template<class F, class... Args> explicit jthread(F&& f, Args&&... args)`
- `~jthread()`
- `jthread(jthread&&) noexcept`
- `template<> struct hash<thread::id> { size_t operator()(thread::id id) const noexcept { throw 0; } };`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(thread::id, FormatContext&) const`

### Non-templates

- `friend strong_ordering operator<=>(id x, id y) noexcept`
- `thread& operator=(thread&&) noexcept`
- `void swap(thread&) noexcept`
- `bool joinable() const noexcept`
- `void join()`
- `void detach()`
- `id get_id() const noexcept`
- `native_handle_type native_handle()`
- `static unsigned int hardware_concurrency() noexcept`
- `thread::id get_id() noexcept`
- `void yield() noexcept`
- `jthread& operator=(jthread&&) noexcept`
- `void swap(jthread&) noexcept`
- `[[nodiscard]] bool joinable() const noexcept`
- `void join()`
- `void detach()`
- `[[nodiscard]] id get_id() const noexcept`
- `[[nodiscard]] native_handle_type native_handle()`
- `[[nodiscard]] stop_source get_stop_source() noexcept`
- `[[nodiscard]] stop_token get_stop_token() const noexcept`
- `bool request_stop() noexcept`
- `static unsigned int hardware_concurrency() noexcept`

## `<tuple>`

Templates: 41 · non-templates: 0

### Templates

- `constexpr tuple()`
- `constexpr explicit tuple(const Types&...)`
- `constexpr explicit tuple(UTypes&&...)`
- `constexpr tuple(const tuple<UTypes...>&)`
- `constexpr tuple(tuple<UTypes...>&&)`
- `constexpr tuple(const pair<U1, U2>&)`
- `constexpr tuple(pair<U1, U2>&&)`
- `template<class Alloc> constexpr tuple(allocator_arg_t, const Alloc&)`
- `template<class Alloc> constexpr tuple(allocator_arg_t, const Alloc&, const Types&...)`
- `constexpr tuple(allocator_arg_t, const Alloc&, UTypes&&...)`
- `constexpr tuple(allocator_arg_t, const Alloc&, const tuple&)`
- `constexpr tuple(allocator_arg_t, const Alloc&, tuple&&)`
- `constexpr tuple(allocator_arg_t, const Alloc&, const tuple<UTypes...>&)`
- `constexpr tuple(allocator_arg_t, const Alloc&, tuple<UTypes...>&&)`
- `constexpr tuple(allocator_arg_t, const Alloc&, const pair<U1, U2>&)`
- `constexpr tuple(allocator_arg_t, const Alloc&, pair<U1, U2>&&)`
- `tuple& operator=(const tuple&)`
- `tuple& operator=(tuple&&) noexcept`
- `constexpr const tuple& operator=(const tuple&) const`
- `constexpr const tuple& operator=(tuple&&) const`
- `template<class... UTypes> constexpr tuple& operator=(const tuple<UTypes...>&)`
- `template<class... UTypes> constexpr tuple& operator=(tuple<UTypes...>&&)`
- `template<class U1, class U2> constexpr tuple& operator=(const pair<U1, U2>&)`
- `template<class U1, class U2> constexpr tuple& operator=(pair<U1, U2>&&)`
- `constexpr void swap(tuple&) noexcept`
- `constexpr tuple<typename decay<Types>::type...> make_tuple(Types&&... args)`
- `constexpr tuple<Types&...> tie(Types&... args) noexcept`
- `constexpr tuple<Types&&...> forward_as_tuple(Types&&... args) noexcept`
- `constexpr auto tuple_cat(Tuples&&... args)`
- `constexpr typename tuple_element<I, tuple<Types...>>::type& get(tuple<Types...>& t) noexcept`
- `constexpr const typename tuple_element<I, tuple<Types...>>::type& get(const tuple<Types...>& t) noexcept`
- `constexpr typename tuple_element<I, tuple<Types...>>::type&& get(tuple<Types...>&& t) noexcept`
- `constexpr const typename tuple_element<I, tuple<Types...>>::type&& get(const tuple<Types...>&& t) noexcept`
- `template<class T, class... Types> constexpr T& get(tuple<Types...>& t) noexcept`
- `template<class T, class... Types> constexpr const T& get(const tuple<Types...>& t) noexcept`
- `template<class T, class... Types> constexpr T&& get(tuple<Types...>&& t) noexcept`
- `template<class T, class... Types> constexpr const T&& get(const tuple<Types...>&& t) noexcept`
- `constexpr bool operator==(const tuple<Types1...>&, const tuple<Types2...>&)`
- `constexpr auto operator<=>(const tuple<Types1...>&, const tuple<Types2...>&)`
- `constexpr decltype(auto) apply(F&& f, Tuple&& t)`
- `constexpr T make_from_tuple(Tuple&& t)`

## `<type_traits>`

Templates: 3 · non-templates: 0

### Templates

- `constexpr bool is_pointer_interconvertible_with_class(M S::* m) noexcept`
- `constexpr bool is_corresponding_member(M1 S1::* m1, M2 S2::* m2) noexcept`
- `template<class T> consteval bool is_within_lifetime(const T*) noexcept`

## `<typeindex>`

Templates: 1 · non-templates: 8

### Templates

- `size_t operator()(const type_index& key) const noexcept`

### Non-templates

- `bool operator==(const type_index& rhs) const noexcept`
- `bool operator< (const type_index& rhs) const noexcept`
- `bool operator> (const type_index& rhs) const noexcept`
- `bool operator<=(const type_index& rhs) const noexcept`
- `bool operator>=(const type_index& rhs) const noexcept`
- `auto operator<=>(const type_index& rhs) const noexcept`
- `size_t hash_code() const noexcept`
- `const char* name() const noexcept`

## `<typeinfo>`

Templates: 0 · non-templates: 4

### Non-templates

- `bool operator==(const type_info& rhs) const noexcept`
- `bool before(const type_info& rhs) const noexcept`
- `size_t hash_code() const noexcept`
- `const char* name() const noexcept`

## `<unordered_map>`

Templates: 90 · non-templates: 4

### Templates

- `explicit unordered_map(size_type n, const hasher& = hasher(), const key_equal& = key_equal(), const allocator_type& = allocator_type())`
- `template<class InputIt> unordered_map(InputIt, InputIt, size_type = 0, const hasher& = hasher(), const key_equal& = key_equal(), const allocator_type& = allocator_type())`
- `unordered_map(const unordered_map&)`
- `unordered_map(unordered_map&&) noexcept`
- `unordered_map(initializer_list<value_type>, size_type = 0, const hasher& = hasher(), const key_equal& = key_equal(), const allocator_type& = allocator_type())`
- `~unordered_map()`
- `unordered_map& operator=(const unordered_map&)`
- `unordered_map& operator=(unordered_map&&) noexcept`
- `unordered_map& operator=(initializer_list<value_type>)`
- `allocator_type get_allocator() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `mapped_type& operator[](const key_type&)`
- `mapped_type& operator[](key_type&&)`
- `mapped_type& at(const key_type&)`
- `const mapped_type& at(const key_type&) const`
- `template<class... Args> pair<iterator, bool> emplace(Args&&...)`
- `template<class... Args> iterator emplace_hint(const_iterator, Args&&...)`
- `pair<iterator, bool> insert(const value_type&)`
- `pair<iterator, bool> insert(value_type&&)`
- `template<class P> pair<iterator, bool> insert(P&&)`
- `iterator insert(const_iterator, const value_type&)`
- `template<class InputIt> void insert(InputIt, InputIt)`
- `void insert(initializer_list<value_type>)`
- `template<class... Args> pair<iterator, bool> try_emplace(const key_type&, Args&&...)`
- `template<class M> pair<iterator, bool> insert_or_assign(const key_type&, M&&)`
- `iterator erase(iterator)`
- `iterator erase(const_iterator)`
- `size_type erase(const key_type&)`
- `iterator erase(const_iterator, const_iterator)`
- `void swap(unordered_map&) noexcept`
- `void clear() noexcept`
- `node_type extract(const_iterator)`
- `node_type extract(const key_type&)`
- `insert_return_type insert(node_type&&)`
- `iterator insert(const_iterator, node_type&&)`
- `template<class H2, class P2> void merge(unordered_map<Key, T, H2, P2, Allocator>&)`
- `template<class H2, class P2> void merge(unordered_map<Key, T, H2, P2, Allocator>&&)`
- `template<class H2, class P2> void merge(unordered_multimap<Key, T, H2, P2, Allocator>&)`
- `template<class H2, class P2> void merge(unordered_multimap<Key, T, H2, P2, Allocator>&&)`
- `hasher hash_function() const`
- `key_equal key_eq() const`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `pair<iterator, iterator> equal_range(const key_type&)`
- `pair<const_iterator, const_iterator> equal_range(const key_type&) const`
- `size_type bucket_count() const noexcept`
- `size_type max_bucket_count() const noexcept`
- `size_type bucket_size(size_type) const`
- `size_type bucket(const key_type&) const`
- `float load_factor() const noexcept`
- `float max_load_factor() const noexcept`
- `void max_load_factor(float)`
- `void rehash(size_type)`
- `void reserve(size_type)`
- `bool operator==(const unordered_map<Key, T, Hash, Pred, Allocator>&, const unordered_map<Key, T, Hash, Pred, Allocator>&)`
- `typename unordered_map<Key, T, Hash, Pred, Allocator>::size_type erase_if(unordered_map<Key, T, Hash, Pred, Allocator>&, Predicate)`
- `explicit unordered_multimap(size_type, const hasher& = hasher(), const key_equal& = key_equal(), const allocator_type& = allocator_type())`
- `template<class InputIt> unordered_multimap(InputIt, InputIt)`
- `unordered_multimap(const unordered_multimap&)`
- `unordered_multimap(unordered_multimap&&) noexcept`
- `unordered_multimap(initializer_list<value_type>)`
- `~unordered_multimap()`
- `unordered_multimap& operator=(const unordered_multimap&)`
- `unordered_multimap& operator=(unordered_multimap&&) noexcept`
- `iterator begin() noexcept`
- `iterator end() noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `template<class... Args> iterator emplace(Args&&...)`
- `iterator insert(const value_type&)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(unordered_multimap&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `bool operator==(const unordered_multimap<Key, T, Hash, Pred, Allocator>&, const unordered_multimap<Key, T, Hash, Pred, Allocator>&)`
- `typename unordered_multimap<Key, T, Hash, Pred, Allocator>::size_type erase_if(unordered_multimap<Key, T, Hash, Pred, Allocator>&, Predicate)`

### Non-templates

- `allocator_type get_allocator() const`
- `key_type& key() const`
- `mapped_type& mapped() const`
- `void swap(node_type&) noexcept`

## `<unordered_set>`

Templates: 83 · non-templates: 3

### Templates

- `explicit unordered_set(size_type, const hasher& = hasher(), const key_equal& = key_equal(), const allocator_type& = allocator_type())`
- `template<class InputIt> unordered_set(InputIt, InputIt)`
- `unordered_set(const unordered_set&)`
- `unordered_set(unordered_set&&) noexcept`
- `unordered_set(initializer_list<value_type>)`
- `~unordered_set()`
- `unordered_set& operator=(const unordered_set&)`
- `unordered_set& operator=(unordered_set&&) noexcept`
- `unordered_set& operator=(initializer_list<value_type>)`
- `allocator_type get_allocator() const noexcept`
- `iterator begin() noexcept`
- `const_iterator begin() const noexcept`
- `iterator end() noexcept`
- `const_iterator end() const noexcept`
- `const_iterator cbegin() const noexcept`
- `const_iterator cend() const noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `size_type max_size() const noexcept`
- `template<class... Args> pair<iterator, bool> emplace(Args&&...)`
- `template<class... Args> iterator emplace_hint(const_iterator, Args&&...)`
- `pair<iterator, bool> insert(const value_type&)`
- `pair<iterator, bool> insert(value_type&&)`
- `iterator insert(const_iterator, const value_type&)`
- `template<class InputIt> void insert(InputIt, InputIt)`
- `void insert(initializer_list<value_type>)`
- `iterator erase(iterator)`
- `iterator erase(const_iterator)`
- `size_type erase(const key_type&)`
- `iterator erase(const_iterator, const_iterator)`
- `void swap(unordered_set&) noexcept`
- `void clear() noexcept`
- `node_type extract(const_iterator)`
- `node_type extract(const key_type&)`
- `insert_return_type insert(node_type&&)`
- `iterator insert(const_iterator, node_type&&)`
- `template<class H2, class P2> void merge(unordered_set<Key, H2, P2, Allocator>&)`
- `template<class H2, class P2> void merge(unordered_set<Key, H2, P2, Allocator>&&)`
- `template<class H2, class P2> void merge(unordered_multiset<Key, H2, P2, Allocator>&)`
- `template<class H2, class P2> void merge(unordered_multiset<Key, H2, P2, Allocator>&&)`
- `hasher hash_function() const`
- `key_equal key_eq() const`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `pair<iterator, iterator> equal_range(const key_type&)`
- `pair<const_iterator, const_iterator> equal_range(const key_type&) const`
- `size_type bucket_count() const noexcept`
- `size_type max_bucket_count() const noexcept`
- `size_type bucket_size(size_type) const`
- `size_type bucket(const key_type&) const`
- `float load_factor() const noexcept`
- `float max_load_factor() const noexcept`
- `void max_load_factor(float)`
- `void rehash(size_type)`
- `void reserve(size_type)`
- `bool operator==(const unordered_set<Key, Hash, Pred, Allocator>&, const unordered_set<Key, Hash, Pred, Allocator>&)`
- `typename unordered_set<Key, Hash, Pred, Allocator>::size_type erase_if(unordered_set<Key, Hash, Pred, Allocator>&, Predicate)`
- `explicit unordered_multiset(size_type)`
- `template<class InputIt> unordered_multiset(InputIt, InputIt)`
- `unordered_multiset(const unordered_multiset&)`
- `unordered_multiset(unordered_multiset&&) noexcept`
- `unordered_multiset(initializer_list<value_type>)`
- `~unordered_multiset()`
- `unordered_multiset& operator=(const unordered_multiset&)`
- `unordered_multiset& operator=(unordered_multiset&&) noexcept`
- `iterator begin() noexcept`
- `iterator end() noexcept`
- `[[nodiscard]] bool empty() const noexcept`
- `size_type size() const noexcept`
- `template<class... Args> iterator emplace(Args&&...)`
- `iterator insert(const value_type&)`
- `iterator erase(iterator)`
- `size_type erase(const key_type&)`
- `void swap(unordered_multiset&) noexcept`
- `void clear() noexcept`
- `iterator find(const key_type&)`
- `const_iterator find(const key_type&) const`
- `size_type count(const key_type&) const`
- `bool contains(const key_type&) const`
- `bool operator==(const unordered_multiset<Key, Hash, Pred, Allocator>&, const unordered_multiset<Key, Hash, Pred, Allocator>&)`
- `typename unordered_multiset<Key, Hash, Pred, Allocator>::size_type erase_if(unordered_multiset<Key, Hash, Pred, Allocator>&, Predicate)`

### Non-templates

- `allocator_type get_allocator() const`
- `value_type& value() const`
- `void swap(node_type&) noexcept`

## `<utility>`

Templates: 6 · non-templates: 0

### Templates

- `template<bool C, class T, class U> constexpr auto&& forward_like(U&& x) noexcept`
- `template<class R, class T> constexpr bool in_range(T t) noexcept`
- `constexpr auto operator<=>(const pair<T1, T2>& x, const pair<T1, T2>& y)`
- `constexpr const tuple_element_t<I, pair<T1, T2>>&& get(const pair<T1, T2>&& p) noexcept`
- `constexpr T& get(pair<U, V>& p) noexcept`
- `constexpr const T& get(const pair<U, V>& p) noexcept`

## `<valarray>`

Templates: 124 · non-templates: 3

### Templates

- `explicit valarray(size_t n)`
- `valarray(const T& val, size_t n)`
- `valarray(const T* p, size_t n)`
- `valarray(const valarray&)`
- `valarray(valarray&&) noexcept`
- `valarray(const slice_array<T>&)`
- `valarray(const gslice_array<T>&)`
- `valarray(const mask_array<T>&)`
- `valarray(const indirect_array<T>&)`
- `valarray(initializer_list<T>)`
- `valarray& operator=(const valarray&)`
- `valarray& operator=(valarray&&) noexcept`
- `valarray& operator=(const T&)`
- `valarray& operator=(initializer_list<T>)`
- `const T& operator[](size_t) const`
- `T& operator[](size_t)`
- `valarray operator[](slice) const`
- `slice_array<T> operator[](slice)`
- `valarray operator[](const gslice&) const`
- `gslice_array<T> operator[](const gslice&)`
- `valarray operator[](const valarray<bool>&) const`
- `mask_array<T> operator[](const valarray<bool>&)`
- `valarray operator[](const valarray<size_t>&) const`
- `indirect_array<T> operator[](const valarray<size_t>&)`
- `valarray operator+() const`
- `valarray operator-() const`
- `valarray operator~() const`
- `valarray<bool> operator!() const`
- `valarray& operator+=(const T&)`
- `valarray& operator-=(const T&)`
- `valarray& operator*=(const T&)`
- `valarray& operator/=(const T&)`
- `valarray& operator%=(const T&)`
- `valarray& operator+=(const valarray&)`
- `valarray& operator-=(const valarray&)`
- `valarray& operator*=(const valarray&)`
- `valarray& operator/=(const valarray&)`
- `valarray& operator%=(const valarray&)`
- `valarray& operator&=(const T&)`
- `valarray& operator|=(const T&)`
- `valarray& operator^=(const T&)`
- `valarray& operator<<=(const T&)`
- `valarray& operator>>=(const T&)`
- `valarray& operator&=(const valarray&)`
- `valarray& operator|=(const valarray&)`
- `valarray& operator^=(const valarray&)`
- `valarray& operator<<=(const valarray&)`
- `valarray& operator>>=(const valarray&)`
- `void swap(valarray&) noexcept`
- `size_t size() const noexcept`
- `T sum() const`
- `T min() const`
- `T max() const`
- `valarray shift(int) const`
- `valarray cshift(int) const`
- `valarray apply(T (*)(T)) const`
- `valarray apply(T (*)(const T&)) const`
- `void resize(size_t, T = T())`
- `void operator=(const valarray<T>&) const`
- `void operator=(const T&) const`
- `void operator+=(const valarray<T>&) const`
- `void operator-=(const valarray<T>&) const`
- `void operator*=(const valarray<T>&) const`
- `void operator/=(const valarray<T>&) const`
- `void operator%=(const valarray<T>&) const`
- `void operator&=(const valarray<T>&) const`
- `void operator|=(const valarray<T>&) const`
- `void operator^=(const valarray<T>&) const`
- `void operator<<=(const valarray<T>&) const`
- `void operator>>=(const valarray<T>&) const`
- `void operator=(const valarray<T>&) const`
- `void operator=(const T&) const`
- `void operator+=(const valarray<T>&) const`
- `void operator-=(const valarray<T>&) const`
- `void operator*=(const valarray<T>&) const`
- `void operator/=(const valarray<T>&) const`
- `void operator%=(const valarray<T>&) const`
- `void operator&=(const valarray<T>&) const`
- `void operator|=(const valarray<T>&) const`
- `void operator^=(const valarray<T>&) const`
- `void operator<<=(const valarray<T>&) const`
- `void operator>>=(const valarray<T>&) const`
- `void operator=(const valarray<T>&) const`
- `void operator=(const T&) const`
- `void operator+=(const valarray<T>&) const`
- `void operator-=(const valarray<T>&) const`
- `void operator*=(const valarray<T>&) const`
- `void operator/=(const valarray<T>&) const`
- `void operator%=(const valarray<T>&) const`
- `void operator&=(const valarray<T>&) const`
- `void operator|=(const valarray<T>&) const`
- `void operator^=(const valarray<T>&) const`
- `void operator<<=(const valarray<T>&) const`
- `void operator>>=(const valarray<T>&) const`
- `void operator=(const valarray<T>&) const`
- `void operator=(const T&) const`
- `void operator+=(const valarray<T>&) const`
- `void operator-=(const valarray<T>&) const`
- `void operator*=(const valarray<T>&) const`
- `void operator/=(const valarray<T>&) const`
- `void operator%=(const valarray<T>&) const`
- `void operator&=(const valarray<T>&) const`
- `void operator|=(const valarray<T>&) const`
- `void operator^=(const valarray<T>&) const`
- `void operator<<=(const valarray<T>&) const`
- `void operator>>=(const valarray<T>&) const`
- `template<class T> valarray<T> operator+(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<T> operator-(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<T> operator*(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<T> operator/(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<T> operator%(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<bool> operator==(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<bool> operator<(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<T> abs(const valarray<T>&)`
- `template<class T> valarray<T> exp(const valarray<T>&)`
- `template<class T> valarray<T> log(const valarray<T>&)`
- `template<class T> valarray<T> sqrt(const valarray<T>&)`
- `template<class T> valarray<T> pow(const valarray<T>&, const valarray<T>&)`
- `template<class T> valarray<T> sin(const valarray<T>&)`
- `template<class T> valarray<T> cos(const valarray<T>&)`
- `template<class T> T* begin(valarray<T>&)`
- `template<class T> const T* begin(const valarray<T>&)`
- `template<class T> T* end(valarray<T>&)`
- `template<class T> const T* end(const valarray<T>&)`

### Non-templates

- `size_t start() const`
- `size_t size() const`
- `size_t stride() const`

## `<variant>`

Templates: 37 · non-templates: 0

### Templates

- `constexpr variant() noexcept`
- `constexpr variant(const variant&)`
- `constexpr variant(variant&&) noexcept`
- `template<class T> constexpr variant(T&&)`
- `template<class T, class... Args> constexpr explicit variant(in_place_type_t<T>, Args&&...)`
- `template<class T, class U, class... Args> constexpr explicit variant(in_place_type_t<T>, initializer_list<U>, Args&&...)`
- `template<size_t I, class... Args> constexpr explicit variant(in_place_index_t<I>, Args&&...)`
- `template<size_t I, class U, class... Args> constexpr explicit variant(in_place_index_t<I>, initializer_list<U>, Args&&...)`
- `~variant()`
- `constexpr variant& operator=(const variant&)`
- `constexpr variant& operator=(variant&&) noexcept`
- `template<class T> variant& operator=(T&&)`
- `template<class T, class... Args> T& emplace(Args&&...)`
- `template<class T, class U, class... Args> T& emplace(initializer_list<U>, Args&&...)`
- `template<size_t I, class... Args> auto& emplace(Args&&...)`
- `template<size_t I, class U, class... Args> auto& emplace(initializer_list<U>, Args&&...)`
- `constexpr size_t index() const noexcept`
- `constexpr bool valueless_by_exception() const noexcept`
- `void swap(variant&) noexcept`
- `constexpr bool holds_alternative(const variant<Types...>& v) noexcept`
- `constexpr variant_alternative_t<I, variant<Types...>>& get(variant<Types...>& v)`
- `constexpr const variant_alternative_t<I, variant<Types...>>& get(const variant<Types...>& v)`
- `constexpr variant_alternative_t<I, variant<Types...>>&& get(variant<Types...>&& v)`
- `constexpr const variant_alternative_t<I, variant<Types...>>&& get(const variant<Types...>&& v)`
- `template<class T, class... Types> constexpr T& get(variant<Types...>& v)`
- `template<class T, class... Types> constexpr const T& get(const variant<Types...>& v)`
- `template<class T, class... Types> constexpr T&& get(variant<Types...>&& v)`
- `template<class T, class... Types> constexpr const T&& get(const variant<Types...>&& v)`
- `constexpr auto* get_if(variant<Types...>* pv) noexcept`
- `constexpr const auto* get_if(const variant<Types...>* pv) noexcept`
- `constexpr T* get_if(variant<Types...>* pv) noexcept`
- `constexpr const T* get_if(const variant<Types...>* pv) noexcept`
- `constexpr decltype(auto) visit(Visitor&& vis, Variants&&... vars)`
- `constexpr R visit(Visitor&& vis, Variants&&... vars)`
- `constexpr bool operator==(const variant<Types...>&, const variant<Types...>&)`
- `constexpr auto operator<=>(const variant<Types...>&, const variant<Types...>&)`
- `template<class... Types> struct hash<variant<Types...>> { size_t operator()(const variant<Types...>&) const { throw 0; } };`

## `<vector>`

Templates: 89 · non-templates: 4

### Templates

- `constexpr vector() noexcept(noexcept(Allocator()))`
- `constexpr explicit vector(const Allocator& a) noexcept`
- `constexpr explicit vector(size_type n, const Allocator& a = Allocator())`
- `constexpr vector(size_type n, const T& value, const Allocator& a = Allocator())`
- `template<class InputIt> constexpr vector(InputIt first, InputIt last, const Allocator& a = Allocator())`
- `constexpr vector(const vector& x)`
- `constexpr vector(vector&& x) noexcept`
- `constexpr vector(const vector& x, const Allocator& a)`
- `constexpr vector(vector&& x, const Allocator& a)`
- `constexpr vector(initializer_list<T> il, const Allocator& a = Allocator())`
- `constexpr ~vector()`
- `constexpr vector& operator=(const vector& x)`
- `constexpr vector& operator=(vector&& x) noexcept`
- `constexpr vector& operator=(initializer_list<T> il)`
- `template<class InputIt> constexpr void assign(InputIt first, InputIt last)`
- `constexpr void assign(size_type n, const T& value)`
- `constexpr void assign(initializer_list<T> il)`
- `template<class R> constexpr void assign_range(R&& rg)`
- `constexpr allocator_type get_allocator() const noexcept`
- `constexpr iterator begin() noexcept`
- `constexpr const_iterator begin() const noexcept`
- `constexpr iterator end() noexcept`
- `constexpr const_iterator end() const noexcept`
- `constexpr reverse_iterator rbegin() noexcept`
- `constexpr const_reverse_iterator rbegin() const noexcept`
- `constexpr reverse_iterator rend() noexcept`
- `constexpr const_reverse_iterator rend() const noexcept`
- `constexpr const_iterator cbegin() const noexcept`
- `constexpr const_iterator cend() const noexcept`
- `constexpr const_reverse_iterator crbegin() const noexcept`
- `constexpr const_reverse_iterator crend() const noexcept`
- `[[nodiscard]] constexpr bool empty() const noexcept`
- `constexpr size_type size() const noexcept`
- `constexpr size_type max_size() const noexcept`
- `constexpr size_type capacity() const noexcept`
- `constexpr void resize(size_type sz)`
- `constexpr void resize(size_type sz, const T& c)`
- `constexpr void reserve(size_type n)`
- `constexpr void shrink_to_fit()`
- `constexpr reference operator[](size_type n)`
- `constexpr const_reference operator[](size_type n) const`
- `constexpr const_reference at(size_type n) const`
- `constexpr reference at(size_type n)`
- `constexpr reference front()`
- `constexpr const_reference front() const`
- `constexpr reference back()`
- `constexpr const_reference back() const`
- `constexpr T* data() noexcept`
- `constexpr const T* data() const noexcept`
- `template<class... Args> constexpr reference emplace_back(Args&&... args)`
- `constexpr void push_back(const T& x)`
- `constexpr void push_back(T&& x)`
- `template<class R> constexpr void append_range(R&& rg)`
- `constexpr void pop_back()`
- `template<class... Args> constexpr iterator emplace(const_iterator pos, Args&&... args)`
- `constexpr iterator insert(const_iterator pos, const T& x)`
- `constexpr iterator insert(const_iterator pos, T&& x)`
- `constexpr iterator insert(const_iterator pos, size_type n, const T& x)`
- `template<class InputIt> constexpr iterator insert(const_iterator pos, InputIt first, InputIt last)`
- `template<class R> constexpr iterator insert_range(const_iterator pos, R&& rg)`
- `constexpr iterator insert(const_iterator pos, initializer_list<T> il)`
- `constexpr iterator erase(const_iterator pos)`
- `constexpr iterator erase(const_iterator first, const_iterator last)`
- `constexpr void swap(vector& x) noexcept`
- `constexpr void clear() noexcept`
- `constexpr bool operator==(const vector<T, Allocator>& x, const vector<T, Allocator>& y)`
- `constexpr auto operator<=>(const vector<T, Allocator>& x, const vector<T, Allocator>& y)`
- `constexpr typename vector<T, Allocator>::size_type erase(vector<T, Allocator>& c, const U& value)`
- `constexpr typename vector<T, Allocator>::size_type erase_if(vector<T, Allocator>& c, Predicate pred)`
- `constexpr explicit vector(size_type n, const Allocator& a = Allocator())`
- `constexpr vector(size_type n, const bool& value, const Allocator& a = Allocator())`
- `template<class InputIt> constexpr vector(InputIt first, InputIt last, const Allocator& a = Allocator())`
- `vector(const vector& x)`
- `vector(vector&& x) noexcept`
- `constexpr vector(initializer_list<bool> il, const Allocator& a = Allocator())`
- `~vector()`
- `vector& operator=(const vector&)`
- `vector& operator=(vector&&) noexcept`
- `vector& operator=(initializer_list<bool>)`
- `static constexpr void swap(reference x, reference y) noexcept`
- `constexpr void flip() noexcept`
- `constexpr size_type size() const noexcept`
- `constexpr bool empty() const noexcept`
- `constexpr reference operator[](size_type)`
- `constexpr const_reference operator[](size_type) const`
- `constexpr void push_back(const bool&)`
- `constexpr void clear() noexcept`
- `template<class ParseContext> constexpr auto parse(ParseContext&)`
- `template<class FormatContext> auto format(const vector<T, Allocator>&, FormatContext&) const`

### Non-templates

- `constexpr operator bool() const noexcept`
- `constexpr reference& operator=(bool x) noexcept`
- `constexpr reference& operator=(const reference& x) noexcept`
- `constexpr void flip() noexcept`

