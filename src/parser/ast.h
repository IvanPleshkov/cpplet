#pragma once

#include "lexer/source_location.h"
#include "lexer/token.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iterator>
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
    TemplateForStmt, // template for (Type Name : InitList-or-pack) body —
                     // P1306 expansion statement. Children = (Type,
                     // NameRef, range-Expr, body). At fold time the
                     // body is unrolled once per range element with
                     // the loop var substituted; the source AST shape
                     // mirrors `RangeForStmt`'s.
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
    BaseSpec,      // `: [virtual]? [access]? Name` after a class head. keyword_id holds the
                   // access (Invalid = unspecified). int_value = 1 marks `virtual` base.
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
    DeductionGuide, // `template<…> Tmpl(args) -> Tmpl<…>;` — a C++17
                    // explicit class-template argument deduction guide.
                    // Children = (TemplateParamList, ArgList of guide
                    // param-type NameRefs/types, TemplateId result).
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

// Container for a Node's children. Wraps a dense `std::vector<NodePtr>`
// and maintains parallel invariants the parser driver relies on for
// fast dispatch:
//   - `kinds_`: shadow array of NodeKind values (1 byte each). Avoids
//     the unique_ptr-then-Node dereference in the inner scan loop.
//   - `kind_present_`: 128-bit mask of kinds present among children.
//   - `kind_count_`: count of children per kind (for incremental
//     mask updates on erase).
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
    }
    void clear() noexcept {
        data_.clear();
        kinds_.clear();
        kind_count_.fill(0);
        kind_present_[0] = kind_present_[1] = 0;
    }

    void push_back(NodePtr p) {
        const std::uint8_t k = kind_byte(p.get());
        data_.push_back(std::move(p));
        kinds_.push_back(k);
        if (k < 128) inc_kind(k);
    }
    void emplace_back(NodePtr p) { push_back(std::move(p)); }
    void pop_back() {
        const std::uint8_t k = kinds_.back();
        if (k < 128) dec_kind(k);
        kinds_.pop_back();
        data_.pop_back();
    }

    iterator insert(iterator pos, NodePtr p) {
        const std::size_t idx = static_cast<std::size_t>(pos - data_.begin());
        const std::uint8_t k = kind_byte(p.get());
        auto it = data_.insert(pos, std::move(p));
        kinds_.insert(kinds_.begin() + idx, k);
        if (k < 128) inc_kind(k);
        if (positions_) {
            // Shift all positions >= idx up by 1, then add the new one.
            const auto idx32 = static_cast<std::uint32_t>(idx);
            for (auto& v : *positions_) {
                for (auto& p32 : v) if (p32 >= idx32) ++p32;
            }
            if (k < 128) {
                auto& v = (*positions_)[k];
                v.insert(std::upper_bound(v.begin(), v.end(), idx32), idx32);
            }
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
        for (std::size_t k = 0; k < n; ++k) {
            const std::uint8_t kk = kind_byte(data_[idx + k].get());
            kinds_[idx + k] = kk;
            if (kk < 128) inc_kind(kk);
        }
        return out;
    }

    // Assign from a raw std::vector<NodePtr> (semantic passes still
    // construct child collections in plain vectors and swap them in
    // at the end). Recomputes the shadow state from scratch.
    ChildList& operator=(std::vector<NodePtr>&& other) {
        data_ = std::move(other);
        kinds_.assign(data_.size(), 0xFF);
        kind_count_.fill(0);
        kind_present_[0] = kind_present_[1] = 0;
        for (std::size_t i = 0; i < data_.size(); ++i) {
            const std::uint8_t k = kind_byte(data_[i].get());
            kinds_[i] = k;
            if (k < 128) inc_kind(k);
        }
        return *this;
    }

    iterator erase(iterator pos) {
        const std::size_t idx = static_cast<std::size_t>(pos - data_.begin());
        const std::uint8_t k = kinds_[idx];
        if (k < 128) dec_kind(k);
        kinds_.erase(kinds_.begin() + idx);
        return data_.erase(pos);
    }
    iterator erase(iterator first, iterator last) {
        const std::size_t s = static_cast<std::size_t>(first - data_.begin());
        const std::size_t e = static_cast<std::size_t>(last - data_.begin());
        for (std::size_t i = s; i < e; ++i) {
            const std::uint8_t k = kinds_[i];
            if (k < 128) dec_kind(k);
        }
        kinds_.erase(kinds_.begin() + s, kinds_.begin() + e);
        return data_.erase(first, last);
    }

    // Tombstone-based erase: nullifies slot(s) in place WITHOUT
    // shifting subsequent elements. The vector retains its size and
    // tombstone slots show up as null `data_[i]` with `kinds_[i] ==
    // 0xFF`. Pairs with `compact()` to reclaim slots when the driver
    // is ready to expose a dense view to the rest of the system.
    void erase_tomb(std::size_t idx) {
        const std::uint8_t k = kinds_[idx];
        if (k < 128) {
            dec_kind(k);
            if (positions_) {
                auto& v = (*positions_)[k];
                const auto p32 = static_cast<std::uint32_t>(idx);
                auto it = std::lower_bound(v.begin(), v.end(), p32);
                if (it != v.end() && *it == p32) v.erase(it);
            }
        }
        kinds_[idx] = 0xFF;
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
                }
                ++write;
            }
        }
        data_.resize(write);
        kinds_.resize(write);
        tombstone_count_ = 0;
        if (positions_) {
            for (auto& v : *positions_) v.clear();
            for (std::size_t i = 0; i < kinds_.size(); ++i) {
                const std::uint8_t k = kinds_[i];
                if (k < 128) (*positions_)[k].push_back(
                    static_cast<std::uint32_t>(i));
            }
        }
    }

    // Driver fast-path: read kind without dereferencing the unique_ptr.
    // Returns 0xFF when the slot is null (post-move tombstone).
    std::uint8_t kind_at(std::size_t i) const noexcept { return kinds_[i]; }
    const std::uint8_t* kinds_data() const noexcept { return kinds_.data(); }

    // Driver fast-path: which kinds are present anywhere among the
    // children. Lower 64 kinds in [0], upper 64 in [1]. Maintained
    // incrementally on every mutation method.
    std::uint64_t kind_mask_lo() const noexcept { return kind_present_[0]; }
    std::uint64_t kind_mask_hi() const noexcept { return kind_present_[1]; }


    // Called by the driver after a rule has performed an in-place
    // mutation through `operator[]` (e.g., `std::move` followed by
    // assignment to a new node). Refreshes the shadow kind for `i`.
    void refresh_kind(std::size_t i) {
        const std::uint8_t old_k = kinds_[i];
        const std::uint8_t new_k = kind_byte(data_[i].get());
        if (old_k == new_k) return;
        if (old_k == 0xFF && data_[i] && tombstone_count_ > 0) {
            --tombstone_count_;
        }
        const auto p32 = static_cast<std::uint32_t>(i);
        if (old_k < 128) {
            dec_kind(old_k);
            if (positions_) {
                auto& vo = (*positions_)[old_k];
                auto it = std::lower_bound(vo.begin(), vo.end(), p32);
                if (it != vo.end() && *it == p32) vo.erase(it);
            }
        }
        kinds_[i] = new_k;
        if (new_k < 128) {
            inc_kind(new_k);
            if (positions_) {
                auto& vn = (*positions_)[new_k];
                vn.insert(std::upper_bound(vn.begin(), vn.end(), p32), p32);
            }
        }
    }

    // Raw vector access for the legacy semantic passes that explicitly
    // need `std::vector<NodePtr>` semantics. New callers should prefer
    // the wrapper API.
    std::vector<NodePtr>& raw() noexcept { return data_; }
    const std::vector<NodePtr>& raw() const noexcept { return data_; }

private:
    static std::uint8_t kind_byte(const Node* n);  // defined out-of-line — needs Node layout
    void inc_kind(std::uint8_t k) {
        if (++kind_count_[k] == 1) {
            kind_present_[k >= 64 ? 1 : 0] |= (1ULL << (k & 63));
        }
    }
    void dec_kind(std::uint8_t k) {
        if (kind_count_[k] > 0 && --kind_count_[k] == 0) {
            kind_present_[k >= 64 ? 1 : 0] &= ~(1ULL << (k & 63));
        }
    }
    std::vector<NodePtr> data_;
    std::vector<std::uint8_t> kinds_;
    std::array<std::uint32_t, 128> kind_count_{};
    std::array<std::uint64_t, 2> kind_present_{0, 0};
    std::size_t tombstone_count_ = 0;
public:
    // Per-kind sorted vector of current vector indices. Lazily
    // allocated — the driver calls `build_positions_index()` when
    // the children list is large enough for the index to amortise
    // its overhead. Maintained by `erase_tomb` and `refresh_kind`
    // afterwards; ignored by the dense `erase`/`insert` paths used
    // outside the parser fixpoint.
    bool has_positions_index() const noexcept {
        return static_cast<bool>(positions_);
    }
    const std::vector<std::uint32_t>& positions_of(std::uint8_t k) const noexcept {
        return (*positions_)[k];
    }
    void build_positions_index() {
        if (positions_) return;
        positions_.reset(new PositionsArray);
        for (std::size_t i = 0; i < kinds_.size(); ++i) {
            const std::uint8_t k = kinds_[i];
            if (k < 128) (*positions_)[k].push_back(static_cast<std::uint32_t>(i));
        }
    }
private:
    using PositionsArray = std::array<std::vector<std::uint32_t>, 128>;
    std::unique_ptr<PositionsArray> positions_;
};

struct Node {
    NodeKind kind = NodeKind::Root;
    SourceLocation start_loc{};
    SourceLocation end_loc{};
    ChildList children;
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
    // Parser-driver clean flag: set by step() when a level-local
    // fixpoint converges with no firings in this node's subtree.
    // Subsequent run() passes skip recursive descent into clean
    // children. Cleared whenever the node's content is mutated.
    // Initialized to false (a fresh node always needs at least one
    // step() before it can be considered clean).
    bool parse_clean = false;
    // Variadic-template marker: set on `TemplateTypeParam` /
    // `TemplateNonTypeParam` / `ParamDecl` when the source spelled it
    // as a parameter pack (`typename... Ts` / `Args... args`). The
    // substitution / deduction layer reads this to decide whether a
    // single Node or a vector of Nodes binds to the name.
    bool is_pack = false;
    // S12 marker: set on `FuncDecl` / `FuncDef` when the source spelled
    // a trailing `= default` (or for ctors/dtors, the `= default` after
    // the param list). Used by `derive_comparison_ops` to find defaulted
    // `operator<=>` declarations so `<`, `<=`, `>`, `>=` can be
    // synthesised as siblings in the same ClassBody.
    bool is_defaulted = false;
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
    // keyword. cpplet doesn't enforce final-ness for inheritance
    // yet — the flag is consumed by the `__is_final(T)` intrinsic.
    bool is_final = false;
    // Set on `FuncDecl` when the source spelled `= 0` (pure virtual
    // member). Used by the `__is_abstract(T)` intrinsic to identify
    // classes that contain at least one pure-virtual member.
    bool is_pure_virtual = false;
    // Set on the trailing `NameRef` child of a `MemberAccess` whose
    // source spelled an explicit destructor call: `p->~T()`. The
    // NameRef's `text` still holds the bare class name (`"T"`) —
    // this flag is what tells the IR lowerer to emit a direct
    // destructor invocation rather than reading `T` as a member
    // name. Mirrors how `Capture::is_pack` marks by-reference
    // captures without needing a separate AST kind.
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
