template <class T> static int v = sizeof(T) + 100;
template <class T> static constexpr int c = sizeof(T) + 100;
template <class T> static int l = [] { return int(sizeof(T)) + 100; }();
template <class T> inline int shared = 1;
namespace { template <class T> constexpr int hidden = 103; }

int other_v() { return v<int>++; }
int other_c() { return *&c<int>; }
int other_l() { return l<int>; }
int other_hidden() { return *&hidden<int>; }
int other_shared() { return shared<int>; }
int* other_address() { return &v<int>; }
