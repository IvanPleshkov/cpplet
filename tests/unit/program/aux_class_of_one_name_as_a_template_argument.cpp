// The other file of class_of_one_name_as_a_template_argument: its own `P`, with other members, and an own `Q` that no template needs.
namespace {
struct P { int a; int v; };
struct Q { int v; };
template <P p> int second() { return p.v; }
template <P p> struct Box { static constexpr int sum = p.a + p.v; };
}
int run_1() { return second<P{1, 42}>(); }
int run_2() { return Box<P{40, 2}>::sum; }
int run_3() { return Q{42}.v; }
