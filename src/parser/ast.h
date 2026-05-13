#pragma once

#include "lexer/source_location.h"
#include "lexer/token.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

// Spike-level AST. Single Node struct, kind enum, free-form payload fields.
// Children are ordered and owned. The tree is rewritten in-place by rules
// in `src/parser/rules.cpp`; nodes don't survive being replaced.
//
// Initial tree is a flat list of token-wrapping nodes (TokenKw, TokenId,
// ...) under a single Root. Rules combine adjacent children into
// higher-level nodes (BuiltinType, NameRef, IntegerLit, VarDecl, FuncDef,
// ...). The driver iterates rules to a fixed point.

enum class NodeKind {
    // Raw lexer tokens wrapped as nodes.
    TokenKw,
    TokenId,
    TokenIntLit,
    TokenStringLit,
    TokenCharLit,
    TokenPunct,
    TokenEof,

    // Refined leaves.
    BuiltinType,
    NameRef,
    IntegerLit,
    StringLit,     // "hello" — text holds the decoded content
    CharLit,       // 'a' — text holds the (UTF-8) content
    BoolLit,       // `true` / `false` — keyword_id distinguishes
    NullPtrLit,    // `nullptr` — no payload

    // Compound nodes.
    ParenGroup,    // `( ... )` before disambiguation
    BracketGroup,  // `[ ... ]` before disambiguation (for subscript / array bounds)
    Block,         // `{ stmt* }`
    ClassBody,     // body of a class/struct (Block-shaped, holds member decls). keyword_id distinguishes class vs struct.
    PointerType,   // `T *` — single child is the pointee Type
    ReferenceType, // `T &` — single child is the referenced Type
    QualifiedType, // qualifier-wrapped Type. keyword_id holds the qualifier (Const, …).
    ParenExpr,     // `( Expr )` — single Expr child; an Expr in its own right
    CastExpr,      // `( Type ) Expr` — children = (Type, Expr)
    UnaryOp,       // prefix `*`, `&`, `!`, `-`, `+`, `++`, `--` — single Expr child; punct_id = op
    PostfixUnaryOp, // postfix `++`, `--` — single Expr child; punct_id = op
    MemberAccess,  // <Expr> `.`/`->` <NameRef>; punct_id = Dot or Arrow
    ThisExpr,      // the `this` keyword used as an expression
    ParamDecl,
    ParamList,     // comma-separated ParamDecls (children of a function head)
    ArgList,       // comma-separated Exprs (children of a call)
    QualifiedName, // `A::B[::C...]` — 2+ NameRef children, in order
    BinaryOp,      // <Expr> <op> <Expr>; payload = punct_id
    TernaryExpr,   // <Expr> `?` <Expr> `:` <Expr>; three children
    SizeofExpr,    // `sizeof ( Expr )`; single Expr child
    SizeofType,    // `sizeof ( Type )`; single Type child
    SubscriptExpr, // <Expr> `[` <Expr> `]`; two children (callee, index)
    CallExpr,      // <Expr> ArgList
    IfStmt,        // if (cond) then-stmt [else-stmt]
    WhileStmt,     // while (cond) body-stmt
    ForStmt,       // for (init; cond; iter) body — 4 children
    DoStmt,        // do body while (cond) ; — 2 children
    SwitchStmt,    // switch (cond) body — 2 children
    CaseLabel,     // case <Expr> : — single Expr child
    DefaultLabel,  // default :
    BreakStmt,
    ContinueStmt,
    ReturnStmt,
    ExprStmt,
    VarDecl,
    FieldDecl,     // type + name inside a ClassBody
    ClassDecl,     // `(class|struct) <NameRef> [BaseSpec] ClassBody ;`. keyword_id records class vs struct.
    AccessSpec,    // `public:` / `private:` / `protected:` inside ClassBody. keyword_id is the access keyword.
    BaseSpec,      // `: [access] Name` after a class head. keyword_id holds the access (Invalid = unspecified).
    FuncDecl,      // function declaration (no body). Children mirror FuncDef minus the trailing Block.
    CtorDecl,      // `Name ( params ) ;` inside ClassBody. Children = (NameRef, ParamList).
    CtorDef,       // `Name ( params ) [MemInitList] Block`. Children = (NameRef, ParamList, [MemInitList], Block).
    MemInitList,   // `: name(args), name(args), …` between ctor head and body.
    MemInit,       // `name(args)` — children = (NameRef, ArgList).
    DtorDecl,      // `~ Name () ;` inside ClassBody. Children = (NameRef).
    DtorDef,       // `~ Name () Block`. Children = (NameRef, Block).
    FuncDef,
    NamespaceDecl, // `namespace <NameRef> NamespaceBody`
    NamespaceBody, // body of a namespace, holding declaration children

    // Special.
    Root,
    Ambiguous,
};

struct Node;
using NodePtr = std::unique_ptr<Node>;

struct Node {
    NodeKind kind = NodeKind::Root;
    SourceLocation start_loc{};
    SourceLocation end_loc{};
    std::vector<NodePtr> children;
    // Per-kind payload. Each kind uses only a subset; others are zero/empty.
    KeywordId keyword_id = KeywordId::Invalid;   // TokenKw, BuiltinType
    PunctuatorId punct_id = PunctuatorId::Invalid; // TokenPunct
    std::string_view text;                        // TokenId, NameRef
    std::int64_t int_value = 0;                   // TokenIntLit, IntegerLit
};

// Wrap a lexer Token into a fresh Node. Punctuator/keyword IDs and literal
// values are extracted from the token's payload variant.
NodePtr wrap_token_as_node(const Token& token);

// Recursive deep clone. Each Ambiguous alternative owns its own subtree, so
// when a rule emits two interpretations of the same input it must copy the
// shared children rather than alias them.
NodePtr deep_copy(const Node& node);

// Render `node` as a multi-line indented S-expression for golden tests:
//   (FuncDef
//     (BuiltinType int)
//     (NameRef f)
//     (Block ...))
void print_ast(const Node& node, std::ostream& out);

// Human-readable name of the kind, used by dump_ast.
std::string_view node_kind_name(NodeKind kind);
