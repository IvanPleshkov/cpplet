// TU "alpha" of the global_init_argv_order pair (--program, #711):
// two namespace-scope objects whose ctors print. Their lines appear
// exactly where this TU sits in argv — the design-doc rule "global-
// initialization order = the expanded manifest order".
extern "C" void __cpplet_write_stdout(const char* bytes, long count);
struct AInit {
    AInit(const char* s, long n) { __cpplet_write_stdout(s, n); }
};
AInit a1{"A1\n", 3};
AInit a2{"A2\n", 3};
