// TU 2 of tests/unit/program/anon_ns_template_head_two_tu — see that
// file for what #1347 pins. Its `Tok` is a DIFFERENT entity from TU 1's
// ([namespace.unnamed]/1 + [basic.link]/4), so `Box<Tok<int>>` here must
// be a different instance from TU 1's.
namespace { template <class T> struct Tok { int v = 22; }; }
template <class X> struct Box { X x; int get() { return x.v; } };
int tu2() { Box<Tok<int>> b; return b.get(); }
int tu2_direct() { Tok<int> t; return t.v; }

// A NAMED namespace of the same name in both TUs is ONE entity: this
// `shared::Item<int>` and TU 1's are the same instance.
namespace shared { template <class T> struct Item { int v = 7; }; }
int tu2_shared() { shared::Item<int> i; return i.v; }
