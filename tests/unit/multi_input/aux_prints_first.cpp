// Auxiliary input for argv_order.in — deliberately NOT a `.in` file so
// run-unit.sh never discovers it as a test of its own.
extern "C" void __cpplet_write_stdout(const char* bytes, long count);
int main() {
    __cpplet_write_stdout("first\n", 6);
    return 0;
}
