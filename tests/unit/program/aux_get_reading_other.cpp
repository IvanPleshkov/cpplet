struct Other { int v; int get() const { return v; } };
struct Pair { int a, b; };
template <int I> constexpr int get(const Pair& p) { return I == 0 ? p.a : p.b; }

template <int I> struct By { static int run(const Pair& p) { return get<1 - I>(p); } };   // not the other one
template <int I> int by_body(const Pair& p) { return get<I>(p); }

int elsewhere() { return By<0>::run(Pair{1, 2}) + by_body<0>(Pair{1, 2}); }
