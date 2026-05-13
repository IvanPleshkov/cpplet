#pragma once

#include "lexer/token.h"
#include "parser/ast.h"

#include <cstddef>

// Inline helpers shared by every rewrite rule. Kept header-only so each
// rule .cpp gets its own inlined copy; the helpers are small enough that
// link-time deduplication is fine. Keep this file dependency-light —
// any heavy logic that belongs to a single rule should stay in that
// rule's .cpp.

namespace rules {

inline bool is_expr_kind(NodeKind k) {
    switch (k) {
        case NodeKind::IntegerLit:
        case NodeKind::FloatLit:
        case NodeKind::StringLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
        case NodeKind::NullPtrLit:
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::BinaryOp:
        case NodeKind::TernaryExpr:
        case NodeKind::CallExpr:
        case NodeKind::SubscriptExpr:
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp:
        case NodeKind::MemberAccess:
        case NodeKind::ParenExpr:
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::ThisExpr:
        case NodeKind::TemplateId:
        case NodeKind::InitList:
        // Treat Ambiguous as an Expr so outer rules (return-stmt,
        // var-decl, …) can carry it upward until the resolver collapses
        // it.
        case NodeKind::Ambiguous:
            return true;
        default:
            return false;
    }
}

// "Type-shaped" nodes — anything that can occupy the type position of a
// declaration or parameter.
inline bool is_type_kind(NodeKind k) {
    return k == NodeKind::BuiltinType
        || k == NodeKind::NameRef
        || k == NodeKind::QualifiedName
        || k == NodeKind::PointerType
        || k == NodeKind::ReferenceType
        || k == NodeKind::ArrayType
        || k == NodeKind::QualifiedType
        || k == NodeKind::TemplateId
        || k == NodeKind::DecltypeExpr;
}

// Where ordinary top-level-shaped declarations may appear: at file
// scope (Root) and inside a namespace body. Used by func-def /
// class-decl / namespace-decl / var-decl (which additionally permits
// Block and ClassBody for locals and fields).
inline bool is_decl_scope_kind(NodeKind k) {
    return k == NodeKind::Root || k == NodeKind::NamespaceBody;
}

// "Horizontal source-order" containers: the children are a literal
// sequence of source tokens / sub-expressions, separated in the source
// by punctuators or statement boundaries that the rule machinery has
// already consumed. Distinguished from expression composition nodes
// (BinaryOp, UnaryOp, CastExpr, …) whose children are operand slots
// where adjacency is *not* a source-level adjacency.
//
// Rules that key on "Expr followed by ParenExpr" (func-call, future
// subscript) must restrict themselves to sequence-shaped parents.
// Without that guard they fire inside `BinaryOp`'s children and
// wrongly fold `(a) + (b)` into `BinaryOp(+, CallExpr(a, b))`.
inline bool is_sequence_kind(NodeKind k) {
    switch (k) {
        case NodeKind::Root:
        case NodeKind::Block:
        case NodeKind::NamespaceBody:
        case NodeKind::ParenGroup:
        case NodeKind::BracketGroup:
        case NodeKind::ArgList:
            return true;
        default:
            return false;
    }
}

inline bool is_stmt_kind(NodeKind k) {
    switch (k) {
        case NodeKind::ReturnStmt:
        case NodeKind::ExprStmt:
        case NodeKind::VarDecl:
        case NodeKind::IfStmt:
        case NodeKind::WhileStmt:
        case NodeKind::ForStmt:
        case NodeKind::DoStmt:
        case NodeKind::SwitchStmt:
        case NodeKind::CaseLabel:
        case NodeKind::DefaultLabel:
        case NodeKind::BreakStmt:
        case NodeKind::ContinueStmt:
        case NodeKind::Block:
            return true;
        default:
            return false;
    }
}

inline bool is_type_kw(KeywordId k) {
    switch (k) {
        case KeywordId::Int:
        case KeywordId::Char:
        case KeywordId::Bool:
        case KeywordId::Void:
        case KeywordId::Auto:
            return true;
        default:
            return false;
    }
}

inline const Node* peek(const Node& parent, std::size_t i) {
    return i < parent.children.size() ? parent.children[i].get() : nullptr;
}

inline bool is_kw(const Node* n, KeywordId id) {
    return n && n->kind == NodeKind::TokenKw && n->keyword_id == id;
}

inline bool is_punct(const Node* n, PunctuatorId id) {
    return n && n->kind == NodeKind::TokenPunct && n->punct_id == id;
}

inline NodePtr fresh(NodeKind k, const Node& start, const Node& end) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = start.start_loc;
    n->end_loc = end.end_loc;
    return n;
}

// Precedence of a binary punctuator. Returns 0 for non-binary-op
// punctuators. Higher = tighter binding. Numbers are our internal
// scale, not the C++ standard's level numbers — the ordering matches
// the standard (`*` tightest, `=`/compound-assign loosest).
inline int op_precedence(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:      return 70;
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:        return 60;
        case PunctuatorId::LeftShift:
        case PunctuatorId::RightShift:   return 55;
        case PunctuatorId::Less:
        case PunctuatorId::Greater:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual: return 50;
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:     return 40;
        case PunctuatorId::Amp:          return 38;  // bitwise AND
        case PunctuatorId::Caret:        return 36;  // bitwise XOR
        case PunctuatorId::Pipe:         return 34;  // bitwise OR
        case PunctuatorId::LogicalAnd:   return 30;
        case PunctuatorId::LogicalOr:    return 20;
        // Assignment and compound-assignment share the lowest binary
        // precedence. Right-associativity is technically wrong with
        // our left-fold (see step-8 plan, R3) — acceptable until a
        // real input depends on the tree shape.
        case PunctuatorId::Assign:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign: return 10;
        default:                         return 0;
    }
}

// Is this ParenGroup the function-shape (empty, or single ParamList
// child)? Used by func-def / func-decl / ctor-* / dtor-* to
// distinguish a declarator from an expression-statement call.
inline bool is_func_param_paren(const Node* pg) {
    if (!pg || pg->kind != NodeKind::ParenGroup) return false;
    if (pg->children.empty()) return true;
    if (pg->children.size() == 1
        && pg->children[0]->kind == NodeKind::ParamList) return true;
    return false;
}

// A member-shape rule (ctor / dtor) only fires at the start of a new
// member position — i.e. nothing to the left, or the left sibling is a
// declaration terminator-ish (already-formed decl, an AccessSpec).
// Specifically: NOT a Type, which would mean we're inside a method
// declaration and the NameRef is the method's *name*, not the class's
// constructor. Also rejects a bare `~` to the left, which would mean
// we're mid-dtor shape.
inline bool at_member_decl_start(const Node& p, std::size_t i) {
    if (i == 0) return true;
    const Node* prev = peek(p, i - 1);
    if (!prev) return true;
    if (is_type_kind(prev->kind)) return false;
    // Modifier keywords (`constexpr Foo() {}`, `explicit Foo()`, etc.)
    // sit immediately before the ctor name. They aren't part of an
    // ongoing decl, so don't block the member-start check; the
    // decl-modifier rule wraps them after ctor_def has fired.
    if (prev->kind == NodeKind::TokenKw) {
        switch (prev->keyword_id) {
            case KeywordId::Static:
            case KeywordId::Virtual:
            case KeywordId::Inline:
            case KeywordId::Extern:
            case KeywordId::Explicit:
            case KeywordId::Friend:
            case KeywordId::Constexpr:
            case KeywordId::Consteval:
            case KeywordId::Constinit:
            case KeywordId::Mutable:
                return true;
            default:
                return false;
        }
    }
    if (is_punct(prev, PunctuatorId::Tilde)) return false;
    return true;
}

}  // namespace rules
