// TU "beta" of the global_init_argv_order pair (--program, #711):
// same shape as alpha with distinct markers, so swapping the two TUs
// in .args must swap the A/B blocks in the output.
extern "C" void __cpplet_write_stdout(const char* bytes, long count);
struct BInit {
    BInit(const char* s, long n) { __cpplet_write_stdout(s, n); }
};
BInit b1{"B1\n", 3};
BInit b2{"B2\n", 3};
