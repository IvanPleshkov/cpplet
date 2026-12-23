// The second translation unit of lambda_this_same_class_name_two_tu.in.
namespace {
struct Checker {
    long pad[4];
    int& st;
    int& diag;
    int implicit() { auto f = [&](int k) { diag += k; }; f(3); return diag; }
    int constant() const { auto f = [this] { return diag; }; return f(); }
    int copied() { auto f = [*this] { return diag; }; return f(); }
    int copied_const() const { auto f = [*this] { return diag; }; return f(); }
    int init() { auto f = [self = *this, p = this] { return self.diag + p->diag; }; return f(); }
    int nested() { auto f = [&] { auto g = [&](int k) { diag += k; return diag; }; return g(1); }; return f(); }
    int local() { Checker c = *this; auto f = [c, &d = c] { return c.diag + d.diag; }; return f(); }
};
}
int second() {
    int s = 0, d = 7;
    Checker c{{1, 2, 3, 4}, s, d};
    if (c.implicit() != 10) return 1;
    if (c.constant() != 10 || c.copied() != 10 || c.copied_const() != 10) return 2;
    if (c.init() != 20 || c.local() != 20) return 3;
    return c.nested() == 11 ? 0 : 4;
}
