namespace {
struct E { int v = 42; };
}
int run_1() { E e; return e.v == 42 ? 42 : 50; }
