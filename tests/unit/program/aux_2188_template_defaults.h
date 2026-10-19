template<class T = int> struct Shared;
template<class T> struct Shared { static int n() { return sizeof(T); } };
