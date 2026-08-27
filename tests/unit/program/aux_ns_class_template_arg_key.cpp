// TU 1 for `ns_class_template_arg_key` (#989). Declares a GLOBAL
// `Token` and instantiates `Vec<Token>` for it; TU 2 declares a
// DIFFERENT `driver::Token` and instantiates `Vec<Token>` from inside
// `namespace driver`. Before the fix both spelled the same registry
// key `Vec<Token>` and shared ONE instance.
template <class T>
struct Vec {
    T d[2];
    T& operator[](int i) { return d[i]; }
};

struct Token {
    int kind;
    const char* payload;
};

int tu1_kind_of(Vec<Token>& v) { return v[0].kind; }

int tu1_check() {
    Vec<Token> v;
    v.d[0].kind = 11;
    v.d[0].payload = "x";
    return tu1_kind_of(v);
}
