#pragma once

#include <utility>

// Replaces an owning pointer with one of its own node's children:
// `hoist_child(p, i)` is `p = std::move(p->children[i])` done safely.
//
// The direct spelling is undefined behaviour under the standard's wording
// of unique_ptr's move assignment ([unique.ptr.single.asgn]/3). That
// assignment calls `reset(u.release())`, which destroys the node `u`
// lives in, and then performs `get_deleter() = std::forward<D>(
// u.get_deleter())`, which reads `u` after that node is gone. The self-
// destruction case is LWG 2262, which is still open. libstdc++ happens to
// read nothing for an empty deleter. cpplet's interpreter, running cpplet,
// traps the read as a use after free (#2048).
//
// Moving the child into a local first ends `u`'s involvement before the
// node can be destroyed.
template <class Ptr, class Index>
inline void hoist_child(Ptr& p, Index i) {
    Ptr child = std::move(p->children[i]);
    p = std::move(child);
}
