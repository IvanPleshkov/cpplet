#include "semantics/parser_rescue.h"

#include "parser/ast.h"
#include "parser/rule_helpers.h"

#include <string_view>
#include <unordered_set>
#include <vector>

namespace semantics {

namespace {

bool is_semicolon(const Node* n) {
    return n && n->kind == NodeKind::TokenPunct
        && n->punct_id == PunctuatorId::Semicolon;
}

bool is_assign(const Node* n) {
    return n && n->kind == NodeKind::TokenPunct
        && n->punct_id == PunctuatorId::Assign;
}

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

bool is_container_kind(NodeKind k) {
    return k == NodeKind::Root
        || k == NodeKind::Block
        || k == NodeKind::NamespaceBody
        || k == NodeKind::ClassBody
        || k == NodeKind::ParenGroup
        || k == NodeKind::ArgList;
}

// Build a fresh `ArgList` from a ParenExpr (single child) or an
// empty ParenGroup. Returns null when `wrap` isn't one of those.
NodePtr arg_list_from_paren(Node* wrap) {
    if (!wrap) return nullptr;
    if (wrap->kind == NodeKind::ParenExpr) {
        auto al = make_node(NodeKind::ArgList, *wrap);
        if (!wrap->children.empty()) {
            al->children.push_back(std::move(wrap->children[0]));
        }
        return al;
    }
    if (wrap->kind == NodeKind::ParenGroup && wrap->children.empty()) {
        return make_node(NodeKind::ArgList, *wrap);
    }
    return nullptr;
}

// Detect a CallExpr-shaped orphan at position i. Shapes:
//
//   `TemplateId, ParenExpr/empty-ParenGroup`              — pre-expr-stmt
//   `TemplateId, ExprStmt(ParenExpr/empty-ParenGroup)`    — post-expr-stmt
//
// For shape 1 we produce `[CallExpr(TemplateId, ArgList)]`.
// For shape 2 we produce `[ExprStmt(CallExpr(TemplateId,
// ArgList))]` — the trailing `;` was already absorbed by the
// expr-stmt wrap and we keep it there.
//
// Returns true iff the children list was rewritten (so the
// caller should NOT advance `i`).
bool try_fold_call_pair(std::vector<NodePtr>& children, std::size_t i) {
    if (i + 1 >= children.size()) return false;
    Node* callee = children[i].get();
    Node* tail = children[i + 1].get();
    if (!callee || !tail) return false;
    if (callee->kind != NodeKind::TemplateId) return false;

    // Shape 1: TemplateId + raw ParenExpr / ParenGroup
    if (auto args = arg_list_from_paren(tail)) {
        auto call = make_node(NodeKind::CallExpr, *callee);
        call->children.push_back(std::move(children[i]));
        call->children.push_back(std::move(args));
        children[i] = std::move(call);
        children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return true;
    }

    // Shape 2: TemplateId + ExprStmt(ParenExpr/ParenGroup)
    if (tail->kind == NodeKind::ExprStmt
        && tail->children.size() == 1
        && tail->children[0]) {
        if (auto args = arg_list_from_paren(tail->children[0].get())) {
            auto call = make_node(NodeKind::CallExpr, *callee);
            call->children.push_back(std::move(children[i]));
            call->children.push_back(std::move(args));
            auto stmt = make_node(NodeKind::ExprStmt, *tail);
            stmt->children.push_back(std::move(call));
            children[i] = std::move(stmt);
            children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
            return true;
        }
    }
    return false;
}

// Detect a ReturnStmt orphan: `[return-keyword, TemplateId,
// ExprStmt(ParenExpr/ParenGroup)]` → `[ReturnStmt(CallExpr(...))]`.
// Same shape as Shape 2 above but with a leading `return` token.
bool try_fold_return_call(std::vector<NodePtr>& children, std::size_t i) {
    if (i + 2 >= children.size()) return false;
    Node* ret_kw = children[i].get();
    Node* callee = children[i + 1].get();
    Node* tail = children[i + 2].get();
    if (!ret_kw || ret_kw->kind != NodeKind::TokenKw
        || ret_kw->keyword_id != KeywordId::Return) return false;
    if (!callee || callee->kind != NodeKind::TemplateId) return false;
    if (!tail || tail->kind != NodeKind::ExprStmt
        || tail->children.size() != 1 || !tail->children[0]) return false;
    NodePtr args = arg_list_from_paren(tail->children[0].get());
    if (!args) return false;

    auto call = make_node(NodeKind::CallExpr, *callee);
    call->children.push_back(std::move(children[i + 1]));
    call->children.push_back(std::move(args));
    auto ret = make_node(NodeKind::ReturnStmt, *ret_kw);
    ret->end_loc = tail->end_loc;
    ret->children.push_back(std::move(call));
    children[i] = std::move(ret);
    children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                   children.begin() + static_cast<std::ptrdiff_t>(i + 3));
    return true;
}

// Detect a VarDecl-shaped orphan at position i. The shapes we
// rescue:
//
//   `TemplateId NameRef ;`             — pre-expr-stmt
//   `TemplateId ExprStmt(NameRef)`     — post-expr-stmt (the
//                                         common shape we hit
//                                         because expr-stmt fired
//                                         on the `NameRef ;` pair
//                                         while the parser-driver
//                                         restart-skip kept
//                                         template-id-typed's
//                                         firing from waking
//                                         var-decl)
//   `TemplateId NameRef = Expr ;`      — with-init form
//   `TemplateId ExprStmt(BinaryOp(=, NameRef, Expr))` — post-
//                                         expr-stmt with-init
bool try_fold_var_decl(std::vector<NodePtr>& children, std::size_t i) {
    if (i + 1 >= children.size()) return false;
    Node* t = children[i].get();
    Node* second = children[i + 1].get();
    if (!t || !second) return false;
    if (t->kind != NodeKind::TemplateId) return false;

    // Shape (a): `TemplateId NameRef ;`
    if (second->kind == NodeKind::NameRef && i + 2 < children.size()) {
        Node* third = children[i + 2].get();
        if (is_semicolon(third)) {
            auto vd = make_node(NodeKind::VarDecl, *t);
            vd->end_loc = third->end_loc;
            vd->children.push_back(std::move(children[i]));
            vd->children.push_back(std::move(children[i + 1]));
            children[i] = std::move(vd);
            children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                           children.begin() + static_cast<std::ptrdiff_t>(i + 3));
            return true;
        }
        // Shape (c): `TemplateId NameRef = Expr ;`
        if (is_assign(third) && i + 4 < children.size()) {
            Node* init = children[i + 3].get();
            Node* semi = children[i + 4].get();
            if (init && is_semicolon(semi)) {
                auto vd = make_node(NodeKind::VarDecl, *t);
                vd->end_loc = semi->end_loc;
                vd->children.push_back(std::move(children[i]));
                vd->children.push_back(std::move(children[i + 1]));
                vd->children.push_back(std::move(children[i + 3]));
                children[i] = std::move(vd);
                children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                               children.begin() + static_cast<std::ptrdiff_t>(i + 5));
                return true;
            }
        }
    }

    // Shape (b): `TemplateId ExprStmt(NameRef)`
    if (second->kind == NodeKind::ExprStmt
        && second->children.size() == 1
        && second->children[0]
        && second->children[0]->kind == NodeKind::NameRef) {
        auto vd = make_node(NodeKind::VarDecl, *t);
        vd->end_loc = second->end_loc;
        vd->children.push_back(std::move(children[i]));
        vd->children.push_back(std::move(second->children[0]));
        children[i] = std::move(vd);
        children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return true;
    }

    // Shape (d): `TemplateId ExprStmt(BinaryOp(=, NameRef, Expr))`
    if (second->kind == NodeKind::ExprStmt
        && second->children.size() == 1
        && second->children[0]
        && second->children[0]->kind == NodeKind::BinaryOp
        && second->children[0]->punct_id == PunctuatorId::Assign
        && second->children[0]->children.size() == 2
        && second->children[0]->children[0]
        && second->children[0]->children[0]->kind == NodeKind::NameRef) {
        auto vd = make_node(NodeKind::VarDecl, *t);
        vd->end_loc = second->end_loc;
        vd->children.push_back(std::move(children[i]));
        vd->children.push_back(std::move(second->children[0]->children[0]));
        vd->children.push_back(std::move(second->children[0]->children[1]));
        children[i] = std::move(vd);
        children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1));
        return true;
    }

    return false;
}

// ---- `new T{a, b}` — brace-init payload normalisation (#118) ----
//
// `new-expr` accepts the trailing brace group as its init slot, but
// by the time it fires the group is still a raw `Block`: `init-list`
// only reclassifies a Block whose LEFT sibling marks an init context
// (`=`, `return`, `,`, `(` …), and a new-type is none of those. The
// two rules also race — `new-expr` consumes the Block into a NewExpr
// child, where `init-list` (which only fires inside sequence-shaped
// parents) can never reach it again.
//
// The Block that survives still carries the separating `,`
// TokenPuncts, a shape no downstream consumer models, so every
// `new T{a, b}` reached the lowerer as an unrecognised init and was
// dropped: the slot came back default-constructed with the
// initialisers silently lost. Reclassify it here, exactly as
// `init-list` would have: commas removed, nested brace groups
// converted too (aggregate elements).
//
// One-sided like the rest of this pass — a Block holding anything
// that isn't an expression or a nested brace group is left alone.
bool is_init_shaped_block(const Node& b) {
    for (const auto& c : b.children) {
        if (!c) return false;
        if (c->kind == NodeKind::TokenPunct
            && c->punct_id == PunctuatorId::Comma) continue;
        if (!rules::is_expr_kind(c->kind) && c->kind != NodeKind::Block) {
            return false;
        }
    }
    return true;
}

NodePtr brace_block_to_init_list(NodePtr b) {
    if (!b || b->kind != NodeKind::Block || !is_init_shaped_block(*b)) {
        return b;
    }
    auto il = make_node(NodeKind::InitList, *b);
    for (auto& c : b->children) {
        if (c->kind == NodeKind::TokenPunct
            && c->punct_id == PunctuatorId::Comma) continue;
        il->children.push_back(brace_block_to_init_list(std::move(c)));
    }
    return il;
}

// The init slot of a NewExpr is its LAST child — `[Type, init]` for
// the ordinary form, `[place, Type, init]` for placement-new. A
// 2-child placement NewExpr with no init ends on the type, which is
// never a Block, so "last child is a Block" identifies the init
// unambiguously.
void rescue_new_brace_init(Node& n) {
    if (n.kind != NodeKind::NewExpr || n.children.size() < 2) return;
    const std::size_t last = n.children.size() - 1;
    Node* init = n.children[last].get();
    if (!init || init->kind != NodeKind::Block) return;
    n.children[last] = brace_block_to_init_list(std::move(n.children[last]));
    n.children.refresh_kind(last);
}

// ---- `requires { typename T::num(k), k; }` (#3295) ----
//
// `comma-stmt` folds the list behind a statement's `typename`, for a block
// where it declares. A requirement-body holds no declarations: there it is a
// simple-requirement, and the evaluator would read a loose `typename` as a
// type-requirement ([expr.prim.req.type]) that no comma expression meets.
void drop_typename_of_simple_requirement(Node& n) {
    if (n.kind != NodeKind::RequiresExpr || n.children.empty()
        || !n.children.back() || n.children.back()->kind != NodeKind::Block) {
        return;
    }
    ChildList& body = n.children.back()->children;
    for (std::size_t i = 0; i + 1 < body.size(); ++i) {
        const Node* kw = body[i].get();
        const Node* stmt = body[i + 1].get();
        if (!kw || kw->kind != NodeKind::TokenKw
            || kw->keyword_id != KeywordId::Typename || !stmt
            || stmt->kind != NodeKind::ExprStmt || stmt->children.size() != 1
            || !stmt->children[0]) continue;
        if (stmt->children[0]->kind == NodeKind::CommaExpr) {
            body.erase(body.begin() + static_cast<std::ptrdiff_t>(i));
        }
    }
}

void walk(Node& node) {
    rescue_new_brace_init(node);
    drop_typename_of_simple_requirement(node);
    // Rewrite orphan patterns at this container's level before
    // descending — once we fold, the children list shrinks and we
    // re-process the same index. Recursion happens after the
    // container is fully cleaned.
    if (is_container_kind(node.kind)) {
        auto& children = node.children.raw();
        for (std::size_t i = 0; i < children.size(); ) {
            if (try_fold_return_call(children, i)) {
                node.children.refresh_kind(i);
                continue;
            }
            if (try_fold_var_decl(children, i)) {
                node.children.refresh_kind(i);
                continue;
            }
            if (try_fold_call_pair(children, i)) {
                node.children.refresh_kind(i);
                continue;
            }
            ++i;
        }
    }
    for (auto& c : node.children) {
        if (c) walk(*c);
    }
}

// ---- `a * b;` / `a & b;` — declaration-vs-expression rescue (#230) ----
//
// `is_type_kind` (rule_helpers.h) classifies a bare NameRef as a type,
// so `pointer-type` / `reference-type` fold a statement-level
// `[NameRef, * | &, NameRef, ;]` into `VarDecl(PointerType(NameRef a),
// NameRef b)` — declaring `b` a pointer to type `a` — with no scope
// information to tell a type name from a value name. [stmt.ambig]
// prefers the declaration reading only when the leading name IS a
// type; when both names have already been declared as values, the
// declaration reading is impossible and the statement is really a
// multiplication / bitwise-and.
//
// The test is one-sided on purpose: we rewrite only on positive
// evidence (both names seen as value declarations on the way down),
// so every shape we cannot classify keeps the parser's reading.
//
// Scope: the STATEMENT form only. The same mis-fold inside a call's
// ParenGroup (`f(a * b, c)`, comma right-context) strands the whole
// statement as unfolded tokens instead of producing a VarDecl, so
// there is nothing here to rewrite — that one needs a parser-side
// arg-list-vs-param-list marker.

// Names declared per enclosing AST scope, innermost last. A FUNCTION
// name is recorded too (#2750) but flagged, so the #230 rescue's
// "declared as a VALUE" evidence stays exactly what it was.
struct DeclaredName {
    std::string_view name;
    bool is_function = false;
    // #3261 — a class, enumeration or alias: hides a value of an outer
    // frame, not one of its own ([basic.scope.hiding]).
    bool is_type = false;
};
using ValueScopes = std::vector<std::vector<DeclaredName>>;

// A node whose ParamList's parameters are in scope in a body it also
// holds, so they belong in ITS frame, one above the body's.
bool owns_param_scope(NodeKind k) {
    return k == NodeKind::FuncDef
        || k == NodeKind::CtorDef
        || k == NodeKind::LambdaExpr
        || k == NodeKind::RequiresExpr;
}

bool opens_value_scope(NodeKind k, NodeKind parent) {
    return k == NodeKind::Root
        || k == NodeKind::Block
        || k == NodeKind::ClassBody
        || k == NodeKind::NamespaceBody
        // Holds the ParamList, so params land one frame above the body.
        || owns_param_scope(k)
        // Every OTHER parameter list — a prototype's `void g(int X);`,
        // a function type's `int (*fp)(int X)`, a deduction guide's —
        // scopes its names to itself (#2750): they must not read as
        // values declared in the enclosing scope.
        || (k == NodeKind::ParamList && !owns_param_scope(parent));
}

// The name a value declaration introduces: the first NameRef past the
// type slot (children[0]). Empty for every other node.
std::string_view declared_value_name(const Node& n) {
    if (n.kind != NodeKind::VarDecl && n.kind != NodeKind::ParamDecl) {
        return {};
    }
    for (std::size_t i = 1; i < n.children.size(); ++i) {
        const Node* c = n.children[i].get();
        if (c && c->kind == NodeKind::NameRef) return c->text;
    }
    return {};
}

bool is_known_value(const ValueScopes& scopes, std::string_view name) {
    if (name.empty()) return false;
    for (std::size_t k = scopes.size(); k-- > 0;) {
        bool hidden = false;
        for (const DeclaredName& declared : scopes[k]) {
            if (declared.name != name || declared.is_function) continue;
            if (!declared.is_type) return true;
            hidden = true;
        }
        if (hidden) return false;
    }
    return false;
}

// Matches `VarDecl(PointerType|ReferenceType(NameRef), NameRef)` with
// no initializer — exactly what pointer-type / reference-type leave
// behind for `a * b;` / `a & b;`. Returns the binary operator the
// source spelled (reference-type keeps the `&` / `&&` spelling in
// `punct_id`), or Invalid when the shape doesn't match.
PunctuatorId mis_folded_binary_op(const Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.children.size() != 2) {
        return PunctuatorId::Invalid;
    }
    const Node* ty = vd.children[0].get();
    const Node* name = vd.children[1].get();
    if (!ty || !name || name->kind != NodeKind::NameRef) {
        return PunctuatorId::Invalid;
    }
    if (ty->children.size() != 1) return PunctuatorId::Invalid;
    const Node* base = ty->children[0].get();
    if (!base || base->kind != NodeKind::NameRef) {
        return PunctuatorId::Invalid;
    }
    if (ty->kind == NodeKind::PointerType) return PunctuatorId::Star;
    if (ty->kind == NodeKind::ReferenceType
        && (ty->punct_id == PunctuatorId::Amp
            || ty->punct_id == PunctuatorId::LogicalAnd)) {
        return ty->punct_id;
    }
    return PunctuatorId::Invalid;
}

// `VarDecl(Ptr/Ref(NameRef a), NameRef b)` → `ExprStmt(BinaryOp(op, a, b))`.
// Steals both NameRefs out of `vd`, which the caller then drops.
NodePtr expr_stmt_from_decl(Node& vd, PunctuatorId op) {
    auto bin = make_node(NodeKind::BinaryOp, vd);
    bin->punct_id = op;
    bin->children.push_back(std::move(vd.children[0]->children[0]));
    bin->children.push_back(std::move(vd.children[1]));
    auto stmt = make_node(NodeKind::ExprStmt, vd);
    stmt->children.push_back(std::move(bin));
    return stmt;
}

// #3229 — the braced twin: `a * K{1};` folds as
// `VarDecl(PointerType(NameRef a), NameRef K, InitList)`, a pointer `K`
// list-initialised. With `a` a value the declaration reading is gone
// ([stmt.ambig]/1 needs `a` to be a type) and `K{1}` is the right
// operand, the CallExpr-over-InitList the parser builds for a braced
// construction everywhere else.
bool is_mis_folded_braced_product(const Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.is_pack
        || vd.children.size() != 3) {
        return false;
    }
    const Node* ty = vd.children[0].get();
    const Node* name = vd.children[1].get();
    const Node* init = vd.children[2].get();
    return ty && name && init && ty->kind == NodeKind::PointerType
        && ty->children.size() == 1 && ty->children[0]
        && ty->children[0]->kind == NodeKind::NameRef
        && name->kind == NodeKind::NameRef
        && init->kind == NodeKind::InitList;
}

// `VarDecl(PointerType(a), K, InitList)` → `ExprStmt(BinaryOp(*, a,
// CallExpr(K, InitList)))`. Steals the nodes out of `vd`.
NodePtr braced_product_from_decl(Node& vd) {
    auto call = make_node(NodeKind::CallExpr, *vd.children[1]);
    call->children.push_back(std::move(vd.children[1]));
    call->children.push_back(std::move(vd.children[2]));
    auto bin = make_node(NodeKind::BinaryOp, vd);
    bin->punct_id = PunctuatorId::Star;
    bin->children.push_back(std::move(vd.children[0]->children[0]));
    bin->children.push_back(std::move(call));
    auto stmt = make_node(NodeKind::ExprStmt, vd);
    stmt->children.push_back(std::move(bin));
    return stmt;
}

// A second declarator minted by `multi-decl` from the SAME statement:
// `a * b, c;` splits into `VarDecl(PointerType(a), b)` followed by
// `VarDecl(NameRef a, c)`. The head rewrite above only reaches the
// first declarator, so the second one keeps declaring `c` an object of
// type `a` — SHADOWING the outer `c` and silently changing what every
// later read of `c` in this block means (#563 leg 1). Same one-sided
// evidence as the head: the type slot must name a value we have seen
// declared, and so must the declarator.
//
// #3229 — a CALL as the later operand, `a * b, fn(2);`: multi-decl makes
// it the direct-initialised `VarDecl(a, fn, ParenExpr(2))` (several
// arguments: `ParenGroup(ArgList(…))`); with `fn` a function or a value
// that is the call `fn(2)`.
bool is_comma_continuation(const Node& n, std::string_view head,
                           const ValueScopes& scopes) {
    if (n.kind != NodeKind::VarDecl || n.is_pack
        || (n.children.size() != 2 && n.children.size() != 3)) {
        return false;
    }
    const Node* ty = n.children[0].get();
    const Node* nm = n.children[1].get();
    if (!ty || !nm || ty->kind != NodeKind::NameRef || ty->text != head
        || nm->kind != NodeKind::NameRef) {
        return false;
    }
    if (n.children.size() == 2) return is_known_value(scopes, nm->text);
    // The head is a value, so nothing in this statement declares: the
    // parenthesised operand is a call or, for a type `fn`, a functional
    // cast (`a * b, fn(2);` constructs a temporary).
    const Node* init = n.children[2].get();
    return init
        && (init->kind == NodeKind::ParenExpr
            || init->kind == NodeKind::InitList      // `a * b, Ty{1, 2};`
            || (init->kind == NodeKind::ParenGroup
                && init->children.size() == 1 && init->children[0]
                && init->children[0]->kind == NodeKind::ArgList));
}

// `a * b, fz();`: the empty parentheses make the replayed declarator a
// function declaration, `FuncDecl(NameRef a, NameRef fz, ParamList)`;
// with the head a value it is the call `fz()`.
bool is_empty_call_continuation(const Node& n, std::string_view head) {
    return n.kind == NodeKind::FuncDecl && n.children.size() == 3
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && n.children[0]->text == head && n.children[1]
        && n.children[1]->kind == NodeKind::NameRef && n.children[2]
        && n.children[2]->kind == NodeKind::ParamList
        && n.children[2]->children.empty()
        && n.keyword_id == KeywordId::Invalid && !n.is_volatile_method
        && n.punct_id == PunctuatorId::Invalid && !n.is_noexcept
        && !n.is_defaulted && !n.is_deleted && !n.is_pure_virtual
        && !n.is_final;
}

// The operand a continuation accepted above stands for: the name, or
// the call `fn(args)` of its parenthesised initializer.
NodePtr comma_continuation_operand(Node& n) {
    if (n.kind == NodeKind::FuncDecl) {
        auto call = make_node(NodeKind::CallExpr, *n.children[1]);
        auto args = make_node(NodeKind::ArgList, *n.children[2]);
        call->children.push_back(std::move(n.children[1]));
        call->children.push_back(std::move(args));
        return call;
    }
    if (n.children.size() == 2) return std::move(n.children[1]);
    Node& init = *n.children[2];
    NodePtr args;
    if (init.kind == NodeKind::InitList) {
        args = std::move(n.children[2]);
    } else if (init.kind == NodeKind::ParenGroup) {
        args = std::move(init.children[0]);
    } else {
        args = make_node(NodeKind::ArgList, init);
        args->children.push_back(std::move(init.children[0]));
    }
    auto call = make_node(NodeKind::CallExpr, *n.children[1]);
    call->children.push_back(std::move(n.children[1]));
    call->children.push_back(std::move(args));
    return call;
}

// Absorb the continuation declarators that follow the just-rescued
// `ExprStmt` at `i` into the comma expression the source spelled:
// `ExprStmt(a * b)` + `VarDecl(a, c)` → `ExprStmt(CommaExpr(a * b, c))`.
void absorb_comma_continuations(ChildList& children, std::size_t i,
                                std::string_view head,
                                const ValueScopes& scopes) {
    Node& stmt = *children[i];
    std::vector<NodePtr> tail;
    std::size_t j = i + 1;
    for (; j < children.size(); ++j) {
        Node* n = children[j].get();
        if (!n || (!is_comma_continuation(*n, head, scopes)
                   && !is_empty_call_continuation(*n, head))) break;
        tail.push_back(comma_continuation_operand(*n));
    }
    if (tail.empty()) return;
    auto comma = make_node(NodeKind::CommaExpr, stmt);
    comma->children.push_back(std::move(stmt.children[0]));
    for (auto& e : tail) comma->children.push_back(std::move(e));
    stmt.children[0] = std::move(comma);
    stmt.children.refresh_kind(0);
    children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                   children.begin() + static_cast<std::ptrdiff_t>(j));
}

// #3275 — the last operand when no declarator starts it. In `a * b, fn(2) +
// 1;` multi-decl replays the head and leaves `NameRef a, NameRef fn,
// ExprStmt((2) + 1)`; a template-id or a qualified name behind the comma,
// `a * b, N::nf(2);`, keeps even the head loose, `PointerType(a), NameRef b,
// `,`, QualifiedName, ExprStmt((2))`. Loose nodes in a block mean nothing,
// so with the head a value the pieces can only be the operand the source
// spelled.
bool is_comma(const Node* n) {
    return n && n->kind == NodeKind::TokenPunct
        && n->punct_id == PunctuatorId::Comma;
}

bool is_callee_name(const Node* n) {
    return n && (n->kind == NodeKind::NameRef
                 || n->kind == NodeKind::QualifiedName
                 || n->kind == NodeKind::TemplateId);
}

// The slot of the parenthesised group that opens `e` in the source, through
// the operands on its left edge; null when something else opens it.
NodePtr* leading_paren(NodePtr& e) {
    NodePtr* at = &e;
    while (*at) {
        switch ((*at)->kind) {
            case NodeKind::ParenExpr:
                return (*at)->children.size() == 1 && (*at)->children[0]
                    ? at : nullptr;
            case NodeKind::BinaryOp:
            case NodeKind::CommaExpr:
            case NodeKind::TernaryExpr:
            case NodeKind::MemberAccess:
            case NodeKind::SubscriptExpr:
                if ((*at)->children.empty()) return nullptr;
                at = &(*at)->children[0];
                break;
            default:
                return nullptr;
        }
    }
    return nullptr;
}

// One operand of the run: `at` is its expression (inside an ExprStmt for the
// last one), `callee` the index of the name in front of it, if split off.
struct SplitOperand {
    static constexpr std::size_t kNone = static_cast<std::size_t>(-1);
    std::size_t callee = kNone;
    std::size_t at = 0;
    std::size_t end = 0;       // past the operand, and past the last one's `;`
};

// `(9, 4)` behind a callee name keeps its group: `ParenGroup(ArgList)`.
bool is_argument_group(const Node& n) {
    return n.kind == NodeKind::ParenGroup && n.children.size() == 1
        && n.children[0] && n.children[0]->kind == NodeKind::ArgList;
}

// The operands from `k` to the end of the statement, `e, fn (3) + 1, …;`.
// Empty for any other run of nodes.
std::vector<SplitOperand> split_operands(ChildList& children, std::size_t k) {
    std::vector<SplitOperand> out;
    for (;; k += 2) {                                   // operand, `,`
        if (k >= children.size() || !children[k]) return {};
        SplitOperand op;
        op.at = k;
        if (is_callee_name(children[k].get()) && k + 1 < children.size()
            && children[k + 1] && !is_comma(children[k + 1].get())) {
            op.callee = k;
            op.at = ++k;
        }
        op.end = op.at + 1;
        Node& n = *children[op.at];
        if (op.callee != SplitOperand::kNone && is_argument_group(n)) {
            const Node* next =
                op.end < children.size() ? children[op.end].get() : nullptr;
            const bool ends = is_semicolon(next);
            if (!ends && !is_comma(next)) return {};
            if (ends) ++op.end;
            out.push_back(op);
            if (ends) return out;
            continue;
        }
        const bool last = n.kind == NodeKind::ExprStmt;
        if (last && (n.children.size() != 1 || !n.children[0])) return {};
        if (!last && !rules::is_expr_kind(n.kind)) return {};
        if (op.callee != SplitOperand::kNone
            && !leading_paren(last ? n.children[0] : children[op.at])) {
            return {};
        }
        out.push_back(op);
        if (last) return out;
        if (k + 1 >= children.size() || !is_comma(children[k + 1].get())) {
            return {};
        }
    }
}

NodePtr take_split_operand(ChildList& children, const SplitOperand& op) {
    NodePtr e = std::move(children[op.at]);
    if (e->kind == NodeKind::ExprStmt) {
        NodePtr inner = std::move(e->children[0]);
        e = std::move(inner);
    }
    if (op.callee == SplitOperand::kNone) return e;
    if (is_argument_group(*e)) {
        auto whole = make_node(NodeKind::CallExpr, *children[op.callee]);
        whole->children.push_back(std::move(children[op.callee]));
        whole->children.push_back(std::move(e->children[0]));
        return whole;
    }
    NodePtr* paren = leading_paren(e);
    auto args = make_node(NodeKind::ArgList, **paren);
    NodePtr inside = std::move((*paren)->children[0]);
    if (inside->kind == NodeKind::CommaExpr) {
        for (auto& a : inside->children) args->children.push_back(std::move(a));
    } else {
        args->children.push_back(std::move(inside));
    }
    auto call = make_node(NodeKind::CallExpr, *children[op.callee]);
    call->children.push_back(std::move(children[op.callee]));
    call->children.push_back(std::move(args));
    *paren = std::move(call);
    return e;
}

// Append `ops` to the expression statement at `i` and drop the nodes behind
// it that they were read from.
void append_split_operands(ChildList& children, std::size_t i,
                           const std::vector<SplitOperand>& ops) {
    Node& stmt = *children[i];
    if (stmt.children[0]->kind != NodeKind::CommaExpr) {
        auto comma = make_node(NodeKind::CommaExpr, stmt);
        comma->children.push_back(std::move(stmt.children[0]));
        stmt.children[0] = std::move(comma);
        stmt.children.refresh_kind(0);
    }
    const std::size_t end = ops.back().end;
    for (const SplitOperand& op : ops) {
        stmt.children[0]->children.push_back(take_split_operand(children, op));
    }
    children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                   children.begin() + static_cast<std::ptrdiff_t>(end));
}

// The replayed head `NameRef a` after the statement rescued at `i`.
void absorb_split_operands(ChildList& children, std::size_t i,
                          std::string_view head) {
    if (i + 1 >= children.size() || !children[i + 1]
        || children[i + 1]->kind != NodeKind::NameRef
        || children[i + 1]->text != head) return;
    const auto ops = split_operands(children, i + 2);
    if (!ops.empty()) append_split_operands(children, i, ops);
}

// `PointerType(a), NameRef b, `,`, …` at `i`: the head itself is loose.
bool rescue_loose_product(ChildList& children, std::size_t i,
                          const ValueScopes& scopes) {
    if (i + 3 >= children.size()) return false;
    Node* ty = children[i].get();
    const Node* b = children[i + 1].get();
    const Node* comma = children[i + 2].get();
    if (!ty || !b || ty->children.size() != 1 || !ty->children[0]
        || ty->children[0]->kind != NodeKind::NameRef
        || b->kind != NodeKind::NameRef || !is_comma(comma)) return false;
    PunctuatorId op = PunctuatorId::Star;
    if (ty->kind == NodeKind::ReferenceType) {
        op = ty->punct_id;
        if (op != PunctuatorId::Amp && op != PunctuatorId::LogicalAnd) {
            return false;
        }
    } else if (ty->kind != NodeKind::PointerType) {
        return false;
    }
    if (!is_known_value(scopes, ty->children[0]->text)
        || !is_known_value(scopes, b->text)) return false;
    const auto ops = split_operands(children, i + 3);
    if (ops.empty()) return false;
    auto bin = make_node(NodeKind::BinaryOp, *ty);
    bin->punct_id = op;
    bin->children.push_back(std::move(ty->children[0]));
    bin->children.push_back(std::move(children[i + 1]));
    auto stmt = make_node(NodeKind::ExprStmt, *ty);
    stmt->children.push_back(std::move(bin));
    children[i] = std::move(stmt);
    children.refresh_kind(i);
    append_split_operands(children, i, ops);
    return true;
}

// ---- `f(*p)() = e;` — declarator-vs-call rescue (#2750) ----
//
// `Name (ptr-declarator)(…) = e;` at statement start is a DECLARATION
// only when `Name` is a type ([stmt.ambig]/1). The parser cannot ask
// (func-call.cpp's #2733 gate and grouped-declarator both decide from
// the token shape), so with `f` a FUNCTION it folds
// `f(*p)() = 4;` into `VarDecl(PointerType(FunctionType(NameRef f,
// ParamList)), NameRef p, IntegerLit 4)` — a new local `p` shadowing
// the global, and none of the calls run. Undo that here, before
// `build_scopes` registers the phantom `p`.
//
// One-sided, on TWO independent pieces of evidence: the head name is
// visible as a function or variable on the way down (`ValueScopes`),
// AND nothing anywhere in the translation unit declares that name a
// type (`TypeNames`, collected up front). The second one is what keeps
// a type that shadows the function — a template parameter, a member
// typedef, a block-scope class, a reopened namespace's class — on the
// declaration reading without modelling any of those scopes.
using TypeNames = std::unordered_set<std::string_view>;

// The name a declaration introduces as a TYPE (or may introduce: a
// using-declaration can name either, and counts). Empty otherwise.
void add_declared_type_name(const Node& n, TypeNames& out) {
    auto add_last_component = [&](const Node* c) {
        if (!c) return;
        if (c->kind == NodeKind::QualifiedName && !c->children.empty()) {
            c = c->children.back().get();
        }
        if (c && c->kind == NodeKind::NameRef && !c->text.empty()) {
            out.insert(c->text);
        }
    };
    switch (n.kind) {
        case NodeKind::ClassDecl:
        case NodeKind::EnumDecl:
        case NodeKind::UsingAliasDecl:
        case NodeKind::UsingDecl:
            if (!n.children.empty()) add_last_component(n.children[0].get());
            return;
        case NodeKind::TypedefDecl:
            for (std::size_t i = 1; i < n.children.size(); ++i) {
                add_last_component(n.children[i].get());
            }
            return;
        case NodeKind::TemplateTypeParam:
        case NodeKind::TemplateTemplateParam:
        // A CONSTRAINED type parameter (`template <C T>`,
        // `template <Same<int> T>`) folds to the non-type shape
        // `(NameRef C, NameRef T)`; collecting a real non-type
        // parameter's name only makes the rescue more conservative.
        case NodeKind::TemplateNonTypeParam:
            for (const auto& c : n.children) {
                if (c && c->kind == NodeKind::NameRef && !c->text.empty()) {
                    out.insert(c->text);
                }
            }
            return;
        case NodeKind::NameRef:
            // An elaborated-type-specifier `struct X` / `class X` /
            // `union X` keeps its class-key here (#1825) and may be the
            // ONLY declaration of `X` ([dcl.type.elab]/2). `enum X` is
            // unmarked: it must name an EnumDecl, collected above.
            if ((n.keyword_id == KeywordId::Struct
                 || n.keyword_id == KeywordId::Class
                 || n.keyword_id == KeywordId::Union)
                && !n.text.empty()) {
                out.insert(n.text);
            }
            return;
        default:
            return;
    }
}

void collect_type_names(const Node& n, TypeNames& out) {
    add_declared_type_name(n, out);
    for (const auto& c : n.children) {
        if (c) collect_type_names(*c, out);
    }
}

// The name a FuncDef / FuncDecl introduces (an unqualified NameRef in
// slot 1 — an out-of-line `S::f` or an operator declares nothing new
// for ordinary lookup at this point). Empty for every other node.
std::string_view declared_function_name(const Node& n) {
    if ((n.kind != NodeKind::FuncDef && n.kind != NodeKind::FuncDecl)
        || n.children.size() < 2 || !n.children[1]
        || n.children[1]->kind != NodeKind::NameRef) {
        return {};
    }
    return n.children[1]->text;
}

// Every name a FuncDef / FuncDecl or a VarDecl in the translation unit
// introduces, members included (#2811): a function, or a variable that a
// call can go through — a static data member of function-pointer type,
// `static Fn (*h)(int);`. A parameter is not counted.
void collect_value_names(const Node& n, TypeNames& out) {
    if (std::string_view fn = declared_function_name(n); !fn.empty()) {
        out.insert(fn);
    }
    if (n.kind == NodeKind::VarDecl) {
        if (std::string_view v = declared_value_name(n); !v.empty()) {
            out.insert(v);
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_value_names(*c, out);
    }
}

bool is_known_value_or_function(const ValueScopes& scopes,
                                std::string_view name) {
    if (name.empty()) return false;
    for (const auto& frame : scopes) {
        for (const DeclaredName& declared : frame) {
            if (declared.name == name && !declared.is_type) return true;
        }
    }
    return false;
}

// #2811 — `N::h(*p)() = 42;`, `S::h(*p)() = 42;`: a head qualified by a
// namespace or a class, `QualifiedName(N, h)`, whose last component is a
// plain name. Its frame is gone by the time a block uses it, so the
// evidence is TU-wide instead (`collect_value_names`): the last component
// is declared as a function or a variable somewhere and as a type nowhere.
bool qualified_function_head(const Node& head) {
    return head.kind == NodeKind::QualifiedName && head.children.size() >= 2
        && head.children.back()
        && head.children.back()->kind == NodeKind::NameRef;
}

// Matches the parser's declaration reading of `head(D)(args) = init;`:
//   VarDecl( Ptr|Ref&( … FunctionType(NameRef head, ParamList) … ),
//            NameRef p, init )
// where every step between the VarDecl's type and the FunctionType is
// a `*` or an `&` (the declarator's ptr-operators, outside-in from the
// TYPE, i.e. inside-out from `p`), every parameter is a lone unnamed
// type NAME (`(x, y)` — a name that is also an expression), and the
// initialiser is an expression, not a braced list. Returns the head
// NameRef, or nullptr.
const Node* call_declarator_head(const Node& vd) {
    if (vd.kind != NodeKind::VarDecl || vd.is_pack
        || vd.children.size() != 3 || !vd.children[0] || !vd.children[1]
        || !vd.children[2]
        || vd.children[1]->kind != NodeKind::NameRef
        || vd.children[2]->kind == NodeKind::InitList) {
        return nullptr;
    }
    const Node* t = vd.children[0].get();
    std::size_t steps = 0;
    while (t && t->children.size() == 1
           && (t->kind == NodeKind::PointerType
               || (t->kind == NodeKind::ReferenceType
                   && t->punct_id == PunctuatorId::Amp))) {
        t = t->children[0].get();
        ++steps;
    }
    if (steps == 0 || !t || t->kind != NodeKind::FunctionType
        || t->children.size() != 2 || !t->children[0] || !t->children[1]
        || (t->children[0]->kind != NodeKind::NameRef
            && !qualified_function_head(*t->children[0]))
        || t->children[1]->kind != NodeKind::ParamList) {
        return nullptr;
    }
    for (const auto& pd : t->children[1]->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack
            || pd->children.size() != 1 || !pd->children[0]
            || (pd->children[0]->kind != NodeKind::NameRef
                && pd->children[0]->kind != NodeKind::QualifiedName)) {
            return nullptr;
        }
    }
    return t->children[0].get();
}

NodePtr make_expr_node(NodeKind k, const Node& src) {
    auto n = make_node(k, src);
    n->tu_order = src.tu_order;
    n->tu_index = src.tu_index;
    return n;
}

// `VarDecl(…FunctionType(head, ParamList(ParamDecl(a)…)), p, init)` →
// `ExprStmt(BinaryOp(=, CallExpr(CallExpr(head, ArgList(*…p)),
// ArgList(a…)), init))`. Steals every name and the initialiser out of
// `vd`, which the caller then drops.
NodePtr call_expr_stmt_from_decl(Node& vd) {
    std::vector<PunctuatorId> ops;  // outside-in from the type
    Node* t = vd.children[0].get();
    while (t->kind != NodeKind::FunctionType) {
        ops.push_back(t->kind == NodeKind::PointerType ? PunctuatorId::Star
                                                       : PunctuatorId::Amp);
        t = t->children[0].get();
    }
    // The ptr-operator nearest `p` is the OUTERMOST type step, so it
    // applies to `p` first: `T (*&p)()` is a reference to a pointer,
    // and the call reads `f(*&p)()`.
    NodePtr operand = std::move(vd.children[1]);
    for (PunctuatorId op : ops) {
        auto u = make_expr_node(NodeKind::UnaryOp, vd);
        u->punct_id = op;
        u->children.push_back(std::move(operand));
        operand = std::move(u);
    }
    auto inner_args = make_expr_node(NodeKind::ArgList, vd);
    inner_args->children.push_back(std::move(operand));
    auto inner = make_expr_node(NodeKind::CallExpr, vd);
    inner->children.push_back(std::move(t->children[0]));
    inner->children.push_back(std::move(inner_args));

    auto outer_args = make_expr_node(NodeKind::ArgList, vd);
    for (auto& pd : t->children[1]->children) {
        outer_args->children.push_back(std::move(pd->children[0]));
    }
    auto outer = make_expr_node(NodeKind::CallExpr, vd);
    outer->children.push_back(std::move(inner));
    outer->children.push_back(std::move(outer_args));

    auto assign = make_expr_node(NodeKind::BinaryOp, vd);
    assign->punct_id = PunctuatorId::Assign;
    assign->children.push_back(std::move(outer));
    assign->children.push_back(std::move(vd.children[2]));
    auto stmt = make_expr_node(NodeKind::ExprStmt, vd);
    stmt->children.push_back(std::move(assign));
    return stmt;
}

// `f(*p)() = 4, x = 2, y;` — `multi-decl` replays the head `f` as the
// type of every later declarator: `VarDecl(NameRef f, NameRef x, 2)`,
// `VarDecl(NameRef f, NameRef y)`. With `f` proven not a type those are
// the comma expression's later operands; fold the simple ones back in
// (a declarator with its own `(…)` matches `call_declarator_head` on
// its own and becomes the next statement).
void absorb_call_comma_continuations(ChildList& children, std::size_t i,
                                     std::string_view head) {
    Node& stmt = *children[i];
    std::vector<NodePtr> tail;
    std::size_t j = i + 1;
    for (; j < children.size(); ++j) {
        Node* n = children[j].get();
        if (!n || n->kind != NodeKind::VarDecl || n->is_pack
            || (n->children.size() != 2 && n->children.size() != 3)
            || !n->children[0] || n->children[0]->kind != NodeKind::NameRef
            || n->children[0]->text != head || !n->children[1]
            || n->children[1]->kind != NodeKind::NameRef
            || (n->children.size() == 3
                && (!n->children[2]
                    || n->children[2]->kind == NodeKind::InitList))) {
            break;
        }
        if (n->children.size() == 2) {
            tail.push_back(std::move(n->children[1]));
        } else {
            auto assign = make_expr_node(NodeKind::BinaryOp, *n);
            assign->punct_id = PunctuatorId::Assign;
            assign->children.push_back(std::move(n->children[1]));
            assign->children.push_back(std::move(n->children[2]));
            tail.push_back(std::move(assign));
        }
    }
    if (tail.empty()) return;
    auto comma = make_expr_node(NodeKind::CommaExpr, stmt);
    comma->children.push_back(std::move(stmt.children[0]));
    for (auto& e : tail) comma->children.push_back(std::move(e));
    stmt.children[0] = std::move(comma);
    stmt.children.refresh_kind(0);
    children.erase(children.begin() + static_cast<std::ptrdiff_t>(i + 1),
                   children.begin() + static_cast<std::ptrdiff_t>(j));
}

// The parser retains explicit-instantiation keywords as siblings of the
// class declaration. Preserve that source fact once, before semantic copies.
// Only namespace declaration lists admit this syntax; `extern template`
// declares an instantiation without requiring its definitions here.
void mark_explicit_class_instantiations(Node& node) {
    if (node.kind == NodeKind::Root || node.kind == NodeKind::NamespaceBody) {
        for (std::size_t i = 1; i < node.children.size(); ++i) {
            Node* c = node.children[i].get();
            const Node* head = node.children[i - 1].get();
            const Node* before = i >= 2 ? node.children[i - 2].get() : nullptr;
            if (!c || c->kind != NodeKind::ClassDecl
                || c->children.size() != 1 || !c->children[0]
                || (c->children[0]->kind != NodeKind::TemplateId
                    && c->children[0]->kind != NodeKind::QualifiedName)
                || !head || head->kind != NodeKind::TokenKw
                || head->keyword_id != KeywordId::Template
                || (before && before->kind == NodeKind::TokenKw
                    && before->keyword_id == KeywordId::Extern)) continue;
            c->is_explicit_class_instantiation = true;
        }
    }
    if (node.kind == NodeKind::Root || node.kind == NodeKind::NamespaceBody
        || node.kind == NodeKind::NamespaceDecl) {
        for (auto& child : node.children) {
            if (child) mark_explicit_class_instantiations(*child);
        }
    }
}

// #2883 — [temp.explicit]/3,/8: in an explicit instantiation of a
// function template the declarator names the specialisation by a
// template-id OR, when every template argument is deduced, by the bare
// template-name: `template int tw(int);` is `template int tw<>(int);`.
// The parser keeps both as a FuncDecl behind a loose `template` keyword
// (`extern template` alike), and only the template-id spelling stays out
// of the scope builder's hands — the bare name was registered as a NEW
// non-template function `int tw(int)` that won every call over the
// template and had no body. A namespace-scope FuncDecl directly behind
// that keyword with an unqualified plain-name declarator can only be
// such an instantiation (a non-template function is never explicitly
// instantiated, an explicit specialisation keeps its `template<>` list,
// and a member function needs a qualified declarator), so it is spelled
// as the `tw<>` it is. A qualified declarator (`template void
// A<int>::f();` — possibly a non-template member of a class template) is
// left as written: it registers no declaration of its own.
void mark_deduced_function_instantiations(Node& node) {
    if (node.kind == NodeKind::Root || node.kind == NodeKind::NamespaceBody) {
        for (std::size_t i = 1; i < node.children.size(); ++i) {
            Node* c = node.children[i].get();
            const Node* head = node.children[i - 1].get();
            if (!c || c->kind != NodeKind::FuncDecl
                || c->children.size() < 2 || !c->children[1]
                || c->children[1]->kind != NodeKind::NameRef
                || !head || head->kind != NodeKind::TokenKw
                || head->keyword_id != KeywordId::Template) continue;
            NodePtr name = std::move(c->children[1]);
            auto tid = make_node(NodeKind::TemplateId, *name);
            tid->tu_order = name->tu_order;
            tid->tu_index = name->tu_index;
            auto args = make_node(NodeKind::TemplateArgList, *name);
            args->tu_order = name->tu_order;
            args->tu_index = name->tu_index;
            tid->children.push_back(std::move(name));
            tid->children.push_back(std::move(args));
            c->children[1] = std::move(tid);
            c->children.refresh_kind(1);
        }
    }
    if (node.kind == NodeKind::Root || node.kind == NodeKind::NamespaceBody
        || node.kind == NodeKind::NamespaceDecl) {
        for (auto& child : node.children) {
            if (child) mark_deduced_function_instantiations(*child);
        }
    }
}

// ---- `int h(int(x))` — a parenthesised parameter NAME ----
//
// [dcl.ambig.res]/3: in a parameter-declaration-clause, `T(x)` declares
// a parameter of function type `T(x)` only when `x` is a type-name;
// otherwise the parentheses enclose the declarator, and `x` is a
// parameter of type `T`. The parser cannot ask (func-param-rescue's
// #968 arm builds the function-type reading from the token shape, as
// `int h(void (T))` needs), so `int h(int(x)) { return x; }` got an
// unnamed `int (*)(x)` parameter and `x` in the body was undeclared.
// Undo it when nothing anywhere in the translation unit declares `x` a
// type (`TypeNames`) — a template parameter `x` keeps the function
// type. `void(x)` is left alone: it has no object reading.
void rescue_parenthesized_param_name(Node& pd, const TypeNames& types) {
    if (pd.kind != NodeKind::ParamDecl || pd.children.size() != 1) return;
    Node* ptr = pd.children[0].get();
    if (!ptr || ptr->kind != NodeKind::PointerType
        || ptr->children.size() != 1) return;
    Node* fn = ptr->children[0].get();
    if (!fn || fn->kind != NodeKind::FunctionType
        || fn->children.size() != 2 || !fn->children[0]
        || !fn->children[1]) return;
    const Node& ret = *fn->children[0];
    if (ret.kind == NodeKind::BuiltinType
        && ret.keyword_id == KeywordId::Void) return;
    Node& list = *fn->children[1];
    if (list.kind != NodeKind::ParamList || list.children.size() != 1
        || !list.children[0]) return;
    const Node& inner = *list.children[0];
    if (inner.kind != NodeKind::ParamDecl || inner.children.size() != 1
        || !inner.children[0]) return;
    const Node& name = *inner.children[0];
    if (name.kind != NodeKind::NameRef || name.text.empty()
        || name.keyword_id != KeywordId::Invalid
        || types.count(name.text)) return;
    NodePtr type = std::move(fn->children[0]);
    NodePtr id = std::move(list.children[0]->children[0]);
    pd.children.clear();
    pd.children.push_back(std::move(type));
    pd.children.push_back(std::move(id));
}

// The types a declaration statement of a block names: `struct a {…};`,
// `enum a {…};`, `using a = …;`, `typedef … a;`. Asked before the node's own
// frame opens, so they land in the block's.
void add_block_type_names(const Node& n, NodeKind parent, ValueScopes& scopes) {
    if (parent != NodeKind::Block || scopes.empty()
        || (n.kind != NodeKind::ClassDecl && n.kind != NodeKind::EnumDecl
            && n.kind != NodeKind::UsingAliasDecl
            && n.kind != NodeKind::TypedefDecl)) return;
    TypeNames names;
    add_declared_type_name(n, names);
    for (std::string_view name : names) {
        scopes.back().push_back({name, false, true});
    }
}

void walk_decl_stmts(Node& node, NodeKind parent, ValueScopes& scopes,
                     const TypeNames& types, const TypeNames& values) {
    // A function's name belongs to the ENCLOSING scope, so it is
    // recorded before a FuncDef opens its own frame (#2750).
    if (std::string_view fn = declared_function_name(node);
        !fn.empty() && !scopes.empty()) {
        scopes.back().push_back({fn, true});
    }
    const bool frame = opens_value_scope(node.kind, parent);
    if (frame) scopes.emplace_back();
    if (std::string_view name = declared_value_name(node);
        !name.empty() && !scopes.empty()) {
        scopes.back().push_back({name, false});
    }
    add_block_type_names(node, parent, scopes);

    // Children in source order, so a candidate only sees the value
    // declarations that precede it.
    auto& children = node.children;
    for (std::size_t i = 0; i < children.size(); ++i) {
        Node* c = children[i].get();
        if (!c) continue;
        const PunctuatorId op = mis_folded_binary_op(*c);
        if (op != PunctuatorId::Invalid
            && is_known_value(scopes, c->children[0]->children[0]->text)
            && is_known_value(scopes, c->children[1]->text)) {
            const std::string_view head = c->children[0]->children[0]->text;
            children[i] = expr_stmt_from_decl(*c, op);
            children.refresh_kind(i);
            absorb_comma_continuations(children, i, head, scopes);
            if (node.kind == NodeKind::Block) {
                absorb_split_operands(children, i, head);
            }
            c = children[i].get();
        } else if (node.kind == NodeKind::Block
                   && rescue_loose_product(children, i, scopes)) {
            c = children[i].get();
        } else if (node.kind == NodeKind::Block
                   && is_mis_folded_braced_product(*c)
                   && !types.count(c->children[0]->children[0]->text)
                   && is_known_value(scopes,
                                     c->children[0]->children[0]->text)) {
            children[i] = braced_product_from_decl(*c);
            children.refresh_kind(i);
            c = children[i].get();
        } else if (node.kind == NodeKind::Block) {
            const Node* head = call_declarator_head(*c);
            const bool qualified = head && qualified_function_head(*head);
            if (qualified) head = head->children.back().get();
            if (head && !types.count(head->text)
                && (qualified ? values.count(head->text) != 0
                              : is_known_value_or_function(scopes,
                                                           head->text))) {
                const std::string_view name = qualified ? std::string_view{}
                                                        : head->text;
                children[i] = call_expr_stmt_from_decl(*c);
                children.refresh_kind(i);
                absorb_call_comma_continuations(children, i, name);
                c = children[i].get();
            }
        }
        if (c->kind == NodeKind::ParamDecl) {
            rescue_parenthesized_param_name(*c, types);
        }
        // A ParenGroup is transparent for parameter ownership: a
        // requires-expression keeps its ParamList inside one,
        // `RequiresExpr(ParenGroup(ParamList…), Block)`.
        walk_decl_stmts(*c,
                        node.kind == NodeKind::ParenGroup ? parent
                                                          : node.kind,
                        scopes, types, values);
        adjust_function_type_parameters(*c);
    }

    if (frame) scopes.pop_back();
}

}  // namespace

// Contract in the header.
void adjust_function_type_parameters(Node& fn) {
    if (fn.kind != NodeKind::FunctionType || fn.children.size() < 2 || !fn.children[1]
        || fn.children[1]->kind != NodeKind::ParamList) return;
    for (auto& pd : fn.children[1]->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->children.empty() || !pd->children[0]) continue;
        NodePtr t = std::move(pd->children[0]);
        while (t->kind == NodeKind::QualifiedType && t->children.size() == 1 && t->children[0]
               && (t->children[0]->kind == NodeKind::BuiltinType || t->children[0]->kind == NodeKind::PointerType
                   || t->children[0]->kind == NodeKind::MemberPointerType)) {
            NodePtr of = std::move(t->children[0]);
            t = std::move(of);
        }
        if ((t->kind == NodeKind::ArrayType && !t->children.empty()) || t->kind == NodeKind::FunctionType) {
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = t->start_loc;
            ptr->end_loc = t->end_loc;
            NodePtr of = t->kind == NodeKind::ArrayType ? std::move(t->children[0]) : std::move(t);
            ptr->children.push_back(std::move(of));
            t = std::move(ptr);
        }
        pd->children[0] = std::move(t);
        pd->children.refresh_kind(0);
    }
}

void parser_rescue(Node& root) {
    walk(root);
    mark_explicit_class_instantiations(root);
    mark_deduced_function_instantiations(root);
    TypeNames types;
    collect_type_names(root, types);
    ValueScopes scopes;
    TypeNames values;
    collect_value_names(root, values);
    walk_decl_stmts(root, NodeKind::Root, scopes, types, values);
}

}  // namespace semantics
