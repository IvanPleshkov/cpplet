// #1648 aux TU for program/unnamed_enum_two_tu: its own unnamed enums (one shares the main TU first enumerator Z).
enum { B = 20 };
enum { Z = 5 };
template<class T> struct Tag { static int n; };
template<class T> int Tag<T>::n = 0;
template<class T> int bump(T) { return ++Tag<T>::n; }
int tu2_b() { return bump(B); }
int tu2_z() { auto z = Z; return sizeof(z) + z; }
