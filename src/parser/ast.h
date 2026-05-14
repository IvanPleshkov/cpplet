#pragma once

#include "lexer/source_location.h"
#include "lexer/token.h"

#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

// Forward-declared so `Node` can carry a back-pointer to the semantic
// `Declaration` it resolved to without dragging the semantics headers
// into the parser. See `Node::resolved_decl`.
struct Declaration;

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
    TokenFloatLit,
    TokenStringLit,
    TokenCharLit,
    TokenPunct,
    TokenEof,

    // Refined leaves.
    BuiltinType,
    NameRef,
    OperatorName,  // `operator+`, `operator<<`, `operator()`, … — function name for an overloaded operator. punct_id holds the operator punctuator; `()`/`[]` use LeftParen/LeftBracket; `operator new` / `operator delete` use keyword_id.
    IntegerLit,
    StringLit,     // "hello" — text holds the decoded content
    CharLit,       // 'a' — text holds the (UTF-8) content
    BoolLit,       // `true` / `false` — keyword_id distinguishes
    NullPtrLit,    // `nullptr` — no payload
    FloatLit,      // floating-point literal — float_value holds the parsed value

    // Compound nodes.
    ParenGroup,    // `( ... )` before disambiguation
    BracketGroup,  // `[ ... ]` before disambiguation (for subscript / array bounds)
    Block,         // `{ stmt* }`
    ClassBody,     // body of a class/struct (Block-shaped, holds member decls). keyword_id distinguishes class vs struct.
    PointerType,   // `T *` — single child is the pointee Type
    MemberPointerType, // `T Class::*` — children = (pointee Type, class Qualifier).
                       // The qualifier is NameRef or QualifiedName naming the owning class.
    ReferenceType, // `T &` — single child is the referenced Type
    ArrayType,     // `T[N]` — children = (elem-Type, [size-Expr]?). Size is omitted for incomplete arrays.
    InitList,      // `{e1, e2, …}` brace-enclosed initialiser list.
    DesignatedInit, // `.name = expr` inside an InitList (C++20).
                    // Children = (NameRef field, Expr init).
    AttributeList,  // `[[ … ]]` attribute specifier (C++11+).
                    // Children carry whatever was inside the inner
                    // brackets verbatim (NameRef / namespace::name
                    // pairs, parenthesised arg-lists, commas, …).
                    // The parse is intentionally permissive; per-
                    // attribute semantics is a downstream concern.
    QualifiedType, // qualifier-wrapped Type. keyword_id holds the qualifier (Const, …).
    ParenExpr,     // `( Expr )` — single Expr child; an Expr in its own right
    CastExpr,      // `( Type ) Expr` — children = (Type, Expr)
    UnaryOp,       // prefix `*`, `&`, `!`, `-`, `+`, `++`, `--` — single Expr child; punct_id = op
    PostfixUnaryOp, // postfix `++`, `--` — single Expr child; punct_id = op
    MemberAccess,  // <Expr> `.`/`->` <NameRef>; punct_id = Dot or Arrow
    ThisExpr,      // the `this` keyword used as an expression
    ParamDecl,
    ParamList,     // comma-separated ParamDecls (children of a function head). Optional trailing VariadicEllipsis child marks `, ...`.
    VariadicEllipsis, // trailing `...` in a function parameter list. Empty node.
    PackExpansion, // `pattern ...` — a parameter-pack expansion. Single child is the pattern (Expr in arg lists, Type in template-arg lists / param-type lists).
    SizeofPack,    // `sizeof...(name)` — yields the parameter pack's size as an integer. Single NameRef child.
    FoldExpr,      // C++17 fold expression. `punct_id` holds the binary
                   // operator. `int_value` encodes the form:
                   //   0 = unary right `(pack op ...)`        children = [pack]
                   //   1 = unary left  `(... op pack)`         children = [pack]
                   //   2 = binary right `(pack op ... op init)` children = [pack, init]
                   //   3 = binary left  `(init op ... op pack)` children = [init, pack]
                   // The pack child is the pre-expansion pattern (any
                   // Expr referencing a function- or template-param
                   // pack); the optional init is a non-pack Expr.
    ArgList,       // comma-separated Exprs (children of a call)
    QualifiedName, // `A::B[::C...]` — 2+ NameRef children, in order
    BinaryOp,      // <Expr> <op> <Expr>; payload = punct_id
    TernaryExpr,   // <Expr> `?` <Expr> `:` <Expr>; three children
    SizeofExpr,    // `sizeof ( Expr )`; single Expr child
    SizeofType,    // `sizeof ( Type )`; single Type child
    DecltypeExpr,  // `decltype ( Expr )` — Type-shape node, single Expr child.
    SubscriptExpr, // <Expr> `[` <Expr> `]`; two children (callee, index)
    CallExpr,      // <Expr> ArgList
    CoAwaitExpr,   // `co_await expr` operator (C++20). Children = (Expr).
    CoYieldExpr,   // `co_yield expr` (C++20). Children = (Expr).
    CoReturnStmt,  // `co_return [expr];` (C++20). Children = (Expr?) — like ReturnStmt.
    NoexceptExpr,  // `noexcept(expr)` operator — evaluates to a
                   // compile-time bool. Children = (Expr).
    TypeidExpr,    // `typeid(Type)` / `typeid(expr)`
    NewExpr,       // `new Type [(args)] [{init}]` / `new Type[N]`. Children = (Type-or-ArrayType, [ArgList|InitList]).
    DeleteExpr,    // `delete expr` / `delete[] expr`. `is_pack` repurposed as array-form marker. Children = (Expr).
    CommaExpr,     // `a, b, c` — comma operator, left-to-right sequenced expressions. Children = (Expr, Expr, …).
    StaticAssertDecl, // `static_assert(cond[, msg]);` — children = (Expr cond [, StringLit msg]).. Children =
                   //   (Type-or-Expr).
    FunctionType,  // Function type used inside a pointer-to-function:
                   // `(ReturnType, ParamList)`. Always wrapped by a
                   // `PointerType`/`ReferenceType` — bare function types
                   // never appear as variable type slots in C++.
    ConstrainedAutoType,  // `Concept auto` — an `auto`-typed placeholder
                   // constrained by a concept name. Children = (NameRef
                   // concept-name). Acts as `is_type_kind` true in
                   // param-position; the abbreviated-template pass
                   // lowers it into a synth'd template parameter and
                   // a `Concept<__auto_N>` constraint atom.
    LambdaExpr,    // `[captures](params) [-> R] { body }`. Children:
                   //   CaptureList, ParamList, optional return-type Type slot,
                   //   then the body Block (or function-try-block).
    CaptureList,   // children = Capture entries (may be empty). The
                   //   list-level keyword_id holds the default capture
                   //   mode: KeywordId::Invalid (no default), `=` →
                   //   Assign-marker, `&` → Amp-marker (encoded via
                   //   punct_id) for `[=]` / `[&]` defaults.
    Capture,      // children = NameRef [, init-expr]. `is_pack` reused
                   //   to mark by-reference captures (`[&a]`). `this`-
                   //   capture is recorded with keyword_id=This and
                   //   no NameRef child.
    IfStmt,        // if (cond) then-stmt [else-stmt]
    WhileStmt,     // while (cond) body-stmt
    ForStmt,       // for (init; cond; iter) body — 4 children
    RangeForStmt,  // for (Type Name : range) body — children = (Type, NameRef, range-Expr, body).
    DoStmt,        // do body while (cond) ; — 2 children
    SwitchStmt,    // switch (cond) body — 2 children
    CaseLabel,     // case <Expr> : — single Expr child
    DefaultLabel,  // default :
    BreakStmt,
    ContinueStmt,
    GotoStmt,      // `goto Label ;`. Single NameRef child (the target label).
    LabelStmt,     // `Label : Stmt`. Children = (NameRef label, Stmt body).
    AsmStmt,       // `asm ( "string" ) ;`. Single StringLit child (the asm body).
    ReturnStmt,
    ExprStmt,
    EmptyStmt,     // a missing slot in a for-header (`for(;;)`); no children
    VarDecl,
    FieldDecl,     // type + name inside a ClassBody
    BitFieldDecl,  // `Type Name : Width ;` inside a ClassBody.
                   // Children = (Type, NameRef, WidthExpr).
    StructuredBindingDecl, // `auto [a, b, c] = init ;` (C++17).
                   // Children = (Type, BracketGroup(NameRefs), Init).
    ClassDecl,     // `(class|struct) <NameRef> [BaseSpec] ClassBody ;`. keyword_id records class vs struct.
    AccessSpec,    // `public:` / `private:` / `protected:` inside ClassBody. keyword_id is the access keyword.
    BaseSpec,      // `: [access] Name` after a class head. keyword_id holds the access (Invalid = unspecified).
    BaseSpecList,  // `: B, C, D` multi-base. Children are BaseSpec nodes (one per base).
    DeclModifierList, // `static/virtual/inline/extern/explicit/friend …` prefix wrapping a decl.
                      // Children: [TokenKw, …, inner-decl]. Inner-decl is the last child.
    FuncDecl,      // function declaration (no body). Children mirror FuncDef minus the trailing Block.
    CtorDecl,      // `Name ( params ) ;` inside ClassBody. Children = (NameRef, ParamList).
    CtorDef,       // `Name ( params ) [MemInitList] Block`. Children = (NameRef, ParamList, [MemInitList], Block).
    MemInitList,   // `: name(args), name(args), …` between ctor head and body.
    MemInit,       // `name(args)` — children = (NameRef, ArgList).
    DtorDecl,      // `~ Name () ;` inside ClassBody. Children = (NameRef).
    DtorDef,       // `~ Name () Block`. Children = (NameRef, Block).
    OutOfLineDtorDef, // `Class::~Class () Block`. Children = (Qualifier, NameRef, Block).
    FuncDef,
    NamespaceDecl, // `namespace <NameRef> NamespaceBody`
    NamespaceBody, // body of a namespace, holding declaration children
    TypedefDecl,   // `typedef Type Name ;`. Children = (Type, NameRef).
    UsingAliasDecl,// `using Name = Type ;`. Children = (NameRef, Type).
    UsingDirective,// `using <Name>;`, `using namespace <Name>;`, `using enum <Name>;`.
                   // keyword_id: Invalid (using-decl), Namespace, or Enum.
                   // Single child: NameRef or QualifiedName.
    ConceptDecl,   // `concept Name = <constraint-Expr> ;`. Children = (NameRef, Expr).
                   // Sits inside (or beneath) a TemplateDecl in C++20.
    RequiresExpr,  // `requires (params) { reqs }`. Stored as an opaque Expr-shape.
                   // Children: optional ParenGroup-derived ParamList, then a Block-derived body.
    RequiresClause, // `requires <constraint-Expr>` — trailing clause on a
                   // template head or function declarator. Single Expr child.
                   // Carries C++20 concept constraints into the AST.
    TryStmt,       // `try { body } catch-clause+`. Children = (body-Block, CatchClause+).
                   // Also appears in function-try-block form as the body of a FuncDef.
    CatchClause,   // `catch (T [name]) { body }` or `catch (...) { body }`.
                   // Children: either [Block] (catch-all; keyword_id = Ellipsis) or
                   // [ParamDecl, Block] (typed handler).
    ThrowExpr,     // `throw [expr]?`. Single optional Expr child; empty = rethrow.
    EnumDecl,      // `enum [class] [Name] { Enumerator, … } ;`. keyword_id=Class for scoped, Invalid for unscoped.
                   // Children = ([NameRef]?, Enumerator…).
    Enumerator,    // `Name [= Expr]` inside EnumDecl. Children = (NameRef, [Expr]?).

    // Templates (slice 1 — parser-only).
    TemplateDecl,         // `template <params> <decl>`. Children = (TemplateParamList, decl).
    TemplateParamList,    // comma-separated TemplateTypeParam / TemplateNonTypeParam.
    TemplateTypeParam,    // `typename T` / `class T` [`= default-type`]. keyword_id records typename vs class.
    TemplateNonTypeParam, // `Type Name` [`= default-expr`]. Children = (Type, NameRef [, default-Expr]).
    TemplateTemplateParam,// `template <inner-params> class Name` [`= default`]. Children = (TemplateParamList, NameRef [, default]).
    TemplateId,           // `Name <args>`. Children = (NameRef|QualifiedName, TemplateArgList).
    TemplateArgList,      // comma-separated template-args; each arg is a Type, Expr, or TemplateId.
    NamedCast,            // `static_cast<T>(e)` family. keyword_id selects which. Children = (Type, Expr).

    // Special.
    Root,
    Ambiguous,
};

// Bit flags attached to `BuiltinType::type_modifiers`. Multiple may
// combine on the same type — e.g. `unsigned long long` carries
// kTypeModUnsigned | kTypeModLongLong with `keyword_id = Int`.
inline constexpr std::uint8_t kTypeModSigned   = 1 << 0;
inline constexpr std::uint8_t kTypeModUnsigned = 1 << 1;
inline constexpr std::uint8_t kTypeModShort    = 1 << 2;
inline constexpr std::uint8_t kTypeModLong     = 1 << 3;
inline constexpr std::uint8_t kTypeModLongLong = 1 << 4;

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
    double float_value = 0.0;                     // TokenFloatLit, FloatLit
    // C++ user-defined-literal suffix (e.g. `_kg` on `42_kg`). Set
    // on `TokenIntLit` / `TokenFloatLit` / `TokenStringLit` /
    // `TokenCharLit` (and propagated to the corresponding parser
    // leaves) by the lexer. Empty when no suffix is present.
    std::string_view ud_suffix;
    // Bitmask of `signed`/`unsigned`/`short`/`long`/`long long`
    // attached to a `BuiltinType`. See `kTypeMod*` constants below.
    // Zero means "plain" (e.g. `int` with no modifier).
    std::uint8_t type_modifiers = 0;               // BuiltinType
    // Slice-2 marker: set on a `NameRef` (or other simple leaf) when the
    // resolver determines it refers to a template parameter — i.e. its
    // meaning depends on later substitution. Future substitution pass
    // walks the AST looking for `is_dependent` nodes to rewrite.
    bool is_dependent = false;
    // Variadic-template marker: set on `TemplateTypeParam` /
    // `TemplateNonTypeParam` / `ParamDecl` when the source spelled it
    // as a parameter pack (`typename... Ts` / `Args... args`). The
    // substitution / deduction layer reads this to decide whether a
    // single Node or a vector of Nodes binds to the name.
    bool is_pack = false;
    // Slice-5 annotation: back-pointer to the `Declaration` this node
    // resolved to. Set by `resolve_overloads()` on `CallExpr` callee
    // nodes (NameRef or QualifiedName); other nodes leave it null.
    // Not preserved by `deep_copy` — substituted / cloned subtrees
    // re-resolve from scratch.
    const Declaration* resolved_decl = nullptr;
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

// Spelling helpers — exported so semantic code (substitute / instance
// printing) can render keyword + punctuator tokens consistently with
// `print_ast`. Unknown values map to `<kw>` / `<punct>`.
std::string_view keyword_spelling(KeywordId id);
std::string_view punct_spelling(PunctuatorId id);

// Return the wrapped declaration of a `TemplateDecl`. Skips the
// optional `RequiresClause` sitting between the TemplateParamList and
// the wrapped decl (C++20 trailing template-level requires-clause).
// Returns null when the input is malformed (fewer than 2 children).
// Callers must check kind: `n.kind == NodeKind::TemplateDecl`.
const Node* template_wrapped_decl(const Node& template_decl);
