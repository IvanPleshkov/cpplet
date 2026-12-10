#pragma once

#include "parser/rule_helpers.h"

#include <vector>

// `( init-statement condition-declaration )` — the header of an `if` or a
// `switch` that carries BOTH a C++17 init-statement and a condition that
// is a declaration ([stmt.pre]/1 `condition`, [stmt.if]/4,
// [stmt.switch]/3) — #2833.
//
// The init-statement ends in `;`, so `var-decl` / `expr-stmt` fold it.
// The condition declaration has no terminator, and `param-list` — which
// claims the declaration of the init-less `if (T x = e)` — never runs on
// a group holding a statement. So the declaration is left as two
// juxtaposed siblings after the init-statement:
//
//     [Type, BinaryOp(=, NameRef name, init)]    T name = init
//     [Type, NameRef name, InitList]             T name { … }
//
// Two adjacent operands never form an expression, so either silhouette is
// a declaration by construction. Anything else (a decl-specifier still
// loose, an attribute, a declarator not yet folded, the shape the
// existing expression-condition branch takes) does not match, and the
// statement waits or stays as it was.
namespace rules {

struct InitThenCondDecl {
    // Alive child indices of the header group.
    std::vector<std::size_t> init;   // the init-statement's statements
    std::size_t type = 0;            // the declaration's type
    std::size_t decl = 0;            // BinaryOp(=) or the NameRef
    std::size_t brace = 0;           // the InitList (braced form only)
    bool braced = false;
};

inline bool match_init_then_cond_decl(const Node& g, InitThenCondDecl& out) {
    if (g.kind != NodeKind::ParenGroup) return false;
    std::vector<std::size_t> alive;
    for (std::size_t j = 0; j < g.children.size(); ++j)
        if (g.children[j]) alive.push_back(j);
    // The init-statement: one or more header statements, the last one
    // closing its declaration (a multi-declarator init is a run of
    // VarDecls each but the last marked `declaration_continues`, the
    // same test as the expression-condition branch of `if-stmt`).
    std::size_t n_init = 0;
    while (n_init < alive.size()
           && is_header_stmt(g.children[alive[n_init]].get()))
        ++n_init;
    if (n_init == 0) return false;
    for (std::size_t j = 0; j < n_init; ++j) {
        const Node* s = g.children[alive[j]].get();
        while (s->kind == NodeKind::DeclModifierList && !s->children.empty())
            s = s->children.back().get();
        if (s->declaration_continues != (j + 1 < n_init)) return false;
    }
    const std::size_t tail = alive.size() - n_init;
    if (tail != 2 && tail != 3) return false;
    const Node* t = g.children[alive[n_init]].get();
    if (!is_type_kind(t->kind)) return false;
    const Node* d = g.children[alive[n_init + 1]].get();
    if (tail == 2) {
        if (d->kind != NodeKind::BinaryOp
            || d->punct_id != PunctuatorId::Assign
            || d->children.size() != 2
            || !d->children[0] || d->children[0]->kind != NodeKind::NameRef
            || !d->children[1] || !is_expr_kind(d->children[1]->kind))
            return false;
    } else {
        const Node* b = g.children[alive[n_init + 2]].get();
        if (d->kind != NodeKind::NameRef || b->kind != NodeKind::InitList)
            return false;
        out.brace = alive[n_init + 2];
        out.braced = true;
    }
    out.init.assign(alive.begin(), alive.begin() + n_init);
    out.type = alive[n_init];
    out.decl = alive[n_init + 1];
    return true;
}

// Build `{ init-statement S }` where S is the `if` / `switch` statement
// whose condition slot holds the declaration: [stmt.if]/4 and
// [stmt.switch]/3 define the init form as exactly that block, the only
// difference — the init-statement sharing the condition's scope — being
// a redeclaration rule. The declaration becomes the same synthetic
// `VarDecl(Type, Name, Init)` the init-less form parks in the condition
// slot, so scope building and lowering see shapes they already know.
inline NodePtr take_init_then_cond_decl(Node& g, const InitThenCondDecl& m) {
    Node& t = *g.children[m.type];
    Node& d = *g.children[m.decl];
    const Node& last = m.braced ? *g.children[m.brace] : d;
    auto vd = fresh(NodeKind::VarDecl, t, last);
    vd->children.push_back(std::move(g.children[m.type]));
    if (m.braced) {
        vd->children.push_back(std::move(g.children[m.decl]));
        vd->children.push_back(std::move(g.children[m.brace]));
    } else {
        vd->children.push_back(std::move(d.children[0]));
        vd->children.push_back(std::move(d.children[1]));
        g.children[m.decl].reset();
    }
    return vd;
}

inline NodePtr wrap_init_then_cond_decl(Node& g, const InitThenCondDecl& m,
                                        NodePtr stmt) {
    auto blk = fresh(NodeKind::Block, *stmt, *stmt);
    for (std::size_t j : m.init) blk->children.push_back(std::move(g.children[j]));
    blk->children.push_back(std::move(stmt));
    return blk;
}

}  // namespace rules
