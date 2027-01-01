#pragma once

#include "lexer/source_location.h"
#include "lexer/token.h"
#include "target/target.h"
#include "hoist_child.h"
#include "parser/node_link.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Forward-declared so `Node` can carry a back-pointer to the semantic
// `Declaration` it resolved to without dragging the semantics headers
// into the parser. See `Node::resolved_decl`.
struct Declaration;
struct Scope;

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
    NameRef,       // Explicit conversion members retain an OperatorName child.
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
                    // Also GNU's `__attribute__((…))`, whose `text` is
                    // that keyword's spelling (empty for `[[…]]`): in
                    // it an unqualified name is GNU's attribute
                    // (layout_attributes.h `attribute_list_has_packed`).
                    // `is_pack`: it stood behind the first of several
                    // declarators and is of that one alone.
    QualifiedType, // qualifier-wrapped Type. keyword_id holds the qualifier (Const, …).
    ParenExpr,     // `( Expr )` — single Expr child; an Expr in its own right
    CastExpr,      // `( Type ) Expr` — children = (Type, Expr)
    UnaryOp,       // prefix `*`, `&`, `!`, `-`, `+`, `++`, `--` — single Expr child; punct_id = op
    PostfixUnaryOp, // postfix `++`, `--` — single Expr child; punct_id = op
    MemberAccess,  // <Expr> `.`/`->` <NameRef>; punct_id = Dot or Arrow
    ThisExpr,      // the `this` keyword used as an expression; in a lambda
                   // body (bind_capture_types) it has ONE child, the
                   // capture it reads (`this->__this`), and `int_value` 1
                   // for `[*this]` (its address) — #2300 T7d-4 review r2
    ParamDecl,
    ParamList,     // comma-separated ParamDecls (children of a function head). Optional trailing VariadicEllipsis child marks `, ...`.
    VariadicEllipsis, // trailing `...` in a function parameter list. Empty node.
    PackExpansion, // `pattern ...` — a parameter-pack expansion. Single child is the pattern (Expr in arg lists, Type in template-arg lists / param-type lists).
    SizeofPack,    // `sizeof...(name)` — yields the parameter pack's size as an integer. Single NameRef child.
    PackIndex,     // `pack...[N]` — subscript a parameter pack
                   // ([temp.variadic] / C++26 P2662). Children are
                   // (NameRef pack-name, Expr index). The substitute
                   // pass replaces this node with the N-th element
                   // of the pack — types in type contexts, exprs in
                   // value contexts. N must be a constant
                   // expression; the constexpr folder evaluates it
                   // through the standard path.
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
    ReflectionExpr, // `^^ operand` (C++26 reflection) — single child
                    // is the operand, which may be `::` (global ns),
                    // a namespace-name (NameRef/QualifiedName), a
                    // type-id, or an id-expression. Evaluates to a
                    // `std::meta::info` value at compile time.
    SpliceExpr,     // `[: expr :]` (C++26 reflection splicer) —
                    // single child is the inner expression (a
                    // constant of type `std::meta::info`). At fold
                    // time the splicer is replaced by the
                    // grammatical form of the reflected entity:
                    // an expression / type-id / template-name /
                    // nested-name-specifier depending on context.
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
    ContractAssertStmt, // C++26 / P2900 — `contract_assert(cond);` in
                   // function-body position. Single child: cond Expr.
                   // Lowering emits `if (! cond) __cpp_contract_violation_assert(...)`.
    ContractClause, // C++26 / P2900 — `pre(cond)` / `post(cond)` /
                   // `post(r: cond)` carried on a FuncDef / FuncDecl
                   // declarator trailer. `text` carries "pre" or
                   // "post" (the original source spelling). Children:
                   //   1 child  → [Expr cond]                  (anonymous)
                   //   2 children → [NameRef result, Expr cond] (post r: form)
                   // The `post` result-name binds the function's
                   // return value inside `cond`; scope-builder wires
                   // a synthetic Declaration of the function's return
                   // type so the NameRef resolves.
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
                   //   optional RequiresClause, then the body Block (or function-try-block).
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
                   // Structured-binding form (#596): child 1 is the
                   // BracketGroup of binding names instead of a NameRef.
    TemplateForStmt, // template for (Type Name : InitList-or-pack) body —
                     // P1306 expansion statement. Children = (Type,
                     // NameRef, range-Expr, body). At fold time the
                     // body is unrolled once per range element with
                     // the loop var substituted; the source AST shape
                     // mirrors `RangeForStmt`'s.
    DoStmt,        // do body while (cond) ; — 2 children
    SwitchStmt,    // switch (cond) body — 2 children
    CaseLabel,     // case <Expr> : — one Expr child, or the two ends of `case 4 ... 6:`
    DefaultLabel,  // default :
    BreakStmt,
    ContinueStmt,
    GotoStmt,      // `goto Label ;`. Single NameRef child (the target label).
    LabelStmt,     // `Label : Stmt`. Children = (NameRef label, Stmt body).
    AsmStmt,       // `asm ( "string" ) ;`. Single StringLit child (the asm body).
    ReturnStmt,
    ExprStmt,
    EmptyStmt,     // a missing slot in a for-header (`for(;;)`), or the
                   // empty statement body of a label (`e:;`); no children
    VarDecl,
    FieldDecl,     // type + name inside a ClassBody
    BitFieldDecl,  // `Type Name : Width ;` inside a ClassBody.
                   // Children = (Type, NameRef, WidthExpr).
    StructuredBindingDecl, // `auto [a, b, c] = init ;` (C++17).
                   // Children = (Type, BracketGroup(NameRefs), Init).
    ClassDecl,     // `(class|struct) <NameRef> [BaseSpec] ClassBody ;`. keyword_id records class vs struct.
    AccessSpec,    // `public:` / `private:` / `protected:` inside ClassBody. keyword_id is the access keyword.
    BaseSpec,      // `: [virtual]? [access]? Name` after a class head. keyword_id holds the
                   // access (Invalid = unspecified). int_value = 1 marks `virtual` base.
    BaseSpecList,  // `: B, C, D` multi-base. Children are BaseSpec nodes (one per base).
    DeclModifierList, // `static/virtual/inline/extern/explicit/friend …` prefix wrapping a decl.
                      // Children: [TokenKw, …, inner-decl]. Inner-decl is the last child.
    FuncDecl,      // function declaration (no body). Children mirror FuncDef minus the trailing Block.
    CtorDecl,      // Children = (NameRef, ParamList, [RequiresClause]).
    CtorDef,       // Children = (NameRef, ParamList, [MemInitList], [RequiresClause], Block).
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
    UsingDirective,// `using namespace <Name>;` (keyword_id == Namespace), and
                   // the namespace ALIAS `namespace al = a::b;` (same
                   // keyword_id plus the alias name in `text`, #383/#840).
                   // Nominates a whole namespace for unqualified lookup.
                   // Single child: NameRef or QualifiedName.
    UsingDecl,     // `using <Name>;` / `using <NNS>::<Name>;` — a
                   // using-DECLARATION ([namespace.udecl]): introduces ONE
                   // name into the current scope (and joins its overload
                   // set), imports nothing else. `using enum E;`
                   // ([enum.udecl]) is the same node with
                   // keyword_id == Enum; the ordinary form leaves it
                   // Invalid. Single child: NameRef or QualifiedName.
                   // `int_value` 1: it names constructors (`using A::A;`,
                   // `ast_helpers::using_names_constructors`).
                   // Kept SEPARATE from UsingDirective (#1064) — the two
                   // used to share a kind and be told apart only by
                   // `keyword_id`, so any consumer that forgot the test
                   // silently treated a declaration as a directive.
    ConceptDecl,   // `concept Name = <constraint-Expr> ;`. Children = (NameRef, Expr).
                   // Sits inside (or beneath) a TemplateDecl in C++20.
    RequiresExpr,  // `requires (params) { reqs }`. Stored as an opaque Expr-shape.
                   // Children: optional ParenGroup-derived ParamList, then a Block-derived body.
    NoexceptSpec, // Conditional exception specification; one boolean expression.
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
                   // Children = ([NameRef name]?, [enum-base type]?, Enumerator…);
                   // `int_value` = 1 when the specifier carries an enum-base
                   // (`: type`) — the ONLY way to tell `enum : u64 {…}` (base,
                   // no name) from `enum E {…}` (name, no base): both have ONE
                   // NameRef before the enumerators. Read the slots through
                   // `enum_decl_parts` (semantics/ast_helpers.h), never by kind.
                   // Set by rules/enum_decl.cpp, the one EnumDecl builder,
                   // which NAMES every unnamed specifier with a body (#1648:
                   // `__enum_<first enumerator>`, or `__anon_enum_N` when it
                   // has none) — an unnamed enum is a distinct type and
                   // needs an identity. So every EnumDecl the parser builds
                   // has its name slot (the forward-declaration form
                   // requires a written name).
    Enumerator,    // `Name [= Expr]` inside EnumDecl. Children = (NameRef, [Expr]?).

    // Templates (slice 1 — parser-only).
    DeductionGuide, // `[template<…>] Tmpl(args) -> Tmpl<…>;` — a C++17
                    // explicit class-template argument deduction guide.
                    // Children = (TemplateParamList, ParamList,
                    // TemplateId result, [RequiresClause]).
                    // `apply_ctad` consumes these when picking an
                    // instantiation for `Tmpl name{call_args}` / `Tmpl
                    // name(call_args)` shapes.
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

// Upper bound on `NodeKind` values for every FIXED-WIDTH parser index:
// `ChildIndex`'s per-kind counters and present-bitmap, and
// `TreeRewriter`'s per-rule accept rows / wholesale masks
// (parser/driver.h). A kind at or above this bound is silently dropped
// from all of them.
//
// #1064: this bound used to be a bare `128` spelled at ~20 sites, and
// the enum above had grown to EXACTLY 128 entries — so the next kind
// anyone added fell off the end of `kind_present_`, `positions_` and
// `kind_accept` at once. The symptom was not a diagnostic but a
// mis-parse: `Ambiguous` (the last enumerator) stopped being seen by
// the rules that consume it, and cast/unary disambiguation collapsed.
// The static_assert below turns the next overflow into a COMPILE
// error. Keep it naming the LAST enumerator. Must stay strictly below
// 0xFF, which `ChildIndex` uses as its tombstone byte.
inline constexpr std::size_t kNodeKindSlots = 192;
static_assert(static_cast<std::size_t>(NodeKind::Ambiguous) < kNodeKindSlots,
              "NodeKind outgrew the fixed-width parser indexes — raise "
              "kNodeKindSlots (a multiple of 64, below 0xFF) and widen "
              "PositionDispatch::kind_mask / ChildIndex::kind_present_ "
              "to match.");
static_assert(kNodeKindSlots < 0xFF,
              "kNodeKindSlots must stay below the 0xFF tombstone byte "
              "ChildIndex::kind_byte() uses for a dead slot.");
static_assert(kNodeKindSlots % 64 == 0,
              "kNodeKindSlots must be a whole number of mask words.");
inline constexpr std::size_t kNodeKindMaskWords = kNodeKindSlots / 64;


// Bit flags attached to `BuiltinType::type_modifiers`. Multiple may
// combine on the same type — e.g. `unsigned long long` carries
// kTypeModUnsigned | kTypeModLongLong with `keyword_id = Int`.
inline constexpr std::uint8_t kTypeModSigned   = 1 << 0;
inline constexpr std::uint8_t kTypeModUnsigned = 1 << 1;
inline constexpr std::uint8_t kTypeModShort    = 1 << 2;
inline constexpr std::uint8_t kTypeModLong     = 1 << 3;
inline constexpr std::uint8_t kTypeModLongLong = 1 << 4;

// Bit flags of `IntegerLit::int_literal_form` — the two facts of an
// integer literal's spelling that [lex.icon]/3 needs besides the `u` /
// `l` / `ll` suffix (those ride in `type_modifiers` as on a BuiltinType):
// a binary / octal / hexadecimal BASE takes the candidate list that
// admits the unsigned types (`0x80000000` is `unsigned int`, #2299), and
// the C++23 `z` suffix names the `std::size_t` family, a target fact.
// `kIntLitExactKind` marks a literal a pass SYNTHESISED for a value of a
// known integer type (the constant folder's result, an NTTP argument
// stamped with its parameter's type — `semantics::stamp_int_literal_kind`):
// its `u` / `l` / `ll` bits name that type exactly and `int_value` is the
// VALUE in it, possibly negative — not a source magnitude, which is
// negative only above INT64_MAX. Read only through
// `semantics::integer_literal_kind_of`.
// The names rules/enum_decl.cpp MINTS for an unnamed enum-specifier with
// a body (#1648 / #1738, see `EnumDecl` below): `__enum_<first
// enumerator>`, else `__anon_enum_<N>` / `__anon_enum_h<identity>`. The
// prefixes are reserved identifiers, so no program can write one; this
// is the one place both the minting site and a reader asking "was this
// enum written without a name?" (#1837, scope_builder.cpp) spell them.
inline constexpr std::string_view kUnnamedEnumPrefix = "__enum_";
inline constexpr std::string_view kAnonEnumPrefix = "__anon_enum_";
inline bool is_minted_enum_name(std::string_view name) {
    return name.substr(0, kUnnamedEnumPrefix.size()) == kUnnamedEnumPrefix
        || name.substr(0, kAnonEnumPrefix.size()) == kAnonEnumPrefix;
}

inline constexpr std::uint8_t kIntLitNonDecimal = 1 << 0;
inline constexpr std::uint8_t kIntLitSizeSuffix = 1 << 1;
inline constexpr std::uint8_t kIntLitExactKind  = 1 << 2;
// With `kIntLitExactKind`, bits 3..7 hold the stamped `target::IntKind`
// plus one (0 = none).
inline constexpr unsigned kIntLitKindShift = 3;
// The largest stored value is the last kind plus one = `kIntKindCount`;
// it must fit the bits above the flags of the 8-bit `int_literal_form`,
// or a future kind would silently overflow the packed field.
static_assert(target::kIntKindCount < (1u << (8 - kIntLitKindShift)),
              "target::IntKind no longer fits int_literal_form's kind bits");

struct Node;
using NodePtr = std::unique_ptr<Node>;

// The byte arrays `ChildList` keeps parallel to its children (`kinds_`,
// `subs_`). Observable behaviour is that of the `std::vector<uint8_t>`
// operations ChildList uses — size, contents, and every mutation's effect
// are the same; a moved-from array is empty — but up to `kInline` bytes
// live inside the object. Most nodes have a handful of children, so a
// copied or built node no longer pays two heap allocations (and two
// frees at teardown) for its shadow arrays: they were ~30 % of every
// allocation a template-heavy compile made. Same size as the
// vector it replaces (24 bytes), so `Node` does not grow.
class ChildByteArray {
public:
    using iterator = std::uint8_t*;
    using const_iterator = const std::uint8_t*;

    ChildByteArray() noexcept {}
    ~ChildByteArray() { if (on_heap()) delete[] heap_; }
    ChildByteArray(const ChildByteArray&) = delete;
    ChildByteArray& operator=(const ChildByteArray&) = delete;
    ChildByteArray(ChildByteArray&& o) noexcept { steal(o); }
    ChildByteArray& operator=(ChildByteArray&& o) noexcept {
        if (this != &o) {
            if (on_heap()) delete[] heap_;
            steal(o);
        }
        return *this;
    }

    std::size_t size() const noexcept { return size_; }
    bool empty() const noexcept { return size_ == 0; }
    std::uint8_t* data() noexcept { return on_heap() ? heap_ : inl_; }
    const std::uint8_t* data() const noexcept { return on_heap() ? heap_ : inl_; }
    iterator begin() noexcept { return data(); }
    iterator end() noexcept { return data() + size_; }
    const_iterator begin() const noexcept { return data(); }
    const_iterator end() const noexcept { return data() + size_; }
    std::uint8_t& operator[](std::size_t i) noexcept { return data()[i]; }
    std::uint8_t operator[](std::size_t i) const noexcept { return data()[i]; }
    std::uint8_t back() const noexcept { return data()[size_ - 1]; }

    void reserve(std::size_t n) { if (n > cap_) grow_to(n); }
    void clear() noexcept { size_ = 0; }
    void push_back(std::uint8_t v) {
        if (size_ == cap_) grow_to(std::size_t(cap_) * 2);
        data()[size_++] = v;
    }
    void pop_back() noexcept { --size_; }
    void insert(iterator pos, std::uint8_t v) { insert(pos, 1, v); }
    void insert(iterator pos, std::size_t n, std::uint8_t v) {
        const std::size_t idx = static_cast<std::size_t>(pos - data());
        if (size_ + n > cap_) grow_to(std::max(std::size_t(cap_) * 2, size_ + n));
        std::uint8_t* d = data();
        std::memmove(d + idx + n, d + idx, size_ - idx);
        std::memset(d + idx, v, n);
        size_ += static_cast<std::uint32_t>(n);
    }
    void erase(iterator pos) { erase(pos, pos + 1); }
    void erase(iterator first, iterator last) {
        std::uint8_t* d = data();
        const std::size_t s = static_cast<std::size_t>(first - d);
        const std::size_t e = static_cast<std::size_t>(last - d);
        std::memmove(d + s, d + e, size_ - e);
        size_ -= static_cast<std::uint32_t>(e - s);
    }
    // Grow value-initialises (zero), as std::vector::resize does.
    void resize(std::size_t n) {
        if (n > size_) {
            reserve(n);
            std::memset(data() + size_, 0, n - size_);
        }
        size_ = static_cast<std::uint32_t>(n);
    }
    void assign(std::size_t n, std::uint8_t v) {
        size_ = 0;
        reserve(n);
        std::memset(data(), v, n);
        size_ = static_cast<std::uint32_t>(n);
    }

private:
    static constexpr std::uint32_t kInline = 16;
    bool on_heap() const noexcept { return cap_ > kInline; }
    void grow_to(std::size_t n) {
        auto* fresh = new std::uint8_t[n];
        std::memcpy(fresh, data(), size_);
        if (on_heap()) delete[] heap_;
        heap_ = fresh;
        cap_ = static_cast<std::uint32_t>(n);
    }
    void steal(ChildByteArray& o) noexcept {
        size_ = o.size_;
        cap_ = o.cap_;
        if (o.on_heap()) heap_ = o.heap_;
        else std::memcpy(inl_, o.inl_, size_);
        o.size_ = 0;
        o.cap_ = kInline;
    }
    union {
        std::uint8_t inl_[kInline];
        std::uint8_t* heap_;
    };
    std::uint32_t size_ = 0;
    std::uint32_t cap_ = kInline;
};

// Container for a Node's children. Wraps a dense `std::vector<NodePtr>`
// and maintains parallel invariants the parser driver relies on for
// fast dispatch:
//   - `kinds_`: shadow array of NodeKind values (1 byte each). Avoids
//     the unique_ptr-then-Node dereference in the inner scan loop.
//   - `kind_present_`: `kNodeKindSlots`-bit mask of kinds present
//     among children.
//   - `kind_count`: count of children per kind, kept ONLY for a
//     list that has grown past `kKindHistThreshold` children (lazily
//     allocated at its first removal; mem1). A smaller list answers
//     "is k still present after this removal?" by scanning `kinds_`
//     (1 byte per child), so a leaf or a short list no longer carries
//     a 768-byte histogram.
//
// API mimics `std::vector<NodePtr>` enough that existing code that
// reads via `operator[]`, iterates via `begin()/end()`, or mutates
// via `push_back`/`insert`/`erase` keeps working. Every mutation
// method maintains the shadow state, so callers don't have to.
//
// `operator[]` returns a mutable `NodePtr&` so existing rules can do
// `std::move(parent.children[i])` to extract a child. After such a
// move the slot becomes null; the corresponding `kinds_[i]` entry is
// stale until the driver commits the firing via `erase` / replace.
class ChildList {
public:
    using value_type = NodePtr;
    using iterator = std::vector<NodePtr>::iterator;
    using const_iterator = std::vector<NodePtr>::const_iterator;

    ChildList() = default;
    ChildList(const ChildList&) = delete;
    ChildList& operator=(const ChildList&) = delete;
    ChildList(ChildList&&) noexcept = default;
    ChildList& operator=(ChildList&&) noexcept = default;

    std::size_t size() const noexcept { return data_.size(); }
    bool empty() const noexcept { return data_.empty(); }

    NodePtr& operator[](std::size_t i) noexcept { return data_[i]; }
    const NodePtr& operator[](std::size_t i) const noexcept { return data_[i]; }

    NodePtr& front() noexcept { return data_.front(); }
    const NodePtr& front() const noexcept { return data_.front(); }
    NodePtr& back() noexcept { return data_.back(); }
    const NodePtr& back() const noexcept { return data_.back(); }

    iterator begin() noexcept { return data_.begin(); }
    iterator end() noexcept { return data_.end(); }
    const_iterator begin() const noexcept { return data_.begin(); }
    const_iterator end() const noexcept { return data_.end(); }
    const_iterator cbegin() const noexcept { return data_.cbegin(); }
    const_iterator cend() const noexcept { return data_.cend(); }

    void reserve(std::size_t n) {
        data_.reserve(n);
        kinds_.reserve(n);
        subs_.reserve(n);
    }
    void clear() noexcept {
        data_.clear();
        kinds_.clear();
        subs_.clear();
        if (side_) side_->kind_count.reset();
        kind_present_.fill(0);
        tombstone_count_ = 0;
        // #2880: an index of the OLD children must not survive them —
        // `push_back` extends an index, it never rebuilds one. Each is
        // emptied in place rather than freed: the driver builds
        // `positions_` once per step and reads it unchecked afterwards,
        // and holds a sub-index's vector across a rule scan; an empty
        // index is exact for an empty list, and `push_back` keeps it so.
        if (positions_p()) for (auto& v : *positions_p()) v.clear();
        if (punct_p()) for (auto& v : *punct_p()) v.clear();
        if (kw_p()) for (auto& v : *kw_p()) v.clear();
    }

    void push_back(NodePtr p) {
        const std::uint8_t k = kind_byte(p.get());
        const std::uint8_t s = sub_byte(p.get());
        data_.push_back(std::move(p));
        kinds_.push_back(k);
        subs_.push_back(s);
        if (k < kNodeKindSlots) inc_kind(k);
        const auto i32 = static_cast<std::uint32_t>(data_.size() - 1);
        // The new slot is the last one, so appending keeps it sorted.
        if (positions_p() && k < kNodeKindSlots)
            (*positions_p())[k].push_back(i32);
        if (punct_p() || kw_p()) update_sub_idx_insert(k, s, i32);
    }
    void emplace_back(NodePtr p) { push_back(std::move(p)); }
    void pop_back() {
        const std::uint8_t k = kinds_.back();
        const std::uint8_t s = subs_.back();
        const auto i32 = static_cast<std::uint32_t>(data_.size() - 1);
        const bool counted = dec_kind_counted(k);
        if (positions_p() && k < kNodeKindSlots) {
            auto& v = (*positions_p())[k];
            if (!v.empty() && v.back() == i32) v.pop_back();
        }
        update_sub_idx_erase(k, s, i32);
        kinds_.pop_back();
        subs_.pop_back();
        data_.pop_back();
        if (!counted) clear_kind_if_absent(k);
    }

    iterator insert(iterator pos, NodePtr p) {
        const std::size_t idx = static_cast<std::size_t>(pos - data_.begin());
        const std::uint8_t k = kind_byte(p.get());
        const std::uint8_t s = sub_byte(p.get());
        auto it = data_.insert(pos, std::move(p));
        kinds_.insert(kinds_.begin() + idx, k);
        subs_.insert(subs_.begin() + idx, s);
        if (k < kNodeKindSlots) inc_kind(k);
        if (positions_p()) {
            const auto idx32 = static_cast<std::uint32_t>(idx);
            for (auto& v : *positions_p()) {
                for (auto& p32 : v) if (p32 >= idx32) ++p32;
            }
            if (k < kNodeKindSlots) {
                auto& v = (*positions_p())[k];
                v.insert(std::upper_bound(v.begin(), v.end(), idx32), idx32);
            }
        }
        if (punct_p() || kw_p()) {
            const auto idx32 = static_cast<std::uint32_t>(idx);
            shift_sub_idx_up(idx32);
            update_sub_idx_insert(k, s, idx32);
        }
        return it;
    }
    // Range insert for move-iterators of NodePtr (used by semantic
    // passes that prepend a batch of synthesised nodes).
    template <typename It>
    iterator insert(iterator pos, It first, It last) {
        const std::size_t idx = static_cast<std::size_t>(pos - data_.begin());
        const std::size_t n = static_cast<std::size_t>(std::distance(first, last));
        auto out = data_.insert(pos, first, last);
        kinds_.insert(kinds_.begin() + idx, n, 0xFF);
        subs_.insert(subs_.begin() + idx, n, 0xFF);
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint8_t kk = kind_byte(data_[idx + k].get());
            kinds_[idx + k] = kk;
            subs_[idx + k] = sub_byte(data_[idx + k].get());
            if (kk < kNodeKindSlots) inc_kind(kk);
        }
        // Drop punct/kw indexes — semantic passes that use range
        // insert don't rely on them, and rebuilding them per range
        // insert isn't worth the bookkeeping. The driver rebuilds them
        // lazily at each use; `positions_` it does not, so that one is
        // rebuilt here (#2880).
        drop_sub_indexes();
        rebuild_positions_index();
        return out;
    }

    // Assign from a raw std::vector<NodePtr> (semantic passes still
    // construct child collections in plain vectors and swap them in
    // at the end). Recomputes the shadow state from scratch.
    ChildList& operator=(std::vector<NodePtr>&& other) {
        data_ = std::move(other);
        kinds_.assign(data_.size(), 0xFF);
        subs_.assign(data_.size(), 0xFF);
        if (side_) side_->kind_count.reset();
        kind_present_.fill(0);
        drop_sub_indexes();
        for (std::size_t i = 0; i < data_.size(); ++i) {
            const std::uint8_t k = kind_byte(data_[i].get());
            kinds_[i] = k;
            subs_[i] = sub_byte(data_[i].get());
            if (k < kNodeKindSlots) inc_kind(k);
        }
        // #2880: none of the old slots, tombstones included, survives.
        tombstone_count_ = 0;
        rebuild_positions_index();
        return *this;
    }

    iterator erase(iterator pos) {
        const std::size_t idx = static_cast<std::size_t>(pos - data_.begin());
        const std::uint8_t k = kinds_[idx];
        const bool counted = dec_kind_counted(k);
        kinds_.erase(kinds_.begin() + idx);
        subs_.erase(subs_.begin() + idx);
        if (!counted) clear_kind_if_absent(k);
        // Sub-position indexes invalidated by shift; drop them.
        drop_sub_indexes();
        auto out = data_.erase(pos);
        rebuild_positions_index();  // #2880: shifted too
        return out;
    }
    iterator erase(iterator first, iterator last) {
        const std::size_t s = static_cast<std::size_t>(first - data_.begin());
        const std::size_t e = static_cast<std::size_t>(last - data_.begin());
        // Without a histogram, remember which kinds left and re-test
        // each one against the shrunken `kinds_` once, afterwards.
        std::array<std::uint64_t, kNodeKindMaskWords> gone{};
        for (std::size_t i = s; i < e; ++i) {
            const std::uint8_t k = kinds_[i];
            if (!dec_kind_counted(k) && k < kNodeKindSlots)
                gone[k >> 6] |= (1ULL << (k & 63));
        }
        kinds_.erase(kinds_.begin() + s, kinds_.begin() + e);
        subs_.erase(subs_.begin() + s, subs_.begin() + e);
        for (std::size_t w = 0; w < kNodeKindMaskWords; ++w) {
            std::uint64_t bits = gone[w];
            for (std::size_t b = 0; bits != 0; ++b, bits >>= 1) {
                if (bits & 1)
                    clear_kind_if_absent(static_cast<std::uint8_t>(w * 64 + b));
            }
        }
        drop_sub_indexes();
        auto out = data_.erase(first, last);
        rebuild_positions_index();  // #2880: shifted too
        return out;
    }

    // Tombstone-based erase: nullifies slot(s) in place WITHOUT
    // shifting subsequent elements. The vector retains its size and
    // tombstone slots show up as null `data_[i]` with `kinds_[i] ==
    // 0xFF`. Pairs with `compact()` to reclaim slots when the driver
    // is ready to expose a dense view to the rest of the system.
    void erase_tomb(std::size_t idx) {
        const std::uint8_t k = kinds_[idx];
        const std::uint8_t s = subs_[idx];
        const bool counted = dec_kind_counted(k);
        if (k < kNodeKindSlots) {
            if (positions_p()) {
                auto& v = (*positions_p())[k];
                const auto p32 = static_cast<std::uint32_t>(idx);
                auto it = std::lower_bound(v.begin(), v.end(), p32);
                if (it != v.end() && *it == p32) v.erase(it);
            }
        }
        update_sub_idx_erase(k, s, static_cast<std::uint32_t>(idx));
        kinds_[idx] = 0xFF;
        subs_[idx] = 0xFF;
        if (!counted) clear_kind_if_absent(k);
        data_[idx].reset();
        ++tombstone_count_;
    }
    void erase_tomb_range(std::size_t s, std::size_t e) {
        for (std::size_t i = s; i < e; ++i) erase_tomb(i);
    }
    std::size_t tombstones() const noexcept { return tombstone_count_; }
    void compact() {
        std::size_t write = 0;
        for (std::size_t read = 0; read < data_.size(); ++read) {
            if (data_[read]) {
                if (write != read) {
                    data_[write] = std::move(data_[read]);
                    kinds_[write] = kinds_[read];
                    subs_[write] = subs_[read];
                }
                ++write;
            }
        }
        data_.resize(write);
        kinds_.resize(write);
        subs_.resize(write);
        tombstone_count_ = 0;
        rebuild_positions_index();
        if (punct_p()) {
            for (auto& v : *punct_p()) v.clear();
            for (std::size_t i = 0; i < kinds_.size(); ++i) {
                if (kinds_[i] == kKindPunct && subs_[i] < 128) {
                    (*punct_p())[subs_[i]].push_back(
                        static_cast<std::uint32_t>(i));
                }
            }
        }
        if (kw_p()) {
            for (auto& v : *kw_p()) v.clear();
            for (std::size_t i = 0; i < kinds_.size(); ++i) {
                if (kinds_[i] == kKindKw && subs_[i] < 128) {
                    (*kw_p())[subs_[i]].push_back(
                        static_cast<std::uint32_t>(i));
                }
            }
        }
    }

    // The live children of [from, end) move down to `to` and behind it, in their order; everything
    // in [to, from) is a tombstone. Returns the end of what was moved: tombstones follow, up to `end`.
    // No other child changes its place, so the cost is that of the range.
    std::size_t pack_range(std::size_t to, std::size_t from, std::size_t end) {
        bool moved = false;
        for (std::size_t read = from; read < end; ++read) {
            if (!data_[read]) continue;
            if (to != read) {
                data_[to] = std::move(data_[read]);
                kinds_[to] = kinds_[read];
                subs_[to] = subs_[read];
                kinds_[read] = subs_[read] = 0xFF;
                moved = true;
            }
            ++to;
        }
        if (moved) {
            drop_sub_indexes();
            rebuild_positions_index();
        }
        return to;
    }

    // Driver fast-path: read kind without dereferencing the unique_ptr.
    // Returns 0xFF when the slot is null (post-move tombstone).
    std::uint8_t kind_at(std::size_t i) const noexcept { return kinds_[i]; }
    const std::uint8_t* kinds_data() const noexcept { return kinds_.data(); }

    // Driver fast-path: which kinds are present anywhere among the
    // children. Lower 64 kinds in [0], upper 64 in [1]. Maintained
    // incrementally on every mutation method.
    // The kinds present among the children, as `kNodeKindMaskWords`
    // 64-bit words. The driver ANDs these against a rule's
    // `PositionDispatch::kind_mask` to skip a whole node in one test.
    const std::uint64_t* kind_mask_words() const noexcept {
        return kind_present_.data();
    }


    // Called by the driver after a rule has performed an in-place
    // mutation through `operator[]` (e.g., `std::move` followed by
    // assignment to a new node). Refreshes the shadow kind for `i`.
    void refresh_kind(std::size_t i) {
        const std::uint8_t old_k = kinds_[i];
        const std::uint8_t old_s = subs_[i];
        const Node* raw = data_[i].get();
        const std::uint8_t new_k = kind_byte(raw);
        const std::uint8_t new_s = sub_byte(raw);
        const bool kind_changed = (old_k != new_k);
        const bool sub_changed = (old_s != new_s);
        if (!kind_changed && !sub_changed) return;
        if (old_k == 0xFF && data_[i] && tombstone_count_ > 0) {
            --tombstone_count_;
        }
        const auto p32 = static_cast<std::uint32_t>(i);
        const bool old_counted = kind_changed && dec_kind_counted(old_k);
        if (kind_changed && old_k < kNodeKindSlots) {
            if (positions_p()) {
                auto& vo = (*positions_p())[old_k];
                auto it = std::lower_bound(vo.begin(), vo.end(), p32);
                if (it != vo.end() && *it == p32) vo.erase(it);
            }
        }
        // Sub-index update — only when the new identity is a
        // TokenPunct / TokenKw. The OLD slot's sub kept the old kind's
        // sub, so we know which bucket to clear too.
        // OLD position drop in sub-indexes.
        update_sub_idx_erase(old_k, old_s, p32);
        kinds_[i] = new_k;
        subs_[i] = new_s;
        if (kind_changed && !old_counted) clear_kind_if_absent(old_k);
        if (kind_changed && new_k < kNodeKindSlots) {
            inc_kind(new_k);
            if (positions_p()) {
                auto& vn = (*positions_p())[new_k];
                vn.insert(std::upper_bound(vn.begin(), vn.end(), p32), p32);
            }
        }
        // NEW position insert in sub-indexes.
        update_sub_idx_insert(new_k, new_s, p32);
    }

    // Raw vector access for the legacy semantic passes that explicitly
    // need `std::vector<NodePtr>` semantics. New callers should prefer
    // the wrapper API.
    std::vector<NodePtr>& raw() noexcept { return data_; }
    const std::vector<NodePtr>& raw() const noexcept { return data_; }

private:
    static std::uint8_t kind_byte(const Node* n);  // defined out-of-line — needs Node layout
    // Sub-byte: for TokenPunct returns punct_id, for TokenKw returns
    // keyword_id; 0xFF otherwise. Reading the kind byte tells us which
    // sub-index (punct or kw) to query — the sub byte alone is
    // ambiguous between punct_id 0 and kw_id 0.
    static std::uint8_t sub_byte(const Node* n);   // defined out-of-line
    static constexpr std::uint8_t kKindPunct =
        static_cast<std::uint8_t>(NodeKind::TokenPunct);
    static constexpr std::uint8_t kKindKw =
        static_cast<std::uint8_t>(NodeKind::TokenKw);
    void update_sub_idx_insert(std::uint8_t kind, std::uint8_t sub,
                                std::uint32_t pos) {
        if (sub >= 128) return;
        if (punct_p() && kind == kKindPunct) {
            auto& v = (*punct_p())[sub];
            v.insert(std::upper_bound(v.begin(), v.end(), pos), pos);
        } else if (kw_p() && kind == kKindKw) {
            auto& v = (*kw_p())[sub];
            v.insert(std::upper_bound(v.begin(), v.end(), pos), pos);
        }
    }
    void update_sub_idx_erase(std::uint8_t kind, std::uint8_t sub,
                               std::uint32_t pos) {
        if (sub >= 128) return;
        if (punct_p() && kind == kKindPunct) {
            auto& v = (*punct_p())[sub];
            auto it = std::lower_bound(v.begin(), v.end(), pos);
            if (it != v.end() && *it == pos) v.erase(it);
        } else if (kw_p() && kind == kKindKw) {
            auto& v = (*kw_p())[sub];
            auto it = std::lower_bound(v.begin(), v.end(), pos);
            if (it != v.end() && *it == pos) v.erase(it);
        }
    }
    void shift_sub_idx_up(std::uint32_t from) {
        if (punct_p()) {
            for (auto& v : *punct_p()) {
                for (auto& p32 : v) if (p32 >= from) ++p32;
            }
        }
        if (kw_p()) {
            for (auto& v : *kw_p()) {
                for (auto& p32 : v) if (p32 >= from) ++p32;
            }
        }
    }
    // mem1: the per-kind histogram is paid for only by a list with
    // more than this many children — Root, a namespace / class body —
    // where a removal-time scan of `kinds_` would be repeated over
    // thousands of bytes during the rule fixpoint. Below it, removal
    // re-tests presence with one `memchr` over `kinds_`.
    static constexpr std::size_t kKindHistThreshold = 64;
    using KindCountArray = std::array<std::uint32_t, kNodeKindSlots>;
    void inc_kind(std::uint8_t k) {
        kind_present_[k >> 6] |= (1ULL << (k & 63));
        if (kind_count_p()) ++(*kind_count_p())[k];
    }
    // First half of a removal of one child of kind `k`, called while
    // that child's entry is still in `kinds_`. With a histogram (built
    // here, from `kinds_`, the first time a large list loses a child)
    // it keeps the mask exact by itself and returns true. Otherwise
    // it returns false and the caller must call `clear_kind_if_absent`
    // AFTER the entry has left `kinds_`.
    bool dec_kind_counted(std::uint8_t k) {
        if (k >= kNodeKindSlots) return true;  // not in the mask at all
        if (!kind_count_p()) {
            if (kinds_.size() <= kKindHistThreshold) return false;
            side().kind_count.reset(new KindCountArray{});
            for (const std::uint8_t kk : kinds_)
                if (kk < kNodeKindSlots) ++(*kind_count_p())[kk];
        }
        auto& c = (*kind_count_p())[k];
        if (c > 0 && --c == 0) kind_present_[k >> 6] &= ~(1ULL << (k & 63));
        return true;
    }
    void clear_kind_if_absent(std::uint8_t k) {
        if (k >= kNodeKindSlots || kinds_.empty()
            || std::memchr(kinds_.data(), k, kinds_.size()) == nullptr) {
            if (k < kNodeKindSlots)
                kind_present_[k >> 6] &= ~(1ULL << (k & 63));
        }
    }
    std::vector<NodePtr> data_;
    ChildByteArray kinds_;
    // Parallel to kinds_: for TokenPunct slots holds punct_id; for
    // TokenKw slots holds keyword_id; 0xFF otherwise. Lets the
    // sub-position indexes update on refresh_kind without re-reading
    // the OLD node (which has already been replaced).
    ChildByteArray subs_;
    std::array<std::uint64_t, kNodeKindMaskWords> kind_present_{};
    std::size_t tombstone_count_ = 0;
public:
    // Per-kind sorted vector of current vector indices. Lazily
    // allocated — the driver calls `build_positions_index()` when
    // the children list is large enough for the index to amortise
    // its overhead, once per step, and reads it unchecked afterwards.
    // So once built it is never freed, and EVERY mutator keeps it
    // exact (#2880): incrementally (`push_back`, `pop_back`, single
    // `insert`, `erase_tomb`, `refresh_kind`), by emptying (`clear`) or
    // by a rebuild (`operator=(vector&&)`, dense `erase`, range
    // `insert`, `compact`).
    // The holes are `raw()` and a rule's in-place write through
    // `operator[]`, which `refresh_kind` closes.
    bool has_positions_index() const noexcept {
        return static_cast<bool>(positions_p());
    }
    const std::vector<std::uint32_t>& positions_of(std::uint8_t k) const noexcept {
        return (*positions_p())[k];
    }
    void build_positions_index() {
        if (positions_p()) return;
        side().positions.reset(new KindPositionsArray);
        for (std::size_t i = 0; i < kinds_.size(); ++i) {
            const std::uint8_t k = kinds_[i];
            if (k < kNodeKindSlots) (*positions_p())[k].push_back(static_cast<std::uint32_t>(i));
        }
    }
    // Sub-position indexes — by PunctuatorId and KeywordId. Built
    // lazily on demand so anchors that narrow on a specific punct
    // (e.g. `<` for template-id-typed) or keyword (e.g. `if` for
    // if-stmt) jump directly to candidates instead of paging through
    // every TokenPunct / TokenKw position.
    bool has_positions_punct_index() const noexcept {
        return static_cast<bool>(punct_p());
    }
    bool has_positions_kw_index() const noexcept {
        return static_cast<bool>(kw_p());
    }
    const std::vector<std::uint32_t>& positions_of_punct(std::uint8_t pid) const noexcept {
        return (*punct_p())[pid];
    }
    const std::vector<std::uint32_t>& positions_of_kw(std::uint8_t kwid) const noexcept {
        return (*kw_p())[kwid];
    }
    void build_positions_punct_index() {
        if (punct_p()) return;
        side().positions_punct.reset(new SubPositionsArray);
        for (std::size_t i = 0; i < kinds_.size(); ++i) {
            if (kinds_[i] == kKindPunct && subs_[i] < 128) {
                (*punct_p())[subs_[i]].push_back(
                    static_cast<std::uint32_t>(i));
            }
        }
    }
    void build_positions_kw_index() {
        if (kw_p()) return;
        side().positions_kw.reset(new SubPositionsArray);
        for (std::size_t i = 0; i < kinds_.size(); ++i) {
            if (kinds_[i] == kKindKw && subs_[i] < 128) {
                (*kw_p())[subs_[i]].push_back(
                    static_cast<std::uint32_t>(i));
            }
        }
    }
private:
    using KindPositionsArray =
        std::array<std::vector<std::uint32_t>, kNodeKindSlots>;
    using SubPositionsArray = std::array<std::vector<std::uint32_t>, 128>;
    // The lazily built indexes above — the per-kind histogram and the
    // three position indexes — exist only on the few long lists the
    // parser fixpoint indexes (Root, namespace and class bodies). They
    // share ONE out-of-line block so that every other node pays one
    // pointer for them instead of four.
    struct SideIndexes {
        std::unique_ptr<KindCountArray> kind_count;
        std::unique_ptr<KindPositionsArray> positions;
        std::unique_ptr<SubPositionsArray> positions_punct;
        std::unique_ptr<SubPositionsArray> positions_kw;
    };
    std::unique_ptr<SideIndexes> side_;
    SideIndexes& side() {
        if (!side_) side_.reset(new SideIndexes);
        return *side_;
    }
    KindCountArray* kind_count_p() const noexcept {
        return side_ ? side_->kind_count.get() : nullptr;
    }
    KindPositionsArray* positions_p() const noexcept {
        return side_ ? side_->positions.get() : nullptr;
    }
    SubPositionsArray* punct_p() const noexcept {
        return side_ ? side_->positions_punct.get() : nullptr;
    }
    SubPositionsArray* kw_p() const noexcept {
        return side_ ? side_->positions_kw.get() : nullptr;
    }
    // Recompute `positions_` from `kinds_`, if it exists — the path
    // for a mutator that shifts or replaces children wholesale.
    void rebuild_positions_index() {
        if (!positions_p()) return;
        for (auto& v : *positions_p()) v.clear();
        for (std::size_t i = 0; i < kinds_.size(); ++i) {
            const std::uint8_t k = kinds_[i];
            if (k < kNodeKindSlots)
                (*positions_p())[k].push_back(static_cast<std::uint32_t>(i));
        }
    }
    void drop_sub_indexes() noexcept {
        if (side_) {
            side_->positions_punct.reset();
            side_->positions_kw.reset();
        }
    }
};

// CB-215: monotonic serial assigned to each new Node at construction.
// Used as the identity part of `NodeKey` so pointer-keyed maps survive
// Apple's libmalloc-style address reuse (a freed Node leaves a
// dangling map entry; a fresh Node at the same address gets a fresh
// serial → composite key mismatches → no false-positive lookup).
std::uint64_t node_next_serial();

// Live-node census (2026-09-26, the memory milestone): every `Node` owns a
// one-byte ticket whose constructors / destructor keep `nodes_alive()`
// exact, so `CPPLET_PHASE_TIMING` can print the count after every pass and
// `node_census` (compiler.cpp) can compare it with what is REACHABLE from
// the root — the difference is what caches and registries hold.
//
// #3296 — the ticket also carries one mark: a cache that outlives the walk
// that filled it stores the ADDRESS of this node (or a view into it). A
// marked node that is destroyed, assigned over or moved from bumps
// `named_node_epoch()`, and the cache is valid only while it reads the
// epoch it was filled at. The mark belongs to the object at this address:
// a copy or a move never carries it over. That covers the dangling
// pointer and nothing else: a field or a child list edited in place, or a
// new node the cache should have named, is the editing site's to report
// (`edited`, `bump_named_node_epoch`).
struct NodeLiveTicket {
    NodeLiveTicket() noexcept;
    NodeLiveTicket(const NodeLiveTicket&) noexcept;
    NodeLiveTicket(NodeLiveTicket&& from) noexcept;
    NodeLiveTicket& operator=(const NodeLiveTicket& from) noexcept;
    NodeLiveTicket& operator=(NodeLiveTicket&& from) noexcept;
    ~NodeLiveTicket();
    void name_in_cache() const noexcept { named_ = true; }
    void edited() const noexcept;

private:
    mutable bool named_ = false;
};
static_assert(sizeof(NodeLiveTicket) == 1, "the ticket fills a padding byte");
std::uint64_t nodes_alive();
std::uint64_t named_node_epoch();
// A pass added a declaration to the tree, or took a part of the tree out of
// it: no marked node changed, and a cache of the tree's declarations is
// stale all the same.
void bump_named_node_epoch();

// #682: stamp every node of a freshly parsed TU with its document
// order (pre-order walk, so a later sibling outranks every descendant
// of an earlier one). Run once, right after the parse fixpoint.
void stamp_tu_order(Node& root);

// #798: stamp every node of one freshly parsed TU with that TU's 1-based
// argv index, right before `--program` merges the TU roots into one. The
// merged tree is a single Root, so this stamp is the ONLY surviving
// record of which TU a declaration was written in — TU-local visibility
// (unnamed namespaces, file-scope `static`, namespace aliases) is keyed
// off it. Never called for a single-TU run: there every node keeps
// `tu_index == 0` and every TU-locality check stands down.
void stamp_tu_index(Node& root, std::uint32_t index);

// #472: every field a Node copy must carry, split out of `Node` into its
// own base so that copying the payload is `static_cast<NodePayload&>(dst)
// = src` — complete for every field BY CONSTRUCTION. Adding a field here
// updates all four copy sites at once; adding one to `Node` proper
// (below) keeps it out of every copy, also by construction.
//
// This exists because the payload used to be copied by four
// hand-maintained field lists that drifted into real bugs (#473, #474;
// parity restored by 5c74954). See `copy_node_payload` for the field x
// site census and the named exceptions.
//
// Every member must stay trivially copy-assignable — that is what makes
// the implicit copy-assignment above correct. Anything owning (a
// container, a unique_ptr) belongs in `Node`, not here.
// A failed implicit operator-> chain is diagnosed when its body is used.
// The semantic pass must not reject an eagerly materialized unused member.
enum class ArrowChainError : std::uint8_t { None, Cycle, Limit };
// `Unavailable` — the lambda has a lambda-capture (a capture-default or a
// capture-list entry); `ExplicitObjectNoCapture` (#2904) — it has none,
// but an explicit object parameter takes the conversion away all the
// same. [expr.prim.lambda.closure]/13 asks the capture question alone.
enum class LambdaPointerConversion : std::uint8_t {
    NotClosure, Available, Unavailable, DependentCapturePack,
    ExplicitObjectNoCapture
};

// The out-of-line part of a floating literal's payload (`TokenFloatLit`,
// `FloatLit`; `NodePayload::float_wide`).
struct FloatLitWide {
    // #2300 T5 — a floating literal's numeric spelling (digits, `.`,
    // exponent, digit separators; no suffix): the source of its value in
    // a format wider than binary64 (x87 `long double`), which the
    // executor rounds ONCE from this text. `float_value` stays the
    // binary64 reading every other consumer uses.
    std::string_view spelling;
    // #2300 T5 — a FloatLit's value in its type's format when that format
    // is wider than binary64 can hold (x87 `long double`): the soft
    // encoding (sig, sign|exponent), stamped from `spelling` with
    // the compilation's target by `stamp_float_literal_values`
    // (run_pipeline, right after parsing). Every value identity of a
    // floating literal — a template argument's registry key, `types_equal`,
    // the overload fingerprint — compares it with `float_value`, so
    // `X<1.0L>` and `X<1.0000000000000000001L>` are two specialisations.
    // Zero / false when the format is binary32 / binary64 (then
    // `float_value` is the exact value).
    std::uint64_t ext_sig = 0;
    // The stored significand's high word: binary128's 113 bits (#2300 T6
    // S4) — two binary128 literals that differ below bit 64 are two
    // values. Zero for a format of at most 64 digits.
    std::uint64_t ext_sig_hi = 0;
    std::uint16_t ext_se = 0;
    bool ext = false;
};

// An owning pointer to a `FloatLitWide` that COPIES the record when the
// payload is copied (each node owns its own, as with an inline field).
class FloatLitWideBox {
public:
    FloatLitWideBox() noexcept = default;
    FloatLitWideBox(const FloatLitWideBox& o)
        : p_(o.p_ ? new FloatLitWide(*o.p_) : nullptr) {}
    FloatLitWideBox(FloatLitWideBox&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    FloatLitWideBox& operator=(const FloatLitWideBox& o) {
        if (this != &o) {
            FloatLitWide* fresh = o.p_ ? new FloatLitWide(*o.p_) : nullptr;
            delete p_;
            p_ = fresh;
        }
        return *this;
    }
    FloatLitWideBox& operator=(FloatLitWideBox&& o) noexcept {
        if (this != &o) {
            delete p_;
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    ~FloatLitWideBox() { delete p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    const FloatLitWide* operator->() const noexcept { return p_; }
    FloatLitWide& get_or_create() {
        if (!p_) p_ = new FloatLitWide();
        return *p_;
    }
private:
    FloatLitWide* p_ = nullptr;
};

struct NodePayload {
    // A VarDecl emitted by splitting a comma-separated declaration.
    // Its terminating comma is not an init-statement semicolon (#2403).
    bool declaration_continues = false;
    // A VarDecl synthesized by `desugar_tuple_like_bindings` for a
    // TUPLE-LIKE structured binding: the reference variable `r_i` of
    // [dcl.struct.bind]/4, of type "reference to T_i", which the
    // binding's Declaration is re-pointed at. The binding names an
    // lvalue of the REFERENCED type (scope_builder.h
    // `structured_binding_declares_reference`). Payload, so an
    // instance body's copy of the VarDecl is still the binding's.
    bool is_tuple_like_binding = false;
    // NameRef semantic fact: the dependent declaration denotes a pack.
    // Preserved without pinning the primary's declaration across substitution.
    bool is_parameter_pack_ref = false;

    NodeKind kind = NodeKind::Root;
    SourceLocation start_loc{};
    SourceLocation end_loc{};
    // #682: TU-wide document order, stamped once by `stamp_tu_order`
    // right after the parse fixpoint. `SourceLocation` restarts at
    // line 1 in every `#include`d file, so it cannot order two nodes
    // that came from different files — this can. Zero means "never
    // stamped" (a node synthesised by a later pass); consumers must
    // treat zero as "position unknown" and not draw conclusions.
    // It lives in the payload on purpose: an instantiated template
    // body is a COPY of the primary's body, so the copy inherits the
    // definition-context position, which is exactly what two-phase
    // lookup has to compare against.
    std::uint32_t tu_order = 0;
    // #798: which translation unit this node was parsed from, 1-based in
    // argv order, stamped by `stamp_tu_index` just before the `--program`
    // merge concatenates the TU roots. ZERO means "single-TU run (or a
    // node synthesised later)" — i.e. "no TU distinction exists", which
    // is what every TU-locality consumer treats as "do not filter". It
    // lives in the payload for the same reason `tu_order` does: an
    // instantiated body is a COPY of the pattern, and the TU that WROTE
    // the pattern is exactly the TU whose unnamed namespace / statics
    // the copy may see.
    std::uint32_t tu_index = 0;
    // Per-kind payload. Each kind uses only a subset; others are zero/empty.
    KeywordId keyword_id = KeywordId::Invalid;   // TokenKw, BuiltinType
    PunctuatorId punct_id = PunctuatorId::Invalid; // TokenPunct
    std::string_view text;                        // names, decoded strings/chars;
                                                 // numeric UDL source body (#2214)
    std::int64_t int_value = 0;                   // TokenIntLit, IntegerLit
    double float_value = 0.0;                     // TokenFloatLit, FloatLit
    // #2300 T5 / T6 S4 — the rest of a floating literal's value
    // (`FloatLitWide` above: its spelling and its wide-format encoding),
    // out of line because only floating literals carry one. Read and
    // write it through the accessors; a payload copy copies the record.
    FloatLitWideBox float_wide;
    std::string_view float_spelling() const noexcept {
        return float_wide ? float_wide->spelling : std::string_view{};
    }
    bool float_ext() const noexcept { return float_wide && float_wide->ext; }
    std::uint64_t float_ext_sig() const noexcept {
        return float_wide ? float_wide->ext_sig : 0;
    }
    std::uint64_t float_ext_sig_hi() const noexcept {
        return float_wide ? float_wide->ext_sig_hi : 0;
    }
    std::uint16_t float_ext_se() const noexcept {
        return float_wide ? float_wide->ext_se : 0;
    }
    void set_float_spelling(std::string_view spelling) {
        if (!float_wide && spelling.empty()) return;
        float_wide.get_or_create().spelling = spelling;
    }
    void set_float_ext(std::uint64_t sig, std::uint64_t sig_hi,
                       std::uint16_t se) {
        FloatLitWide& w = float_wide.get_or_create();
        w.ext_sig = sig;
        w.ext_sig_hi = sig_hi;
        w.ext_se = se;
        w.ext = true;
    }
    // C++ user-defined-literal suffix (e.g. `_kg` on `42_kg`). Set
    // on `TokenIntLit` / `TokenFloatLit` / `TokenStringLit` /
    // `TokenCharLit` (and propagated to the corresponding parser
    // leaves) by the lexer. Empty when no suffix is present.
    std::string_view ud_suffix;
    // Bitmask of `signed`/`unsigned`/`short`/`long`/`long long`
    // attached to a `BuiltinType`. See `kTypeMod*` constants below.
    // Zero means "plain" (e.g. `int` with no modifier).
    std::uint8_t type_modifiers = 0;               // BuiltinType
    // #1911 — ClassDecl (and the class-head `class`/`struct` TokenKw the
    // alignas-spec rule re-emits): the class carries an alignment
    // specifier (`struct alignas(8) E {}`). Both layout describers read
    // the specifier itself, kept as a `(TokenKw alignas (paren))` child.
    bool has_alignment_spec = false;
    // #2300 T4 (review N1) — ClassDecl: the class head carried a GNU layout
    // attribute (`struct [[gnu::ms_struct]] S`, parser/layout_attributes.h)
    // that the class-decl rule otherwise discards. The layout engine does
    // not model it, so both describers give the class NO layout.
    bool unmodelled_layout_attribute = false;
    // wave-d10 — EnumDecl: the enum-head carried a GNU `packed` attribute
    // (`enum [[gnu::packed]] E { … }`, `enum __attribute__((packed)) E`).
    // Without a fixed underlying type such an enumeration is stored in
    // the SMALLEST integer type holding every enumerator (GCC and Clang
    // on every target: `sizeof(E) == 1` for `{ A, B }`), the [dcl.enum]/7
    // choice `semantics::enum_underlying_type` makes from it.
    // ClassDecl (and the class-key that the alignas-spec rule re-emits): no
    // padding between the members, `struct __attribute__((packed)) S`.
    bool gnu_packed = false;
    // #2214: numeric UDL spelling is valid for raw/pack protocols even when
    // its integer value exceeds uint64_t; the cooked protocol must reject it.
    bool literal_magnitude_overflow = false;
    // T2 (#2300) — `kIntLit*` above, on `TokenIntLit` / `IntegerLit`.
    std::uint8_t int_literal_form = 0;
    // Slice-2 marker: set on a `NameRef` (or other simple leaf) when the
    // resolver determines it refers to a template parameter — i.e. its
    // meaning depends on later substitution. Future substitution pass
    // walks the AST looking for `is_dependent` nodes to rewrite.
    bool is_dependent = false;
    // #1242 — set on the `NameRef` / `QualifiedName` the `::` introduced
    // (a `TemplateId` composed around it later is NOT stamped — consumers
    // ask lookup.h's `is_global_qualified_name`, which looks at the head)
    // that a LEADING global-scope qualifier introduced (`::f`,
    // `::ns::h`). The `global-qualifier` rule strips the `::` token
    // itself (every composer keys on a type-shaped left neighbour and
    // a stray `::` sibling destroys the declaration — #721), so this
    // flag is the only surviving record that the source asked for the
    // GLOBAL namespace. [basic.lookup.qual]/1: the name is looked up
    // in the global namespace ONLY — no enclosing-class walk, no
    // block/function scope, no ADL ([basic.lookup.argdep]/1 excludes
    // qualified names). Every site that turns such a node into a
    // `LookupRequest` must root `from_scope` at `SymbolTable::root()`
    // instead of the use-site scope; `lookup.h`'s
    // `apply_global_qualifier` is the one helper that does it.
    // It lives in the PAYLOAD because an instantiated template body is
    // a COPY of the primary's body and must keep asking for `::f`.
    bool is_global_qualified = false;
    // On a `CallExpr` of a constant's initializer written in place of the
    // constant (`A<int>::b` with `static constexpr int b = f();`): the
    // call is part of a constant evaluation ([expr.const]/20), so
    // `if consteval` in `f` takes its first branch. Set by
    // fold_variable_templates, read by the lowering of the call.
    bool constant_evaluated = false;
    // On an operator expression: the copy that an instance of a template has. Argument-dependent
    // lookup from there finds what is declared after the template too ([temp.dep.candidate]).
    // Set by `substitute`.
    bool in_instance = false;
    // #2055 / #2263 — an expression alternative whose precedence must
    // be rebuilt after lookup. Template/comparison ambiguities stamp the
    // choice, named-cast ambiguities stamp their binary alternative.
    // The selected comparison, comma or binary chain occupies the slot
    // of a postfix/cast expression until resolver.cpp's settle_rel_chain
    // restores operator precedence across prefix/postfix wrappers. Explicit
    // ParenExpr nodes are fences. The rebuild clears the stamp; payload
    // copies preserve it for choices deferred until template instantiation.
    bool ambig_rel_chain = false;
    // Variadic-template marker: set on `TemplateTypeParam` /
    // `TemplateNonTypeParam` / `ParamDecl` when the source spelled it
    // as a parameter pack (`typename... Ts` / `Args... args`). The
    // substitution / deduction layer reads this to decide whether a
    // single Node or a vector of Nodes binds to the name.
    bool is_pack = false;
    // #2699 — parser-only marker on a `ParenGroup` that `is_pack` left
    // UNMARKED but whose left context is the `T n(` / `T* n(` silhouette
    // (an identifier right after a decl-specifier or ptr-operator). Only
    // lookup decides such a group ([dcl.ambig.res]): `int g(A = A{}, B =
    // B{});` at block scope is a function declaration, `T n(a = 1, b);`
    // a direct-initialisation. `param-list` keeps its declaration reading
    // there instead of deferring an all-`name =` group to the comma fold.
    // On a `Block`: the body of a requires-expression, where `int(x);` is
    // an expression and never a declaration ([expr.prim.req.simple]).
    bool paren_decl_ambiguous = false;
    // Parser-only marker on a `ParenGroup`: what stands before the callee proves that these are the
    // arguments of a call (`return f(a * b, c * d);`), no parameters.
    // On an `InitList`: the elements of an array that stood in parentheses, `int a[3](1, 2);`
    // (`list_from_parentheses`): each is copy-initialized, may narrow and elides no braces.
    bool call_arguments = false;
    // S12 marker: set on `FuncDecl` / `FuncDef` when the source spelled
    // a trailing `= default` (or for ctors/dtors, the `= default` after
    // the param list). Used by `derive_comparison_ops` to find defaulted
    // `operator<=>` declarations so `<`, `<=`, `>`, `>=` can be
    // synthesised as siblings in the same ClassBody.
    bool is_defaulted = false;
    // Set by `derive_comparison_ops` on the comparisons that it writes. A location cannot tell them:
    // all that a macro writes stands where the macro is called.
    enum class MadeComparison : std::uint8_t {
        No,
        Function,               // the program wrote no such function, or `bool operator==(…) = default;`
        Body,                   // `auto operator<=>(…) = default;`: the body and the return type
        BodyOfWrittenCategory,  // `std::strong_ordering operator<=>(…) = default;`: the body
    };
    MadeComparison made_comparison = MadeComparison::No;
    // The same number, not 0, on a comparison of the program and on the functions made beside it.
    std::uint64_t comparison_source = 0;
    // B5 marker: set on FuncDecl / FuncDef / CtorDef / CtorDecl /
    // DtorDef / DtorDecl when the source spelled a non-throwing
    // exception specification — `noexcept`, `noexcept(true)`, or
    // (legacy) `throw()`. Tokens carrying the spec are consumed by
    // [`absorb_exception_spec`](rule_helpers.h) before the rule
    // finishes, so this flag is the surviving record. Threaded into
    // `Declaration::is_noexcept` by scope_builder and from there into
    // `ir::Function::is_noexcept`, where the interpreter consults it
    // when a `PendingException` escapes the function body and
    // calls terminate per [except.spec]/9.
    bool is_noexcept = false;
    // Set on `ClassDecl` (and `FuncDecl`/`FuncDef` for member
    // functions) when the source spelled the contextual `final`
    // keyword: read by `__is_final(T)` and by class_rules_check.cpp.
    bool is_final = false;
    // ... `override`, on a member function, a conversion function or a destructor.
    bool is_override = false;
    // #852 — set on `FuncDecl` / `FuncDef` / `ConversionOpDecl` when
    // the member's cv-qualifier-seq ([dcl.fct]/7) spelled `volatile`.
    // The CONST half of that sequence lands in `keyword_id` instead,
    // so `const volatile` sets both; the two are independent and
    // neither implies the other.
    //
    // cpplet models no volatile semantics — `absorb_cv_qualifier_seq`
    // absorbs the keyword and drops it, so a volatile member behaves
    // exactly like its unqualified twin. This flag exists only so
    // member lookup can tell the two APART when a class declares the
    // `f()` / `f() volatile` PAIR that [atomics.types.operations]
    // mandates: without it the twins are indistinguishable overloads
    // and every call to one is ambiguous. `flatten_class_methods`
    // (ir/lower_collect.cpp) reads it to prune the volatile half from
    // the class's lookup set whenever a plain twin is present — in
    // the collector, not a picker, so every member-call and
    // operator-target resolver sees the same pruned set.
    bool is_volatile_method = false;
    // Set on `FuncDecl` when the source spelled `= 0` (pure virtual
    // member). Used by the `__is_abstract(T)` intrinsic to identify
    // classes that contain at least one pure-virtual member.
    bool is_pure_virtual = false;
    // C9 / [P2573] / C++26 — `= delete("reason")`: set on `FuncDecl`
    // / `FuncDef` / `CtorDecl` / `CtorDef` / `DtorDecl` / `DtorDef`
    // when the source spelled `= delete` (with or without a trailing
    // explanatory string). The optional string-literal payload is
    // stored in `deleted_reason`; an empty `text` means bare
    // `= delete` (no message). Diagnostics produced when the deleted
    // function is selected by overload resolution include the
    // reason verbatim.
    bool is_deleted = false;
    std::string_view deleted_reason;
    // Set on the trailing `NameRef` child of a `MemberAccess` whose
    // source spelled an explicit destructor call: `p->~T()`. The
    // NameRef's `text` still holds the bare class name (`"T"`) —
    // this flag is what tells the IR lowerer to emit a direct
    // destructor invocation rather than reading `T` as a member
    // name. Mirrors how `Capture::is_pack` marks by-reference
    // captures without needing a separate AST kind. On a `QualifiedName`
    // in that slot: the source spelled the qualifier, `p->B::~B()`.
    bool is_destructor_name = false;
    // C++20 [over.match.oper]/9: set on a `BinaryOp !=` node when
    // overload resolution found no viable `operator!=` candidate but
    // did find a viable `operator==`. `resolved_decl` then points to
    // the picked `==` function and the IR lowerer wraps the call's
    // result with `LogicalNot` to materialise `!(a == b)`. The flag
    // travels through `deep_copy` and `substitute` so template
    // instantiations preserve the rewrite without re-running
    // resolve_operator on the substituted node.
    bool is_rewritten_eq = false;
    // #2714 — set on the `UnaryOp &` that `__builtin_addressof(x)` folds
    // to (intrinsics.cpp `try_fold_intrinsic_call`): it is ALWAYS the
    // built-in address-of, never a call of a user-declared `operator&`
    // ([specialized.addressof]/1). The resolver does not consider
    // `operator&` candidates for it (`resolve_operator`), the lowerer
    // binds no target, and type inference answers `X*`. In the payload
    // because `std::addressof<T>`'s instantiated body is a COPY.
    bool is_builtin_addressof = false;
    // C++20 [over.match.oper]/3 rewritten relational candidate: `a < b`
    // (and `>`, `<=`, `>=`) with no viable relational operator but a
    // viable `operator<=>` resolves to that spaceship; the op's own
    // `punct_id` keeps the original relational so the lowerer emits
    // `(a <=> b) <punct_id> 0`. Travels through deep_copy / substitute
    // like `is_rewritten_eq`.
    bool is_rewritten_spaceship = false;
    // C++20 [over.match.oper]/3.4 synthesised REVERSED candidate: for
    // `x == y` / `x != y` the candidate set also contains the operands
    // in the other order, so `5 == s` can select `S::operator==(int)`
    // with `s` as the implicit object argument. Set on the `BinaryOp`
    // when the resolver picked such a candidate; `resolved_decl` then
    // points at the `==` function and the IR lowerer feeds it
    // `children[1]` as the left / receiver operand and `children[0]`
    // as the right one. Composes with `is_rewritten_eq`: a reversed
    // `!=` sets both and lowers as `!(y == x)`. Travels through
    // deep_copy / substitute like the other two rewrite marks.
    bool is_reversed_operands = false;
    // #2026 r2 — with `is_rewritten_spaceship`: the [over.match.oper]/8
    // operator the resolver chose for the rewritten `r @ 0` (or, for a
    // reversed candidate, `0 @ r`) over the spaceship's result `r` —
    // the comparison category's own `operator@(C, int)` / `(int, C)`.
    // Null when no such free operator was found (the lowerer then reads
    // the category's value, or compares a scalar result built-in).
    // Cleared with `resolved_decl` on a `CopyResolvedDecl::No` copy.
    const Declaration* rewritten_zero_cmp = nullptr;
    // CB-201 (a): true when this Node is a TemplateArgList CHILD that the
    // instantiator appended as a default-arg fill (`vector<int>` →
    // `vector<int, allocator<int>>`'s newly-added `allocator<int>`). The
    // existing `default_filled_tids()` pointer-set in instantiate_keys.cpp
    // intentionally does NOT propagate through `deep_copy` (CB-120 — the
    // TID-level "skip refill" mark must stay fresh per substituted
    // body). This flag carries the per-arg "this came from a default"
    // information INSTEAD, and IS preserved by `deep_copy` so the
    // strip-defaults canonicalisers (lower_type.cpp's `spell_arg_strip
    // _filled` + overload_types.cpp's `spell_tid_canonical_arg_strip_filled`)
    // still recognise default-filled args inside substituted bodies'
    // copies of an outer-use-site TID.
    bool is_default_filled_arg = false;
    // #666 / [temp.variadic]/7 — set by `substitute` on a `FoldExpr` or
    // `PackExpansion` whose pattern named two (or more) bound packs of
    // DIFFERENT lengths. Lockstep expansion is impossible there, so the
    // node is kept unexpanded and marked instead; the IR lowerer turns
    // the mark into an "mismatched argument pack lengths" error rather
    // than a silent Placeholder. Carried by `deep_copy` / `substitute`
    // so the verdict survives into the instance body that is lowered.
    bool pack_length_mismatch = false;
    // CB-214 / #1788 — set by `resolve_member_call` (overload_calls.cpp,
    // "CB-214 step 2") on the MEMBER name of `obj.fn(args)` when the
    // name found a class-typed DATA member and the call was pinned
    // to that member's class `operator()` ([over.call.object]). It is
    // the fact that `resolved_decl` is then NOT a member of `obj`'s
    // class: the object of the call is `obj.fn`. Rewritten on every
    // pin, so it always pairs with the current `resolved_decl`; the
    // lowering (lower_call.cpp) reads it instead of inferring the
    // field route from the pin's owner class — an owner that is ALSO
    // a base of `obj` made that inference call the pin on the base
    // subobject.
    bool is_field_callable_pin = false;
    // #2070 — set on a `BinaryOp =` a desugaring SYNTHESIZED from an
    // INITIALIZATION (lower_coroutines.cpp: a spilled local's `T x = e;`
    // → `__frame->f = e;`, an awaiter spill, a parameter copied into the
    // frame): the store CONSTRUCTS its LHS, it does not assign a live
    // object. lower_operators.cpp's `lower_init_store` lowers it as that
    // initialization (#2095 / #2505): a reference member is bound, a class
    // member constructed in place, and a spilled local's store carries its
    // own `VarDecl` as the RIGHT operand (`__frame->f = <T x = e>`), built
    // by the declaration's own route. The IR `Assign` keeps
    // `trivial_bitwise` 0 (a constructing store, ir.h). Also set on the
    // frame class's member `VarDecl` of such a spilled local: the member
    // is constructed by that store, never by the frame's implicit default
    // constructor (ir `Field::constructed_by_owner`, class members only).
    // On the operand of the ramp's `return`: the local IS the result.
    // On a `Capture`: `[v = e]` or `[v = {e}]`, not `[v(e)]` or `[v{e}]`.
    bool is_init_assign = false;
    // On a `BinaryOp =` that was written `x.operator=(y)`: `x` is evaluated
    // before `y`, as in any call.
    // On the `UnaryOp *` of the `*p = y` that was written `p->operator=(y)`: a
    // class `p` is asked for its `operator->`.
    bool is_named_assign = false;
    // #2095 — set on an `ExprStmt` lower_coroutines.cpp synthesizes where a
    // coroutine local's LIFETIME ENDS (the end of its block, a `break` /
    // `continue` leaving it, a `co_return`): its one child names the
    // local. Once the local is spilled the child is `__frame->member` and
    // the IR lowering (`lower_stmt`) destroys the object living there; a
    // local that stayed a plain local (its child still a `NameRef`) is
    // destroyed by its own scope, so the statement lowers to nothing.
    // With several children (the promise and the parameter copies, as the
    // coroutine state dies) each ends in turn, one scope's cleanup (#3212).
    // On a `Block` that is a `TryStmt`'s second child: the ends of the
    // frame locals alive in the `try` body, run when an exception leaves it.
    // On a `DeleteExpr`: the storage of a coroutine frame goes, every object
    // in it having ended.
    bool ends_spilled_local = false;
    // Set on a static data member's `VarDecl` that
    // merge_out_of_line_template_members.cpp moved INTO its class from an
    // out-of-line DEFINITION (`template <class T> int X<T>::n = 1;`, the
    // partial / explicit specialisation forms, `template <> int
    // X<char>::n = 4;`). Its initialiser is the definition's, not an
    // in-class one, so [class.static.data]/4's "an in-class initialiser
    // on a non-inline static member implies const" does NOT apply — the
    // member is an object (fold_variable_templates.cpp
    // `constant_static_data_member_decl`).
    bool is_out_of_line_static_def = false;
    // #2983 — on a LambdaExpr: an immediately-invoked, deduced-return
    // lambda in an alias template's type-id that names the alias's
    // parameters (lower_lambdas.cpp `collect_lambdas_naming`). It keeps
    // its shared closure, but each alias specialisation's copy first
    // tries to type its call from its own `return`s (instantiate_aliases.cpp
    // `stamp_closureless_iife_return`) and drops the closure only when
    // that succeeds. A payload field: the alias expanders' copies carry it.
    bool iife_return_per_specialization = false;
    // parser_rescue: namespace-scope `template class C<args>;`, without extern.
    bool is_explicit_class_instantiation = false;
    // #2194 — on MemberAccess(->); copied with the payload and consumed
    // before lowering can enter its legacy recursive arrow loops.
    ArrowChainError arrow_chain_error = ArrowChainError::None;
    // #2183 — original lambda syntax, preserved on its synthesized class.
    // Empty capture storage does not imply an empty lambda-capture.
    LambdaPointerConversion lambda_pointer_conversion =
        LambdaPointerConversion::NotClosure;
    // #2218: proven member-object refusal, lowered under body-use ownership.
    bool volatile_receiver_unviable = false;
    // #1931 — on the callee NameRef of a range-for's `begin(__range_K)` /
    // `end(__range_K)`, which the resolver rewrote from the member form
    // because the range's class lacks a member named `begin` or one
    // named `end` ([stmt.ranged]/1.3, P0962R1). The name is looked up by ADL ONLY: ordinary
    // unqualified lookup is skipped (a member or local `begin` of the
    // enclosing scope must neither hide nor join the set). Payload, so an
    // instance copy of a rewritten primary body keeps it.
    bool is_adl_only = false;
    // #2442 — the opposite: on the callee NameRef / QualifiedName /
    // TemplateId of a call the resolver unwrapped from `(f)(args)` /
    // `(&f)(args)` (resolver.cpp mark_walk). The parentheses make the
    // postfix-expression no unqualified-id, so the call has NO ADL half
    // ([basic.lookup.argdep]/1); everything else about it is the call
    // `f(args)` — implicit `this`, virtual dispatch, default arguments.
    // Read by `collect_call_candidates`, the one place a call's ADL set
    // is formed. Payload, so an instance copy of the body keeps it.
    bool is_adl_suppressed = false;
    // #3071 — on the NameRef an elaborated-type-specifier folded out of
    // `struct W` / `class W` / `union W` / `enum E`
    // (rules/elaborated_type_spec.cpp). Unlike the #1825 class-key in
    // `keyword_id`, which scope_builder CONSUMES when it decides whether
    // the specifier declares a class, this one stays: lookup of the name
    // ignores every non-type name ([basic.lookup.elab]/1), so a local
    // `int W` cannot be what `struct W* p` names (resolver.cpp). Payload,
    // so an instance copy keeps it.
    bool is_elaborated_type = false;
    // On the first name, `T`, `T::m` or `V<T>`, of what follows a `typename`. Without the word
    // a member of a dependent class is no type in an expression ([temp.res.general]/4).
    bool after_typename = false;
    // #2235: a call through this template-id callee passes more explicit
    // template arguments than any candidate takes; set in INSTANCE bodies
    // (where the resolve walk records no verdict) and lowered as an error
    // under the same body-use ownership as the flag above. 0 = not
    // stamped; otherwise 1 + the longest template-parameter list.
    std::uint16_t excess_template_args_accepted = 0;
    // refbind S4 (#2273): on a call's callee NameRef / QualifiedName (or
    // a member call's method name) whose every candidate the resolve walk
    // PROVED non-viable, in an INSTANCE body (where the walk records no
    // verdict). Lowered as an error under the same body-use ownership as
    // the two flags above — and never re-picked by name.
    // A member explicitly specialized for a concrete class instance has
    // a concrete definition context, even if the primary had dependent bases.
    bool is_concrete_member_specialization = false;
    // Successful lexical lookup before an expression is copied (notably
    // a default argument). A later use cannot invalidate that binding by
    // examining the caller's dependent bases.
    bool unqualified_lookup_bound_at_definition = false;
    // A literal in the place of a non-type template parameter: `N` with N = 0
    // is no null pointer constant ([conv.ptr]/1). A name that came with a template
    // argument, each part of a QualifiedName: it is looked up where the argument was
    // written, and access to it is not asked again.
    bool replaces_template_param = false;
    bool call_proven_unviable = false;
    // …by a check that judges more than "the ranker refused every candidate"
    // (#892, #1518, #888): reported only with a proof that the program
    // instantiates the body (`Module::UntypedSite::needs_use_proof`).
    bool unviable_needs_use_proof = false;
    // Proven operator ambiguity; diagnosed when its body is used.
    bool operator_proven_ambiguous = false;
    // A nameless NamespaceDecl produced by a braced language-linkage
    // specification, distinct from an actual unnamed namespace.
    bool is_linkage_spec = false;
    bool is_c_linkage_spec = false;
    // On the member of a closure for a simple capture: what the captured
    // variable is declared as, which `decltype(x)` in the body names. `Own`: the
    // member of an init-capture, a variable of its own, which has no initializer
    // in the closure made for one instance of a template.
    enum class CapturedAs : std::uint8_t { None, Object, LvalueRef, RvalueRef, Own };
    CapturedAs captured_as = CapturedAs::None;
    // The `const` of that member's type is the one of an enclosing closure's
    // copy, not of the variable: `[=] { [&] { decltype(x) y; }; }`.
    bool captured_const_added = false;
    // #2240: on a RequiresExpr or a TemplateId, the scope it is WRITTEN in
    // (stamped by build_scopes) — the context access checks belong to: of the
    // requirements, and of the concept a template-id names. A payload field,
    // so every substituted copy keeps it.
    const Scope* requires_definition_scope = nullptr;
    // #2356: a namespace-function overload set has no unique declaration
    // pin. Preserve its ordinary lookup context when the expression is
    // copied out of its definition; ADL still uses the call arguments.
    const Scope* ordinary_lookup_scope = nullptr;
    // The lexical context of an unevaluated operand, also used by key readers.
    const Scope* decltype_definition_scope = nullptr;
    // Phase-1 / late-binding back-pointer to the resolved `Declaration`.
    // Populated by two paths:
    //  * `mark_dependent_names` — captures the **phase-1 binding** on
    //    a NameRef when ordinary lookup at template-definition scope
    //    yields a single non-dependent candidate ([temp.res]). The
    //    binding is then stable across instantiation: `deep_copy`
    //    preserves it, so substituted clones inherit the same
    //    Declaration without re-running lookup in the (different)
    //    instance scope. Dependent NameRefs are not bound here —
    //    they get replaced wholesale by `substitute` instead.
    //  * `resolve_overloads` — sets it on `CallExpr` / call-callee
    //    `NameRef` / `QualifiedName` after argument-dependent
    //    overload resolution narrows to a winner.
    //
    // The ONE field whose copying is site-dependent: `substitute.cpp`'s
    // `walk()` deliberately filters it (see `CopyResolvedDecl` below).
    const Declaration* resolved_decl = nullptr;
};
// The kind-bits assert next to `kIntLitKindShift` assumes this width.
static_assert(sizeof(NodePayload::int_literal_form) == 1,
              "kIntLitKindShift's static_assert assumes an 8-bit field");

struct Node : NodePayload {
    // Everything below is deliberately NOT part of the payload — a node
    // copy must NOT carry it. Keeping these out of `NodePayload` makes
    // that structural rather than a rule someone has to remember.
    // Exception IDs refer to the census above `copy_node_payload`.

    // [E2] CB-215: per-Node identity, never reused (monotonic across
    // process). Distinguishes the freed Node previously at this address
    // from the new Node now at this address. A copy must get a FRESH
    // serial — copying it would defeat `NodeKey`'s address-reuse guard.
    std::uint64_t serial = node_next_serial();
    // [E3] Each copy site owns its own recursion (that is the entire
    // reason four of them exist); `ChildList` is move-only besides.
    ChildList children;
    NodeLiveTicket live_ticket_;
    // [E4] Parser-driver clean flag: set by step() when a level-local
    // fixpoint converges with no firings in this node's subtree.
    // Subsequent run() passes skip recursive descent into clean
    // children. Cleared whenever the node's content is mutated.
    // Initialized to false (a fresh node always needs at least one
    // step() before it can be considered clean). Never copied: `false`
    // is the conservative value, and copying `true` onto a fresh node
    // would make the driver skip a subtree that must be re-examined.
    bool parse_clean = false;
    // [E5] below; declared here so the two flags share one padding slot.
    bool skel_walked = false;
    // A `<` token, or the TemplateId made of it, whose name the file declares
    // as a variable template, a function template or a concept and as no type
    // (parser/angle_roles.h): an operand, never a type. Read while parsing
    // only. Never copied: `false` means undecided.
    bool names_value_template = false;
    // Has `SymbolTable::bind_node_scope` ever bound a scope to this node? Every walk asks
    // `scope_for` of every node, and nearly every answer is "none". Never copied, as
    // `serial`: the scope is bound to this node.
    mutable bool scope_bound = false;
    // How many Declarations and Scopes name this node: it lives as long as they do.
    mutable NodeNameCount named;
    // [E4] Owning TreeRewriter instance's epoch when parse_clean was set.
    // Stale across instances: a clean mark from rewriter A is
    // meaningless to rewriter B since B has a different rule set
    // and may match where A didn't. The driver checks
    // `parse_clean_epoch == self.epoch_` lazily during descent and
    // invalidates the flag on mismatch. Avoids an O(N) up-front
    // tree walk per run().
    std::uint32_t parse_clean_epoch = 0;
    // [E5] Skeleton-walk marker: set by walk_recursive at end of its
    // bottom-up pass. On re-entry (e.g. a node that's been moved into
    // a fresh wrapper container — namespace_decl_logic wrapping
    // Block-as-NamespaceBody — gets walked again as part of the
    // wrapper's children), we skip the recurse + compose passes
    // (children already canon'd) but still run decl-folding, which
    // is the only work that's actually new for the re-walk. Cleared
    // implicitly by zero-init on construction. Never copied, same
    // conservative-`false` argument as [E4]. (The field is `skel_walked`,
    // declared next to `parse_clean` above.)
};

inline void std::default_delete<Node>::operator()(Node* n) const noexcept {
    if (n->named.count && NodeKeeper::take(n)) return;
    delete n;
}

// #472 — whether `copy_node_payload` carries `resolved_decl` across.
// This is the single behavioral difference between the copy sites, and
// it is LOAD-BEARING; it is spelled as a named argument at each call
// site so it can never degrade back into a silent omission.
enum class CopyResolvedDecl {
    Yes,  // sites 1/3/4: phase-1 bindings are stable across instantiation
    No,   // site 2 (`walk`): re-resolve at instance scope — see [E1]
};

// #472 — THE Node payload copy. The four copy sites (below) each keep
// their own recursion/substitution logic and share this for the scalar
// payload, so a new `Node` field can no longer be dropped by three of
// them. Does not touch `dst.children`, `dst.serial`, or the driver
// marks: those live in `Node`, not `NodePayload`, so they are excluded
// structurally.
//
// Copy sites, and the census of all 29 `Node` fields x 4 sites
// (verified 2026-08-08; the full write-up with evidence is in
// autofix/task-472-progress.md):
//
//   1. `deep_copy`                    parser/ast.cpp
//   2. `walk` inline copy             semantics/substitute.cpp
//   3. `clone_with_namesubst`         semantics/substitute.cpp
//   4. `deep_copy_with_substitution`  semantics/expand_template_for.cpp
//
// PAYLOAD (24) — copied identically by all four sites, i.e. every
// member of `NodePayload`: kind, start_loc, end_loc, keyword_id,
// punct_id, text, int_value, float_value, ud_suffix, type_modifiers,
// is_dependent, is_pack, is_defaulted, is_noexcept, is_final,
// is_pure_virtual, is_deleted, deleted_reason, is_destructor_name,
// is_rewritten_eq, is_rewritten_spaceship, is_reversed_operands,
// is_default_filled_arg, resolved_decl [E1].
//
// NAMED EXCEPTIONS — intentional, evidenced, do NOT unify:
//   [E1] `resolved_decl`: site 2 filters by `DeclKind` (+ the CB-75
//        primary-class-scope guard) so instance bodies re-resolve
//        instead of pointing back at the template's own ParamDecls;
//        sites 1/3/4 copy it raw. Passed as `CopyResolvedDecl::No`
//        plus site 2's own policy block. Evidence: the comment at
//        substitute.cpp's `walk`, and CLAUDE.md's note that
//        `substitute()` fires only on NameRefs pre-marked
//        `is_dependent`.
//   [E2] `serial`, [E3] `children`, [E4] `parse_clean` /
//        `parse_clean_epoch`, [E5] `skel_walked`: skipped by all four
//        sites — see the comments on those members in `Node`.
//   [E6] the PackExpansion shell in substitute.cpp is NOT a copy site.
//        It synthesizes a fresh wrapper; `pack_expansion.cpp` builds
//        these nodes with kind + locs + children only, which is
//        exactly what the shell sets. Left hand-written on purpose —
//        routing it through here would start copying `is_dependent`
//        et al. onto the wrapper, a behavior change.
void copy_node_payload(Node& dst, const Node& src,
                       CopyResolvedDecl rd = CopyResolvedDecl::Yes);

// CB-215: composite key for `unordered_map<const Node*, T>` patterns.
// Use NodeKey/NodeKeyHash for any pointer-keyed Node container whose
// lifetime spans a phase where Nodes can be freed and addresses
// recycled by the allocator. The (ptr, serial) pair distinguishes the
// new Node at a recycled address from whatever Node was previously
// there — `find(NodeKey{p, p->serial})` misses any stale entry from a
// freed Node that shared the address, returning the correct "absent"
// result instead of a false positive routed by hash on `p` alone.
struct NodeKey {
    const Node* ptr = nullptr;
    std::uint64_t serial = 0;
    NodeKey() = default;
    explicit NodeKey(const Node* p)
        : ptr(p), serial(p ? p->serial : 0) {}
    NodeKey(const Node* p, std::uint64_t s) : ptr(p), serial(s) {}
    bool operator==(const NodeKey& o) const {
        return ptr == o.ptr && serial == o.serial;
    }
    bool operator!=(const NodeKey& o) const { return !(*this == o); }
};

struct NodeKeyHash {
    std::size_t operator()(const NodeKey& k) const noexcept {
        // Mix pointer (high entropy) with serial (low entropy but
        // distinguishes recycled addresses). xor is fine — they're
        // independent sources, collisions remain bounded by either.
        return std::hash<const Node*>{}(k.ptr)
             ^ (std::hash<std::uint64_t>{}(k.serial) << 1);
    }
};

// CB-215: use these in place of `unordered_map<const Node*, T>` /
// `unordered_set<const Node*>` for any container whose lifetime may
// cross AST-mutation boundaries (instantiate, expand, fold, eval,
// etc.). For purely function-local sets that live a single recursive
// walk, plain `unordered_set<const Node*>` is fine — no Node deletion
// can happen between insert and lookup.
template <typename T>
using NodeKeyMap = std::unordered_map<NodeKey, T, NodeKeyHash>;
using NodeKeySet = std::unordered_set<NodeKey, NodeKeyHash>;

// Wrap a lexer Token into a fresh Node. Punctuator/keyword IDs and literal
// values are extracted from the token's payload variant.
NodePtr wrap_token_as_node(const Token& token);

// Recursive deep clone. Each Ambiguous alternative owns its own subtree, so
// when a rule emits two interpretations of the same input it must copy the
// shared children rather than alias them.
NodePtr deep_copy(const Node& node);

// Are `a` and `b` one declaration of the source: a node and its copy in an instance, or two copies? They stand at
// one place, but so does all that a macro writes: there the order in the TU tells them apart.
bool is_one_declaration(const Node& a, const Node& b);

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

// w12-r3 — a builtin type's IDENTITY is (primary keyword, these bits).
// `TypeKeywordRule` already folds every keyword order into one node
// (`long signed int` / `int signed long` / `signed long` → Int + Long
// + Signed; `unsigned` → Int + Unsigned; `double long` → Double +
// Long), so the only redundancy left in the bits is `signed`, which
// [basic.fundamental]/1 makes type-significant for `char` alone:
// `signed int` IS `int`, `signed long` IS `long`, while `signed char`
// is a third character type distinct from `char`. Every identity
// question — the canonical speller's BuiltinType arm, `types_equal`,
// the out-of-line member matcher, the traits folds — asks THESE bits,
// so two spellings of one type can never read as two types.
inline std::uint8_t builtin_identity_modifiers(KeywordId kw,
                                               std::uint8_t mods) {
    if (kw != KeywordId::Char) {
        mods = static_cast<std::uint8_t>(mods & ~kTypeModSigned);
    }
    return mods;
}

// Return the wrapped declaration of a `TemplateDecl`. Skips the
// optional `RequiresClause` sitting between the TemplateParamList and
// the wrapped decl (C++20 trailing template-level requires-clause).
// Returns null when the input is malformed (fewer than 2 children).
// Callers must check kind: `n.kind == NodeKind::TemplateDecl`.
const Node* template_wrapped_decl(const Node& template_decl);

// The TEMPLATE-LEVEL constraint of a `TemplateDecl`: the expression
// inside the optional `RequiresClause` that `template_wrapped_decl`
// skips (`template<class U> requires <Expr> Decl`). Null when the head
// carries no requires-clause. Borrowed pointer into the AST. The
// SHAPE lives here, next to the accessor that already knows it; the
// PREDICATE that decides satisfaction is `evaluate_constraint`
// (semantics/constraint.h) and there is only one of those.
const Node* template_head_constraint(const Node& template_decl);

// Is `op` (an `OperatorName`) a conversion-function-id, and if so its
// conversion-type-id. Since #1223 r2 there is ONE encoding for every
// conversion target: the whole type rides as the OperatorName's ONE
// child — a bare builtin (`operator unsigned long`) or name (`operator
// W`), cv-qualified (#814), a template-id or qualified name (#1217),
// or, once `conversion-op-decl` has absorbed the declarator, the
// ptr-operator wrappers (`operator W&`, #1223). The flat `keyword_id` /
// `type_modifiers` / `text` encoding the two bare forms used is gone;
// `keyword_id` is left to `operator new` / `delete` / `co_await`,
// `punct_id` to the punctuator operators, `ud_suffix` to literals.
const Node* conv_target_of_operator_name(const Node& op);

// Do two `OperatorName`s name the same operator? A conversion function
// is compared by its spelled name (`spell_conversion_target`, the key
// `scope_builder` files it under); every other operator by its
// identity fields. THE predicate for "does this out-of-line definition
// name that declaration" — `merge_out_of_line_template_members` and
// `lower_collect` both ask it (#1223 r2: they used to keep one each).
bool same_operator_name(const Node& a, const Node& b);

// #814 — append the source spelling of a conversion operator's target
// type to `out`: cv-qualifiers in declaration order, then the builtin
// or user-defined base (`const char`, `volatile unsigned long`,
// `const MyClass`), template-ids and qualified names (#1217), and —
// since #1223 — the ptr-operator declarators (`operator W&` is
// `operator W&`, no longer `operator W`: [class.conv.fct]/1 makes the
// reference part of the conversion-type-id) and non-type arguments by
// value (`operator W<3>`). Returns false for a shape it cannot spell,
// in which case `out` is left unusable and the caller must give up.
//
// THE spelling of a conversion-function NAME, for EVERY encoding there
// is (the one child of `conv_target_of_operator_name`) — `scope_builder`
// (symbol-table key), `lower_collect` (IR dispatch handle),
// `same_operator_name`, instantiate_keys.cpp's instance head
// (`spell_operator_name`) and overload_initialization.cpp's `user_defined_conversion`
// (the by-name probe of a source class's conversion functions) all call
// THIS, or the keys drift apart and the callsite stops finding the
// function. Never re-spell it locally. It is a SOURCE-spelling contract on purpose and
// not a `canonical::spell` preset: `scope_builder` files the key before
// any name is resolved, so every engine contract (alias peel, the
// owner-class / namespace prefix of `spell_owner_class_prefix`) would
// spell the same node differently there and at `lower_collect` time.
bool spell_conversion_target(const Node& target, std::string& out);
