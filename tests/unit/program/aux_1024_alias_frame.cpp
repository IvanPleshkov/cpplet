// TU 1 of the #1024 two-TU test: owns the range-for move loop.
#include "aux_1024_alias_shared.h"

int g_live_1024 = 0;

// Move every child out of `top` into `out`; report how many of `top`'s
// slots were really left empty (a bitwise image would leave them all
// non-null and double-free at scope exit).
int drain(Frame& top, std::vector<CP>& out) {
    for (auto& c : top.ch) out.push_back(std::move(c));
    int emptied = 0;
    for (auto& c : top.ch) { if (!c) ++emptied; }
    return emptied;
}
