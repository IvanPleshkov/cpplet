#include "aux_unnamed_namespace_base.h"
namespace {
struct Base { int v = 1; virtual ~Base() = default; virtual int kind() const { return 1; } };
template <class T> struct Holder { T t{}; int holds() const { return 1; } };
using Named = Base;
struct Outer { struct In { int v = 1; }; };
struct Square : Base { int kind() const override { return 3; } };
struct Kept : Holder<int> {};
struct Alias : Named {};
struct Nest : Outer::In {};
}
int of_the_other_file() {
  Square s; Base* b = &s; Alias a; Named* n = &a; Kept k; Holder<int>* h = &k; Nest i; Outer::In* p = &i;
  Mix<Base> m; Base* x = &m; Through<Square> t; Base* y = &t;
  return b == &s && b->kind() == 3 && n == &a && n->kind() == 1 && h == &k && h->holds() == 1 && p == &i && p->v == 1
      && x == &m && m.twice() == 2 && y == &t && y->kind() == 3 ? 42 : 50;
}
