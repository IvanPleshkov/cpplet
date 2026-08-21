// #800 aux TU: holds BOTH spellings of `Twin` itself — the shape std/
// hits when two headers of one TU define the same entity differently
// (`unwrap_ref_decay` in <type_traits> and <functional>). A TU is one
// participant contributing a SET, so this TU alone is not judged; what
// IS judged is that the other TU's set differs from it.
struct Twin {
    int a;
};

struct Twin {
    long a;
    long b;
};

int twin_both_probe() { return 1; }
