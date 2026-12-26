// `get<I>(p)` has two readings where the unit has another `get`, no template.
#pragma once
struct Pair { int a, b; };
template <int I> constexpr int get(const Pair& p) { return I == 0 ? p.a : p.b; }

template <int I> struct By { static int run(const Pair& p) { return get<I>(p); } };
template <int I> int by_body(const Pair& p) { return 1 + get<I>(p) + get<1 - I>(p); }
template <int I> auto by_signature(const Pair& p) -> decltype(get<I>(p)) { return get<I>(p); }
template <int I> auto declared(const Pair& p) -> decltype(get<I>(p));
template <int I> auto declared(const Pair& p) -> decltype(get<I>(p)) { return get<I>(p) * 2; }
template <int I> concept First = requires(Pair p) { requires sizeof(get<I>(p)) == sizeof(int); };
template <int I> using Of = decltype(get<I>(Pair{}));
template <int I> inline constexpr int value = get<I>(Pair{3, 4});
inline int plain(const Pair& p) { return get<0>(p); }
