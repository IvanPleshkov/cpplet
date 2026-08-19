// Auxiliary input for stop_at_first_failure.in — deliberately NOT a
// `.in` file so run-unit.sh never discovers it as a test of its own.
extern "C" void __cpplet_write_stdout(const char* bytes, long count);
int main() {
    __cpplet_write_stdout("first failed\n", 13);
    return 7;
}
