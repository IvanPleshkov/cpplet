// Shared header of the `cpplet build` happy-path fixture: reached via
// the manifest's `include` dir from every TU, so the inline definition
// also exercises the F1 link-merge dedup under a manifest-driven build.
extern "C" void __cpplet_write_stdout(const char* bytes, long count);
inline void say(const char* s, long n) { __cpplet_write_stdout(s, n); }
void say_a();
void say_b();
