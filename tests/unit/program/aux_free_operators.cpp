// The definitions of operators_defined_elsewhere_two_tu.in.
namespace ns {
struct P { int v; };
struct Q {
    int* p;
    Q(int);
    Q(const Q&);
    ~Q();
};
P operator+(P a, P b) { return P{a.v + b.v}; }
P operator-(const P& a, P b) { return {a.v - b.v}; }
P add(P a, P b) { return a + b; }
Q::Q(int i) : p(new int(i)) {}
Q::Q(const Q& q) : p(new int(*q.p)) {}
Q::~Q() { delete p; }
Q operator*(Q a, Q b) { return Q(*a.p * *b.p); }
bool operator==(Q a, int i) { return *a.p == i; }
}
