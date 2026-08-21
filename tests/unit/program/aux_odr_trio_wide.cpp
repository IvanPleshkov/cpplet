// #800 aux TU: defines `Sample` with a body that disagrees with
// aux_odr_trio_shared.h's — a genuine cross-TU ODR violation. It is the
// only TU spelling the class this way, so it is one conflict however
// many other TUs pull the shared header in.
struct Sample {
    long a;
    long b;
};

int wide_probe() {
    Sample s;
    s.a = 1;
    s.b = 2;
    return static_cast<int>(s.a + s.b);
}
