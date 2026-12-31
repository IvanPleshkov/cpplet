// Read by two files of one program.
constexpr int value_of_x = 7;
inline int once(value_of_x);
inline int listed{value_of_x};
struct Counted { int n; Counted(int k) : n(k) { ++made; } static inline int made = 0; };
inline Counted object(value_of_x);
template <class T> struct Vec { T a; int first() const { return a.first(); } static int kind() { return T::kind; } };
