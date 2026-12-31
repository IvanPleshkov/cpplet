#include "semantics/parser_rescue.h"
#include "semantics/substitute.h"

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

void walk(Node& node) {
    rescue_new_brace_init(node);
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
    bool is_local = false;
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
        // `for (int i = 0; …)`, `if (T* p = f())`, `catch (E& e)`.
        || k == NodeKind::ForStmt || k == NodeKind::RangeForStmt || k == NodeKind::TemplateForStmt
        || k == NodeKind::IfStmt || k == NodeKind::WhileStmt || k == NodeKind::SwitchStmt
        || k == NodeKind::CatchClause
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

bool is_local_variable(const ValueScopes& scopes, std::string_view name) {
    for (std::size_t k = scopes.size(); k-- > 0;)
        for (const DeclaredName& declared : scopes[k])
            if (declared.name == name && !declared.is_function) return declared.is_local;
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

// `(x)`, `(x, y)` or `{x}` behind the name of a declarator, without a `=`: the
// arguments when the name is called.
bool is_argument_initializer(const Node* init) {
    return init
        && (init->kind == NodeKind::ParenExpr
            || (init->kind == NodeKind::InitList      // `a * b, Ty{1, 2};`
                && init->punct_id != PunctuatorId::Assign)
            || (init->kind == NodeKind::ParenGroup
                && init->children.size() == 1 && init->children[0]
                && init->children[0]->kind == NodeKind::ArgList));
}

// `T f();`, nothing else in the declaration.
bool declares_function_without_parameters(const Node& n) {
    return n.kind == NodeKind::FuncDecl && n.children.size() == 3 && n.children[0] && n.children[1]
        && n.children[1]->kind == NodeKind::NameRef && n.children[2]
        && n.children[2]->kind == NodeKind::ParamList
        && n.children[2]->children.empty()
        && n.keyword_id == KeywordId::Invalid && !n.is_volatile_method
        && n.punct_id == PunctuatorId::Invalid && !n.is_noexcept
        && !n.is_defaulted && !n.is_deleted && !n.is_pure_virtual
        && !n.is_final;
}

// `a` and `a`, `N::a` and `N::a`.
bool is_same_name(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.children.size() != b.children.size()) return false;
    if (a.kind == NodeKind::NameRef) return a.text == b.text;
    if (a.kind != NodeKind::QualifiedName) return false;
    for (std::size_t k = 0; k < a.children.size(); ++k)
        if (!a.children[k] || !b.children[k] || !is_same_name(*a.children[k], *b.children[k])) return false;
    return true;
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
// that is the call `fn(2)`. With empty parentheses, `a * b, fz();`, it is
// the function declaration `FuncDecl(NameRef a, NameRef fz, ParamList)`.
//
// #3311 — an assignment, `a * b, n = n + 1;`, is an initializer, and the
// operators in front of the name and the `[i]` behind it are parts of the
// type: `VarDecl(PointerType(a), p, 6)` is `*p = 6`.
bool is_comma_continuation(const Node& n, const Node& head,
                           const ValueScopes& scopes) {
    const bool function = declares_function_without_parameters(n);
    if (!function
        && (n.kind != NodeKind::VarDecl || n.is_pack
            || (n.children.size() != 2 && n.children.size() != 3))) {
        return false;
    }
    const Node* ty = n.children[0].get();
    while (ty && !is_same_name(*ty, head)) {
        const std::size_t operands = ty->kind == NodeKind::ArrayType ? 2 : 1;
        if ((ty->kind != NodeKind::PointerType && ty->kind != NodeKind::ArrayType
             && (ty->kind != NodeKind::ReferenceType || ty->punct_id != PunctuatorId::Amp))
            || ty->children.size() != operands || !ty->children.back()) return false;
        ty = ty->children[0].get();
    }
    const Node* nm = n.children[1].get();
    if (!ty || !nm || nm->kind != NodeKind::NameRef) return false;
    // The head is a value, so nothing in this statement declares: the
    // parenthesised operand is a call or, for a type `fn`, a functional
    // cast (`a * b, fn(2);` constructs a temporary).
    return function || n.children.size() == 3 || is_known_value(scopes, nm->text);
}

// The name of a declarator, or the call `fn(args)` of its parenthesised
// initializer.
NodePtr take_declared_name_or_call(Node& n) {
    if (n.kind == NodeKind::FuncDecl) {
        auto call = make_node(NodeKind::CallExpr, *n.children[1]);
        auto args = make_node(NodeKind::ArgList, *n.children[2]);
        call->children.push_back(std::move(n.children[1]));
        call->children.push_back(std::move(args));
        return call;
    }
    if (n.children.size() == 2 || !is_argument_initializer(n.children[2].get()))
        return std::move(n.children[1]);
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

// The operand a continuation accepted above stands for. `head` spells the
// type that all its declarators share.
NodePtr comma_continuation_operand(Node& n, const Node& head) {
    const bool assigns = n.kind == NodeKind::VarDecl && n.children.size() == 3 && n.children[2]
        && !is_argument_initializer(n.children[2].get());
    NodePtr e = take_declared_name_or_call(n);
    // The outermost type stands next to the name: `*c[1]` is an array of pointers.
    for (Node* ty = n.children[0].get(); !is_same_name(*ty, head); ty = ty->children[0].get()) {
        const bool subscript = ty->kind == NodeKind::ArrayType;
        auto op = make_node(subscript ? NodeKind::SubscriptExpr : NodeKind::UnaryOp, *e);
        op->children.push_back(std::move(e));
        if (subscript) op->children.push_back(std::move(ty->children[1]));
        else op->punct_id = ty->kind == NodeKind::PointerType ? PunctuatorId::Star : ty->punct_id;
        e = std::move(op);
    }
    if (!assigns) return e;
    auto assign = make_node(NodeKind::BinaryOp, *e);
    assign->punct_id = PunctuatorId::Assign;
    assign->children.push_back(std::move(e));
    assign->children.push_back(std::move(n.children[2]));
    return assign;
}

// Absorb the continuation declarators that follow the just-rescued
// `ExprStmt` `stmt`, at `i` or behind a label there, into the comma
// expression the source spelled:
// `ExprStmt(a * b)` + `VarDecl(a, c)` → `ExprStmt(CommaExpr(a * b, c))`.
void absorb_comma_continuations(Node& stmt, ChildList& children, std::size_t i, bool continues,
                                const Node& head, const ValueScopes& scopes) {
    std::vector<NodePtr> tail;
    std::size_t j = i + 1;
    for (; continues && j < children.size(); ++j) {
        Node* n = children[j].get();
        if (!n || !is_comma_continuation(*n, head, scopes)) break;
        continues = n->declaration_continues;
        tail.push_back(comma_continuation_operand(*n, head));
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

// `a * f(x);`, `a && f();`: the rules see a pointer `f` with an initializer, or a
// function `f` that returns a reference. With `a` a value it is the call `f(x)` behind
// an operator ([stmt.ambig]/1), which is returned; Invalid for another shape.
PunctuatorId mis_folded_call(const Node& n) {
    const bool shaped = n.kind == NodeKind::VarDecl
        ? !n.is_pack && n.children.size() == 3 && n.children[1]
            && n.children[1]->kind == NodeKind::NameRef && is_argument_initializer(n.children[2].get())
        : declares_function_without_parameters(n);
    const Node* const type = shaped ? n.children[0].get() : nullptr;
    if (!type || type->children.size() != 1 || !type->children[0]
        || (type->children[0]->kind != NodeKind::NameRef
            && type->children[0]->kind != NodeKind::QualifiedName)) return PunctuatorId::Invalid;
    return type->kind == NodeKind::PointerType ? PunctuatorId::Star
        : type->kind == NodeKind::ReferenceType ? type->punct_id : PunctuatorId::Invalid;
}

NodePtr call_statement_from_decl(Node& n, PunctuatorId op) {
    auto bin = make_node(NodeKind::BinaryOp, n);
    bin->punct_id = op;
    bin->children.push_back(std::move(n.children[0]->children[0]));
    bin->children.push_back(take_declared_name_or_call(n));
    auto stmt = make_node(NodeKind::ExprStmt, n);
    stmt->children.push_back(std::move(bin));
    return stmt;
}

// The nodes that hold statements, which a declaration of a function in them is not.
bool holds_statements(NodeKind k) {
    return k == NodeKind::Block || k == NodeKind::IfStmt || k == NodeKind::ForStmt
        || k == NodeKind::RangeForStmt || k == NodeKind::TemplateForStmt || k == NodeKind::WhileStmt
        || k == NodeKind::DoStmt || k == NodeKind::SwitchStmt || k == NodeKind::LabelStmt;
}

// Is the first child of `n` a condition, as in `if (a * K{2}) …`, and not the init-statement in front of one?
bool is_condition_slot(const Node& n) {
    if (n.kind == NodeKind::WhileStmt) return true;
    if (n.kind != NodeKind::IfStmt && n.kind != NodeKind::SwitchStmt) return false;
    const Node* const next = n.children.size() > 1 ? n.children[1].get() : nullptr;
    return !next || !(rules::is_expr_kind(next->kind) || next->kind == NodeKind::VarDecl);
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

// Append `ops` to the expression statement `stmt` and drop the nodes behind
// `i` that they were read from.
void append_split_operands(Node& stmt, ChildList& children, std::size_t i,
                           const std::vector<SplitOperand>& ops) {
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

using TypeNames = std::unordered_set<std::string_view>;

// Is `name`, used here, declared as a type? `types` holds the types of the program that
// are declared outside of a block: one in a block (`using a = int;` in another function)
// is a type from there to the end of the block, and `scopes` holds those.
bool is_declared_type(std::string_view name, const ValueScopes& scopes, const TypeNames& types) {
    for (std::size_t k = scopes.size(); k-- > 0;)
        for (const DeclaredName& declared : scopes[k])
            if (declared.name == name && declared.is_type) return true;
    return types.count(name) != 0;
}

// Is `a` in the type `a&&` or `a*` a value? A name that nothing in the program declares
// as a type is one: also a member of a base, or of the class further down. A local
// variable may have the name of a type of another scope.
bool refers_to_value(const Node& type, const ValueScopes& scopes, const TypeNames& types) {
    const Node* name = type.children[0].get();
    if (name->kind == NodeKind::NameRef && is_local_variable(scopes, name->text)) return true;
    if (name->kind == NodeKind::QualifiedName && !name->children.empty())
        name = name->children.back().get();
    return name && name->kind == NodeKind::NameRef && !is_declared_type(name->text, scopes, types)
        && name->text.rfind("__builtin_", 0) != 0;      // `__builtin_va_list`
}

// The operands of a comma expression from `k` on that a declarator was read in:
// `a &&`, `f`, `(x)` and `a *`, `b` become an operator, and `a && g(y);`, the last
// one, a statement.
void fold_loose_operands(ChildList& children, std::size_t k,
                         const ValueScopes& scopes, const TypeNames& types) {
    for (; k < children.size() && children[k]; k += 2) {        // operand, `,`
        Node& n = *children[k];
        if (const PunctuatorId op = mis_folded_call(n);
            op != PunctuatorId::Invalid && refers_to_value(*n.children[0], scopes, types)) {
            children[k] = call_statement_from_decl(n, op);
            children.refresh_kind(k);
            return;
        }
        if (const PunctuatorId op = mis_folded_binary_op(n);
            op != PunctuatorId::Invalid && is_known_value(scopes, n.children[0]->children[0]->text)
            && is_known_value(scopes, n.children[1]->text)) {
            children[k] = expr_stmt_from_decl(n, op);
            children.refresh_kind(k);
            return;
        }
        if ((n.kind == NodeKind::ReferenceType || n.kind == NodeKind::PointerType) && n.children.size() == 1
            && n.children[0] && k + 2 < children.size() && children[k + 1]
            && children[k + 1]->kind == NodeKind::NameRef && children[k + 2]) {
            const Node& next = *children[k + 2];
            const bool no_arguments = next.kind == NodeKind::ParenGroup && next.children.empty();
            const bool call = no_arguments || is_argument_initializer(&next);
            if (call ? !refers_to_value(n, scopes, types)
                     : !is_comma(&next) || n.children[0]->kind != NodeKind::NameRef
                           || !is_known_value(scopes, n.children[0]->text)
                           || !is_known_value(scopes, children[k + 1]->text)) return;
            auto bin = make_node(NodeKind::BinaryOp, n);
            bin->punct_id = n.kind == NodeKind::PointerType ? PunctuatorId::Star : n.punct_id;
            bin->children.push_back(std::move(n.children[0]));
            if (call) {
                Node declarator;
                declarator.kind = no_arguments ? NodeKind::FuncDecl : NodeKind::VarDecl;
                declarator.children.push_back(nullptr);
                declarator.children.push_back(std::move(children[k + 1]));
                declarator.children.push_back(std::move(children[k + 2]));
                bin->children.push_back(take_declared_name_or_call(declarator));
            } else {
                bin->children.push_back(std::move(children[k + 1]));
            }
            children[k] = std::move(bin);
            children.refresh_kind(k);
            children.erase(children.begin() + static_cast<std::ptrdiff_t>(k + 1),
                           children.begin() + static_cast<std::ptrdiff_t>(k + (call ? 3 : 2)));
        }
        if (k + 1 >= children.size() || !is_comma(children[k + 1].get())) return;
    }
}

// The replayed head `NameRef a` after the statement `stmt` rescued at `i`.
void absorb_split_operands(Node& stmt, ChildList& children, std::size_t i, const Node& head,
                           const ValueScopes& scopes, const TypeNames& types) {
    if (i + 1 >= children.size() || !children[i + 1]
        || !is_same_name(*children[i + 1], head)) return;
    fold_loose_operands(children, i + 2, scopes, types);
    const auto ops = split_operands(children, i + 2);
    if (!ops.empty()) append_split_operands(stmt, children, i, ops);
}

// `PointerType(a), NameRef b, `,`, …` at `i`: the head itself is loose.
bool rescue_loose_head(ChildList& children, std::size_t i,
                       const ValueScopes& scopes, const TypeNames& types) {
    const NodeKind kind = children[i]->kind;
    if (kind != NodeKind::ReferenceType && kind != NodeKind::PointerType) return false;
    fold_loose_operands(children, i, scopes, types);
    if (children[i]->kind != NodeKind::BinaryOp || i + 1 >= children.size()
        || !is_comma(children[i + 1].get())) return false;
    const auto ops = split_operands(children, i + 2);
    if (ops.empty()) return false;
    auto stmt = make_node(NodeKind::ExprStmt, *children[i]);
    stmt->children.push_back(std::move(children[i]));
    children[i] = std::move(stmt);
    children.refresh_kind(i);
    append_split_operands(*children[i], children, i, ops);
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

// The name a declaration introduces as a TYPE. Empty otherwise; a
// using-declaration names a type that is declared elsewhere.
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
            if (!n.children.empty()) add_last_component(n.children[0].get());
            return;
        case NodeKind::TypedefDecl:
            for (std::size_t i = 1; i < n.children.size(); ++i) {
                add_last_component(n.children[i].get());
            }
            return;
        case NodeKind::TemplateTypeParam:
        case NodeKind::TemplateTemplateParam:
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

void collect_concept_names(const Node& n, TypeNames& out) {
    if (n.kind == NodeKind::ConceptDecl && !n.children.empty() && n.children[0])
        out.insert(n.children[0]->text);
    else if (n.kind == NodeKind::NamespaceDecl || n.kind == NodeKind::TemplateDecl
             || rules::is_decl_scope_kind(n.kind))
        for (const auto& c : n.children)
            if (c) collect_concept_names(*c, out);
}

// Is `C`, `C<int>` or `N::C` the name of a concept?
bool names_concept(const Node* n, const TypeNames& concepts) {
    while (n && !n->children.empty()
           && (n->kind == NodeKind::TemplateId || n->kind == NodeKind::QualifiedName))
        n = (n->kind == NodeKind::TemplateId ? n->children.front() : n->children.back()).get();
    return n && n->kind == NodeKind::NameRef && concepts.count(n->text);
}

// Is `n`, a statement of a block when `parent` is one, the declaration of types?
bool declares_block_type(const Node& n, NodeKind parent) {
    return parent == NodeKind::Block
        && (n.kind == NodeKind::ClassDecl || n.kind == NodeKind::EnumDecl
            || n.kind == NodeKind::UsingAliasDecl || n.kind == NodeKind::TypedefDecl);
}

void collect_type_names(const Node& n, NodeKind parent, const TypeNames& concepts, TypeNames& out) {
    // `template <C T>` and `template <Same<int> T>` declare a type, but have the
    // shape of `template <E e>`.
    if (n.kind == NodeKind::TemplateNonTypeParam && n.children.size() > 1 && n.children[1]
        && n.children[1]->kind == NodeKind::NameRef && names_concept(n.children[0].get(), concepts))
        out.insert(n.children[1]->text);
    if (!declares_block_type(n, parent)) add_declared_type_name(n, out);
    for (const auto& c : n.children) {
        if (c) collect_type_names(*c, n.kind, concepts, out);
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
// type. `void(x)` is left alone: it has no object reading. `int(x[3])` likewise.
void rescue_parenthesized_param_name(Node& pd, const ValueScopes& scopes, const TypeNames& types) {
    // With a default argument an empty name stands between: `int (k) = 42`.
    const bool has_default = pd.kind == NodeKind::ParamDecl && pd.children.size() == 3 && pd.children[1]
        && pd.children[1]->kind == NodeKind::NameRef && pd.children[1]->text.empty();
    if (pd.kind != NodeKind::ParamDecl || (pd.children.size() != 1 && !has_default)) return;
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
    const Node* name = inner.children[0].get();
    while (name->kind == NodeKind::ArrayType && name->children.size() == 2) name = name->children[0].get();   // `int (x[3])`
    if (name->kind != NodeKind::NameRef || name->text.empty()
        || name->keyword_id != KeywordId::Invalid
        || is_declared_type(name->text, scopes, types)) return;
    NodePtr type = std::move(fn->children[0]);
    NodePtr id = std::move(list.children[0]->children[0]);
    if (id->kind == NodeKind::ArrayType) {
        Node* element = id.get();
        while (element->children[0]->kind == NodeKind::ArrayType) element = element->children[0].get();
        NodePtr x = std::move(element->children[0]);
        element->children[0] = std::move(type);
        element->children.refresh_kind(0);
        type = std::move(id);
        id = std::move(x);
    }
    NodePtr value = has_default ? std::move(pd.children[2]) : nullptr;
    pd.children.clear();
    pd.children.push_back(std::move(type));
    pd.children.push_back(std::move(id));
    if (value) pd.children.push_back(std::move(value));
}

// The variables that have no declarator of their own: `auto [a, b] = …`, `for (int i : v)`
// and the captures of a lambda.
void add_undeclared_variables(const Node& n, NodeKind parent, ValueScopes& scopes) {
    auto add = [&](const Node* name) {
        if (name && name->kind == NodeKind::NameRef && !scopes.empty())
            scopes.back().push_back({name->text, false, false, true});
    };
    if (n.kind == NodeKind::BracketGroup
        && (parent == NodeKind::StructuredBindingDecl || parent == NodeKind::RangeForStmt
            || parent == NodeKind::TemplateForStmt)) {
        for (const auto& c : n.children) add(c.get());
    } else if (n.kind == NodeKind::Capture && !n.children.empty()) {
        add(n.children[0].get());
    } else if ((n.kind == NodeKind::RangeForStmt || n.kind == NodeKind::TemplateForStmt)
               && n.children.size() > 1) {
        add(n.children[1].get());
    }
}

// The types a declaration statement of a block names: `struct a {…};`,
// `enum a {…};`, `using a = …;`, `typedef … a;`. Asked before the node's own
// frame opens, so they land in the block's.
void add_block_type_names(const Node& n, NodeKind parent, ValueScopes& scopes) {
    if (scopes.empty() || !declares_block_type(n, parent)) return;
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
        const bool local = !rules::is_decl_scope_kind(parent) && parent != NodeKind::ClassBody
            && parent != NodeKind::TemplateDecl;
        scopes.back().push_back({name, false, false, local});
    }
    add_undeclared_variables(node, parent, scopes);
    add_block_type_names(node, parent, scopes);

    // Children in source order, so a candidate only sees the value
    // declarations that precede it.
    auto& children = node.children;
    for (std::size_t i = 0; i < children.size(); ++i) {
        Node* c = children[i].get();
        if (!c) continue;
        // `x: a * b, c;`: the declarators behind the first follow the label.
        ChildList* holder = &children;
        std::size_t at = i;
        while (node.kind == NodeKind::Block && c->kind == NodeKind::LabelStmt && !c->children.empty()
               && c->children.back()) {
            holder = &c->children;
            at = holder->size() - 1;
            c = holder->back().get();
        }
        const PunctuatorId op = mis_folded_binary_op(*c);
        const PunctuatorId call = holds_statements(node.kind) ? mis_folded_call(*c) : PunctuatorId::Invalid;
        if ((op != PunctuatorId::Invalid
             && is_known_value(scopes, c->children[0]->children[0]->text)
             && is_known_value(scopes, c->children[1]->text))
            || ((call != PunctuatorId::Invalid
                 || (op != PunctuatorId::Invalid && holds_statements(node.kind)))
                && refers_to_value(*c->children[0], scopes, types))) {
            const Node& head = *c->children[0]->children[0];
            const bool continues = c->declaration_continues;    // else `a * b; a * c;`
            NodePtr& slot = (*holder)[at];
            slot = op != PunctuatorId::Invalid ? expr_stmt_from_decl(*c, op)
                                               : call_statement_from_decl(*c, call);
            holder->refresh_kind(at);
            absorb_comma_continuations(*slot, children, i, continues, head, scopes);
            if (node.kind == NodeKind::Block) absorb_split_operands(*slot, children, i, head, scopes, types);
            if (i == 0 && is_condition_slot(node)) {
                NodePtr condition = std::move(children[0]->children[0]);
                children[0] = std::move(condition);
                children.refresh_kind(0);
            }
        } else if (node.kind == NodeKind::Block
                   && rescue_loose_head(children, i, scopes, types)) {
        } else if (node.kind == NodeKind::Block && holder == &children) {
            const Node* head = call_declarator_head(*c);
            const bool qualified = head && qualified_function_head(*head);
            if (qualified) head = head->children.back().get();
            if (head && !is_declared_type(head->text, scopes, types)
                && (qualified ? values.count(head->text) != 0
                              : is_known_value_or_function(scopes,
                                                           head->text))) {
                const std::string_view name = qualified ? std::string_view{}
                                                        : head->text;
                children[i] = call_expr_stmt_from_decl(*c);
                children.refresh_kind(i);
                absorb_call_comma_continuations(children, i, name);
            }
        }
        c = children[i].get();
        if (c->kind == NodeKind::ParamDecl) {
            rescue_parenthesized_param_name(*c, scopes, types);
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

// `n::operator+`, `L::operator()` or `operator+<int>` as an expression names the function as `n::f`
// does. The parser leaves the operator-function-id there as the declarator of a definition has it,
// and a call has the other form already (func_call.cpp).
bool holds_expressions(const Node& parent, std::size_t at) {
    switch (parent.kind) {
        case NodeKind::UnaryOp: case NodeKind::BinaryOp: case NodeKind::ParenExpr:
        case NodeKind::TernaryExpr: case NodeKind::ArgList: case NodeKind::InitList:
        case NodeKind::ReturnStmt: case NodeKind::ExprStmt: case NodeKind::DecltypeExpr:
        case NodeKind::NamedCast: case NodeKind::CastExpr: case NodeKind::CommaExpr:
        case NodeKind::TemplateArgList: return true;
        case NodeKind::VarDecl: case NodeKind::ParamDecl: return at >= 2;
        default: return false;
    }
}
void name_operators_in_expressions(Node& n) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (!n.children[i]) continue;
        name_operators_in_expressions(*n.children[i]);
        if (!holds_expressions(n, i)) continue;
        Node* id = n.children[i].get();
        NodePtr* at = &n.children[i];
        if (id->kind == NodeKind::TemplateId && !id->children.empty() && id->children[0]) {
            at = &id->children[0];
            id = at->get();
        }
        if (id->kind == NodeKind::QualifiedName && id->children.back()) at = &id->children.back();
        if ((*at)->kind != NodeKind::OperatorName) continue;
        NodePtr& leaf = *at;
        const std::string_view text = rules::spell_operator_function_id(*leaf);
        const bool conversion = conv_target_of_operator_name(*leaf) != nullptr;
        if (text.empty() && !conversion) continue;
        NodePtr name = rules::fresh(NodeKind::NameRef, *leaf, *leaf);
        name->text = text;
        if (conversion) name->children.push_back(std::move(leaf));
        leaf = std::move(name);
    }
}

}  // namespace

void parser_rescue(Node& root) {
    walk(root);
    name_operators_in_expressions(root);
    mark_explicit_class_instantiations(root);
    mark_deduced_function_instantiations(root);
    TypeNames concepts;
    collect_concept_names(root, concepts);
    TypeNames types;
    collect_type_names(root, NodeKind::Root, concepts, types);
    ValueScopes scopes;
    TypeNames values;
    collect_value_names(root, values);
    walk_decl_stmts(root, NodeKind::Root, scopes, types, values);
}

}  // namespace semantics
