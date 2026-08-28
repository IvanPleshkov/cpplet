// Shared header for the #1024 two-TU test. It declares the SAME alias
// TWICE, which is what two headers both spelling `using NodePtr =
// std::unique_ptr<Node>;` amount to after preprocessing (substitute.h:9
// and parser/ast.h:271 in cpplet's own tree). Legal C++
// ([dcl.typedef]/2) — but a second Declaration makes every unqualified
// `CP` ambiguous, the resolver refuses to pin it, and the loop variable
// of `for (auto& c : top.ch)` ends up untyped so `std::move(c)` stays
// `move<auto&>` and copies a bitwise image of the unique_ptr (#1018).
#include <memory>
#include <vector>

extern int g_live_1024;

struct Cell;
using CP = std::unique_ptr<Cell>;   // "header A"

struct Cell {
    int x;
    Cell(int v) : x(v) { ++g_live_1024; }
    ~Cell() { --g_live_1024; }
};

using CP = std::unique_ptr<Cell>;   // "header B" — the same alias again

struct Frame {
    std::vector<CP> ch;
};

int drain(Frame& top, std::vector<CP>& out);
