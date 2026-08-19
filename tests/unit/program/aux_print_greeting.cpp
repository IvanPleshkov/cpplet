// First TU of cross_tu_output_order (--program, #711): defines the
// helper that main (in the .in TU) calls across the TU boundary.
extern "C" void __cpplet_write_stdout(const char* bytes, long count);
void greet() { __cpplet_write_stdout("greeting from TU1\n", 18); }
