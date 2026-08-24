// Second input for sequential_inputs_in_argv_order. Lives under
// fixtures/ so the suite's `<kind>/*.in` glob does not pick it up as a
// test of its own.
extern "C" long __cpplet_write_stdout(const char*, long);
int main() { __cpplet_write_stdout("second\n", 7); return 0; }
