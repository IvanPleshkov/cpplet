// Shared header for the --program dedup tests (F1 / #711): one class,
// one inline function, one function template — textually included by
// BOTH TUs, so every definition lands in both parse trees and the link
// merge must dedup the token-identical copies instead of reporting a
// false ODR redefinition (or keeping a silent double).
class Acc {
 public:
    int total;
    Acc(int seed) { total = seed; }
    int bump(int n) {
        total = total + n;
        return total;
    }
};

inline int twice(int x) { return x * 2; }

template <class T>
T pick_second(T a, T b) {
    return b;
}
