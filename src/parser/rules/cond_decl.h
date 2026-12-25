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
//
// The braced form is a declaration with or without an init-statement:
// `param-list` never claims `[Type, NameRef, InitList]`, so the plain
// `if (T x{e})` / `switch (T x{e})` / `while (T x{e})` header matches
// here too (#2686).
//
// The one decl-specifier a condition takes besides its type-specifiers
// is `constexpr` ([stmt.pre]/5) — #1801. It stays a raw keyword in
// front of the type (decl-modifier only wraps a folded VarDecl, and a
// condition never becomes one), and its presence also rules out the
// `param-list` reading, so with it the init-statement is optional:
//
//     [constexpr, Type, BinaryOp(=, NameRef name, init)]
//     [constexpr, Type, NameRef name, InitList]
//
// The declaration then becomes `DeclModifierList(constexpr, VarDecl)`,
// the shape #1710 gives a `constexpr` init-statement.
namespace rules {

struct InitThenCondDecl {
    // Alive child indices of the header group.
    std::vector<std::size_t> init;   // the init-statement's statements
    std::size_t type = 0;            // the declaration's type
    std::size_t decl = 0;            // BinaryOp(=) or the NameRef
    std::size_t brace = 0;           // the InitList (braced form only)
    bool braced = false;
    std::size_t constexpr_kw = 0;    // the `constexpr` keyword (#1801)
    bool is_constexpr = false;
};

// `( init-statement expression )` — the header of an `if` or a `switch`
// with a C++17 init-statement and an expression condition. The
// init-statement is one header statement, or the run of VarDecls one
// declaration with several declarators was split into (every one but the
// last is marked `declaration_continues`).
inline bool is_init_then_expr(const Node& g) {
    if (g.kind != NodeKind::ParenGroup || g.children.size() < 2) return false;
    if (!g.children.back() || !is_expr_kind(g.children.back()->kind)) return false;
    for (std::size_t j = 0; j + 1 < g.children.size(); ++j) {
        const Node* s = g.children[j].get();
        if (!is_header_stmt(s)) return false;
        while (s->kind == NodeKind::DeclModifierList && !s->children.empty())
            s = s->children.back().get();
        if (s->declaration_continues != (j + 2 < g.children.size())) return false;
    }
    return true;
}

// Append the two slots of such a header: the init-statement (a run of
// VarDecls stands in a Block, like a structured binding) and the condition.
inline void take_init_then_expr(Node& g, Node& stmt) {
    auto& hc = g.children;
    if (hc.size() == 2) {
        stmt.children.push_back(take_init_statement(std::move(hc[0])));
    } else {
        auto init = fresh(NodeKind::Block, *hc[0], *hc[hc.size() - 2]);
        for (std::size_t j = 0; j + 1 < hc.size(); ++j)
            init->children.push_back(std::move(hc[j]));
        stmt.children.push_back(std::move(init));
    }
    stmt.children.push_back(std::move(hc.back()));
}

inline bool match_init_then_cond_decl(const Node& g, InitThenCondDecl& out) {
    if (g.kind != NodeKind::ParenGroup) return false;
    std::vector<std::size_t> alive;
    for (std::size_t j = 0; j < g.children.size(); ++j)
        if (g.children[j]) alive.push_back(j);
    // The init-statement: header statements (none only before a
    // `constexpr` declaration, see above), the last one closing its
    // declaration (a multi-declarator init is a run of
    // VarDecls each but the last marked `declaration_continues`, the
    // same test as the expression-condition branch of `if-stmt`).
    std::size_t n_init = 0;
    while (n_init < alive.size()
           && is_header_stmt(g.children[alive[n_init]].get()))
        ++n_init;
    for (std::size_t j = 0; j < n_init; ++j) {
        const Node* s = g.children[alive[j]].get();
        while (s->kind == NodeKind::DeclModifierList && !s->children.empty())
            s = s->children.back().get();
        if (s->declaration_continues != (j + 1 < n_init)) return false;
    }
    std::size_t first = n_init;   // the declaration's first node
    bool is_cx = false;
    if (first < alive.size()
        && is_kw(g.children[alive[first]].get(), KeywordId::Constexpr)) {
        is_cx = true;
        ++first;
    }
    const std::size_t tail = alive.size() - first;
    // Without an init-statement only the `constexpr` form and the
    // braced form are claimed here; the plain `T name = init` is
    // param-list's (see above). The braced `T name { … }` (#2686,
    // `if (int c{3})`, `while (D w{k})`) is nobody else's: param-list
    // takes no brace initializer, so the three operands stayed loose
    // and the name was declared in no scope.
    if (n_init == 0 && !is_cx && tail != 3) return false;
    if (tail != 2 && tail != 3) return false;
    const Node* t = g.children[alive[first]].get();
    if (!is_type_kind(t->kind)) return false;
    const Node* d = g.children[alive[first + 1]].get();
    if (tail == 2) {
        if (d->kind != NodeKind::BinaryOp
            || d->punct_id != PunctuatorId::Assign
            || d->children.size() != 2
            || !d->children[0] || d->children[0]->kind != NodeKind::NameRef
            || !d->children[1] || !is_expr_kind(d->children[1]->kind))
            return false;
    } else {
        const Node* b = g.children[alive[first + 2]].get();
        if (d->kind != NodeKind::NameRef || b->kind != NodeKind::InitList)
            return false;
        out.brace = alive[first + 2];
        out.braced = true;
    }
    out.init.assign(alive.begin(), alive.begin() + n_init);
    if (is_cx) {
        out.constexpr_kw = alive[n_init];
        out.is_constexpr = true;
    }
    out.type = alive[first];
    out.decl = alive[first + 1];
    return true;
}

// The `VarDecl(Type, Name, Init)` of a condition that param-list read as a
// parameter (`if (T x = e)`).
inline NodePtr take_condition_param(Node& param) {
    auto vd = fresh(NodeKind::VarDecl, param, param);
    for (auto& c : param.children) vd->children.push_back(std::move(c));
    if (vd->children.size() == 3 && vd->children[2]->kind == NodeKind::ParenExpr)
        vd->children[2] = take_copy_initializer(*vd->children[0], std::move(vd->children[2]));
    return vd;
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
        vd->children.push_back(take_copy_initializer(*vd->children[0], std::move(d.children[1])));
        g.children[m.decl].reset();
    }
    if (!m.is_constexpr) return vd;
    auto list = fresh(NodeKind::DeclModifierList, *g.children[m.constexpr_kw], *vd);
    list->children.push_back(std::move(g.children[m.constexpr_kw]));
    list->children.push_back(std::move(vd));
    return list;
}

inline NodePtr wrap_init_then_cond_decl(Node& g, const InitThenCondDecl& m,
                                        NodePtr stmt) {
    // No init-statement (`if (constexpr T x = e)`, #1801): the
    // statement stands alone, like the param-list condition form.
    if (m.init.empty()) return stmt;
    auto blk = fresh(NodeKind::Block, *stmt, *stmt);
    for (std::size_t j : m.init) blk->children.push_back(std::move(g.children[j]));
    blk->children.push_back(std::move(stmt));
    return blk;
}

}  // namespace rules
