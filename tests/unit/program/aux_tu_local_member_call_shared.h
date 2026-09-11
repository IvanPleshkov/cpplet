template <class T> int getval(T& t) { return t.val(); }
template <class T> struct Box { T m; int run() { return m.val() * 10; } };
template <class T> int counted(T& t) { static int n = 0; ++n; return n * 100 + t.val(); }
int side();
