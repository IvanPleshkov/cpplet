#pragma once

#include <cstdint>
#include <memory>
#include <vector>

struct Node;

// #3549 — how long a node lives that a Declaration or a Scope names.
//
// The passes make many trees for one question and throw them away: a substituted signature, the reading of an alias, a
// constraint, the operand of `decltype`. Scopes are built over some of them, and the Declarations made there stay in the
// SymbolTable for the whole run, with the address of a node that is gone. Whoever read one later (`lookup`, the index of
// declarations in the lowering) got the bytes of a freed block, or of another node at the same address.
//
// So a node counts the links to it (`NodeLink`), and one that is still named when its owner lets it go is not deleted: the
// NodeKeeper of the run takes it with its subtree and deletes it at the end. A node that nothing names is deleted at once,
// and so is the tree of a Declaration that was made for one question and is gone before its tree.
// A pass that wants the declarations to forget a part of the tree says so (`SymbolTable::forget_freed_nodes`).
//
// What a Declaration or a Scope has instead of a `const Node*`. It never names a node on the stack that it outlives.
class NodeLink {
public:
    NodeLink() = default;
    // Explicit, so that `c ? d->ast_node : nullptr` is an address and no link of its own.
    explicit NodeLink(const Node* n) noexcept : node_(n) { tie(); }
    NodeLink(const NodeLink& o) noexcept : node_(o.node_) { tie(); }
    NodeLink& operator=(const NodeLink& o) noexcept { return *this = o.node_; }
    NodeLink& operator=(const Node* n) noexcept {
        if (node_ == n) return *this;
        untie();
        node_ = n;
        tie();
        return *this;
    }
    ~NodeLink() { untie(); }
    operator const Node*() const noexcept { return node_; }  // NOLINT: implicit
    const Node* operator->() const noexcept { return node_; }
    const Node* get() const noexcept { return node_; }

private:
    void tie() const noexcept;
    void untie() const noexcept;
    const Node* node_ = nullptr;
};

// The count itself. The links are to the node at one address, so it stays there when the node is copied, moved or assigned.
// 255 is "at least that many", which no link takes back.
struct NodeNameCount {
    NodeNameCount() = default;
    NodeNameCount(const NodeNameCount&) noexcept {}
    NodeNameCount& operator=(const NodeNameCount&) noexcept { return *this; }
    std::uint8_t count = 0;
};

class NodeKeeper {
public:
    NodeKeeper() noexcept;
    ~NodeKeeper();
    NodeKeeper(const NodeKeeper&) = delete;
    NodeKeeper& operator=(const NodeKeeper&) = delete;
    // True: the node is the keeper's now. False if no run is going on.
    static bool take(Node* n);

private:
    std::vector<Node*> kept_;
    NodeKeeper* outer_;
};

namespace std {
template <>
struct default_delete<Node> {
    void operator()(Node* n) const noexcept;
};
}   // namespace std
