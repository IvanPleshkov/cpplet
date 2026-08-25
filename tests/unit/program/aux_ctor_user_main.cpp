// TU 1 of `out_of_line_ctor_defined_in_later_tu` (#928). Listed in
// that test's `.args`, so it comes FIRST in argv — which is the whole
// point: `main` is lowered before the ctor's body job (in TU 2) is
// reached, and that ORDER is what used to decide whether the ctor got
// called at all.
//
// The class declaration is repeated verbatim in TU 2 rather than
// shared through a header, so the test needs no `-I`. Two identical
// declarations are exactly what including one header from two TUs
// produces, and the merger's dedup already covers that shape.
struct P {
    P(int a, int b);
    int x;
    int y;
    int ran;
};

int main() {
    // The ctor swaps its arguments, so the positional field-write the
    // silent fallback used to emit is distinguishable from a real
    // call: it would leave x == 3, y == 4.
    P p(3, 4);
    if (p.x != 4) return 50;
    if (p.y != 3) return 51;
    // `ran` is set only by the ctor BODY and is not in the argument
    // list at all, so no positional decomposition can produce it.
    if (p.ran != 1) return 52;
    return 42;
}
