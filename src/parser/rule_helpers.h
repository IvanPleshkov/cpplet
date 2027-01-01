#pragma once

#include "lexer/token.h"
#include "parser/ast.h"
#include "parser/layout_attributes.h"
#include "parser/rule.h"
#include "parser/rules/intrinsic_names.h"

#include <algorithm>
#include <cstddef>

// Inline helpers shared by every rewrite rule. Kept header-only so each
// rule .cpp gets its own inlined copy; the helpers are small enough that
// link-time deduplication is fine. Keep this file dependency-light —
// any heavy logic that belongs to a single rule should stay in that
// rule's .cpp.

namespace rules {

// Shared boundary proof for anonymous arrays in template arguments.
// first_bracket_offset is relative to the type's position i.
bool anonymous_array_template_argument(const Node& p, std::size_t i,
                                       std::size_t lt_idx, int first_bracket_offset);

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
        case NodeKind::ReflectionExpr:
        case NodeKind::SpliceExpr:
        case NodeKind::ThisExpr:
        case NodeKind::TemplateId:
        case NodeKind::InitList:
        case NodeKind::DesignatedInit:
        case NodeKind::RequiresExpr:
        case NodeKind::LambdaExpr:
        case NodeKind::NoexceptExpr:
        case NodeKind::TypeidExpr:
        case NodeKind::CoAwaitExpr:
        case NodeKind::CoYieldExpr:
        case NodeKind::NewExpr:
        case NodeKind::DeleteExpr:
        case NodeKind::CommaExpr:
        case NodeKind::ThrowExpr:
        // PackExpansion in an arg / template-arg position is Expr-
        // shaped; downstream rules (arg-list, template-id, etc.)
        // accept it as one slot.
        case NodeKind::PackExpansion:
        case NodeKind::SizeofPack:
        case NodeKind::PackIndex:
        case NodeKind::FoldExpr:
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
        || k == NodeKind::MemberPointerType
        || k == NodeKind::ReferenceType
        // PackExpansion of a Type pattern (`Ts...` in template-arg
        // list) — accepted in type-position slots.
        || k == NodeKind::PackExpansion
        // PackIndex (`Ts...[N]`) may appear in either expression or
        // type-position slots; the substitute pass resolves which by
        // examining the N-th element's kind.
        || k == NodeKind::PackIndex
        || k == NodeKind::ArrayType
        || k == NodeKind::QualifiedType
        || k == NodeKind::TemplateId
        || k == NodeKind::DecltypeExpr
        || k == NodeKind::ConstrainedAutoType
        || k == NodeKind::FunctionType
        // SpliceExpr appears in both expression and type slots; at
        // fold time it's replaced by either a NameRef-of-entity
        // (expression) or a NameRef-of-type (type-id).
        || k == NodeKind::SpliceExpr;
}

// A type spec built only from BuiltinType / QualifiedType / PointerType /
// ArrayType — no NameRef anywhere, so it is unambiguously a *type*: a
// ParenGroup holding it is a C-style cast's type-id (or a `sizeof` /
// `alignof` / `alignas` operand), never a parenthesised value or a
// call's argument list. ONE copy,
// shared by `cast-builtin`, `binary-op` and `cast-unary-ambig` (the
// first two kept private copies until the third consumer, the double
// cast `(int)(u8)-1`, came along). `(void*)v`, `(const char*)"x"`,
// `(int[3])` qualify; `(MyClass*)p` does not — it is cast-builtin's
// decorated-named-type path. `decltype(e)` is a type whatever `e` names.
inline bool is_pure_builtin_type_spec(const Node& n) {
    if (n.kind == NodeKind::BuiltinType || n.kind == NodeKind::DecltypeExpr) return true;
    if (n.kind == NodeKind::QualifiedType
        || n.kind == NodeKind::PointerType
        || n.kind == NodeKind::ArrayType) {
        for (const auto& c : n.children) {
            if (!c) continue;
            // Skip non-type children (an array size IntegerLit).
            if (c->kind == NodeKind::IntegerLit) continue;
            if (!is_pure_builtin_type_spec(*c)) return false;
        }
        return true;
    }
    return false;
}

// The fixpoint may discover a type after the skeleton's composer ran.
// Reuse that composer only for a definite type or a marked parameter
// list; bare expression names must retain their operator reading.
inline bool can_compose_late_type(const Node& parent, const Node* type) {
    return type && is_type_kind(type->kind)
        && ((parent.kind == NodeKind::ParenGroup && parent.is_pack)
            || !is_expr_kind(type->kind));
}

// Where ordinary top-level-shaped declarations may appear: at file
// scope (Root) and inside a namespace body. Used by func-def /
// class-decl / namespace-decl / var-decl (which additionally permits
// Block and ClassBody for locals and fields).
inline bool is_decl_scope_kind(NodeKind k) {
    return k == NodeKind::Root || k == NodeKind::NamespaceBody;
}

// #2239 — may `prev` (the live sibling before a declaration's type head)
// END a previous declaration or lead into this one? A namespace-scope
// declaration starts after nothing, a `;`, a finished declaration, a
// decl-specifier keyword (`static`, `constexpr`, `inline`, …), a
// modifier list, an attribute list or a template parameter list. Anything
// else — a cast's ParenGroup, `sizeof`, an operator — leaves the head in
// an EXPRESSION (`int y = (int)a * N::b;`).
inline bool left_is_declaration_boundary(const Node* prev) {
    if (!prev) return true;
    switch (prev->kind) {
        case NodeKind::TokenPunct:
            return prev->punct_id == PunctuatorId::Semicolon;
        case NodeKind::TokenKw:
            switch (prev->keyword_id) {
                case KeywordId::Static: case KeywordId::Inline:
                case KeywordId::Constexpr: case KeywordId::Constinit:
                case KeywordId::Const: case KeywordId::Volatile:
                case KeywordId::Extern: case KeywordId::ThreadLocal:
                    return true;
                default:
                    return false;
            }
        case NodeKind::VarDecl: case NodeKind::FuncDef: case NodeKind::FuncDecl:
        case NodeKind::ClassDecl: case NodeKind::EnumDecl:
        case NodeKind::NamespaceDecl: case NodeKind::TemplateDecl:
        case NodeKind::DeclModifierList: case NodeKind::TemplateParamList:
        case NodeKind::AttributeList: case NodeKind::UsingDecl:
        // Not folded yet when this rule runs (fold order): the `}`-closed
        // body of a previous class / namespace / function, and a
        // `[[attribute]]` still a nested BracketGroup. Neither can sit
        // right before a type head inside an expression.
        case NodeKind::Block: case NodeKind::ClassBody:
        case NodeKind::NamespaceBody:
            return true;
        case NodeKind::BracketGroup:
            return prev->children.size() == 1 && prev->children[0]
                   && prev->children[0]->kind == NodeKind::BracketGroup;
        default:
            return false;
    }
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

// A block-scope variable declaration carrying decl-specifier keywords:
// `DeclModifierList(constexpr|static|..., VarDecl)` (decl-modifier's
// fold). The init-statement slots of `for` / `if` / `switch` accept it
// next to a bare VarDecl (#1710). Deliberately NOT a member of
// `is_stmt_kind`, which also answers "is this a loop / if BODY".
inline bool is_modified_var_decl(const Node* n) {
    return n && n->kind == NodeKind::DeclModifierList
        && !n->children.empty() && n->children.back()
        && n->children.back()->kind == NodeKind::VarDecl;
}

// The VarDecl a header declaration declares: the wrapped one of a
// modified declaration — a `constexpr` condition declaration is one
// (#1801) — and `n` itself otherwise. The lowering finds the header's
// IR Variable through this node (`Variable::ast_back`).
inline const Node* header_var_decl(const Node* n) {
    return is_modified_var_decl(n) ? n->children.back().get() : n;
}

inline bool is_stmt_kind(NodeKind k) {
    switch (k) {
        case NodeKind::ReturnStmt:
        case NodeKind::CoReturnStmt:
        case NodeKind::ExprStmt:
        case NodeKind::VarDecl:
        case NodeKind::IfStmt:
        case NodeKind::WhileStmt:
        case NodeKind::ForStmt:
        case NodeKind::RangeForStmt:
        case NodeKind::TemplateForStmt:
        case NodeKind::DoStmt:
        case NodeKind::SwitchStmt:
        case NodeKind::CaseLabel:
        case NodeKind::DefaultLabel:
        case NodeKind::BreakStmt:
        case NodeKind::ContinueStmt:
        case NodeKind::GotoStmt:
        case NodeKind::LabelStmt:
        case NodeKind::AsmStmt:
        case NodeKind::TryStmt:
        case NodeKind::Block:
        case NodeKind::ContractAssertStmt:
        // A folded null statement (#574's `empty-stmt`) is a statement
        // like any other — without this the loop/if rules refused it as
        // a BODY and `while (a--) ;` never folded (#654). `EmptyStmt`
        // only ever appears where a statement was written, so no rule
        // gains a shape it should have declined: the for-header slots
        // that also carry `EmptyStmt` live inside a ParenGroup, which
        // `empty-stmt` does not enter and the body tests never see.
        case NodeKind::EmptyStmt:
            return true;
        default:
            return false;
    }
}

// The header-slot question of `if` / `switch` / `while`: is slot 0 a
// STATEMENT (an init-statement or a condition declaration) rather than
// the controlling expression? `is_stmt_kind` plus the modified variable
// declaration above (#1710) -- the one predicate the parser rules, the
// scope builder and the lowering share, so the three can never
// classify one header differently.
// A top-level semicolon or a folded statement distinguishes a control
// header from a function parameter/argument group.
inline bool is_statement_header(const Node& n) {
    if (n.kind != NodeKind::ParenGroup) return false;
    for (const auto& c : n.children)
        if (c && ((c->kind == NodeKind::TokenPunct
                   && c->punct_id == PunctuatorId::Semicolon)
                  || c->kind == NodeKind::ExprStmt
                  || c->kind == NodeKind::VarDecl)) return true;
    return false;
}

// A structured binding declaration is a simple-declaration too
// ([dcl.pre]/1), so it may stand as the init-statement of `if` /
// `switch` / `for` (#2720). The parser rules never leave it bare in a
// header slot: `take_init_statement` wraps it in a `Block`, the shape
// the multi-declarator init already has, so the scope builder and the
// lowering see one Block-in-slot-0 form and the tuple-like desugaring
// can splice its replacement VarDecls into that Block.
inline bool is_header_stmt(const Node* n) {
    return n && (is_stmt_kind(n->kind) || is_modified_var_decl(n)
                 || n->kind == NodeKind::StructuredBindingDecl);
}

// An alias is an init-statement too ([stmt.pre], P2360): `if (using I = int; …)`.
inline bool is_alias_decl(const Node* n) {
    return n && (n->kind == NodeKind::UsingAliasDecl || n->kind == NodeKind::TypedefDecl);
}

// Is `before` the end of a part of such a header, so that the condition or the
// third expression starts behind it: `if (int v = 5; int(z) > 1)`? The `;` or
// the init-statement that has taken it.
inline bool ends_header_part(const Node* before) {
    return before && ((before->kind == NodeKind::TokenPunct && before->punct_id == PunctuatorId::Semicolon)
                      || is_header_stmt(before) || is_alias_decl(before));
}

// Declaration-statements are permitted as control-flow bodies, but do
// not extend the set of statements allowed in an init-statement.
inline bool is_declaration_statement(const Node& n) {
    switch (n.kind) {
        case NodeKind::VarDecl: case NodeKind::ClassDecl:
        case NodeKind::EnumDecl: case NodeKind::UsingDecl:
        case NodeKind::UsingAliasDecl: case NodeKind::UsingDirective:
        case NodeKind::TypedefDecl: case NodeKind::FuncDecl:
        case NodeKind::StaticAssertDecl:
            return true;
        case NodeKind::DeclModifierList:
            for (const auto& child : n.children)
                if (child && is_declaration_statement(*child)) return true;
            return false;
        default: return false;
    }
}

inline bool is_substatement(const Node* n) {
    return n && (is_stmt_kind(n->kind) || is_declaration_statement(*n));
}

// True for any builtin-type-shaped keyword. Includes both "primary"
// types (int / char / bool / void / auto / float / double) and the
// "modifier-only" keywords (signed / unsigned / short / long) that
// either compose with a primary or imply `int` when used alone.
inline bool is_type_kw(KeywordId k) {
    switch (k) {
        case KeywordId::Int:
        case KeywordId::Char:
        case KeywordId::Char8T:
        case KeywordId::Char16T:
        case KeywordId::Char32T:
        case KeywordId::WCharT:
        case KeywordId::Bool:
        case KeywordId::Void:
        case KeywordId::Auto:
        case KeywordId::Float:
        case KeywordId::Double:
        case KeywordId::Float16:
        case KeywordId::Float32:
        case KeywordId::Float64:
        case KeywordId::Float128:
        case KeywordId::BFloat16:
        case KeywordId::GnuFloat128:
        case KeywordId::Int128:
        case KeywordId::Short:
        case KeywordId::Long:
        case KeywordId::Signed:
        case KeywordId::Unsigned:
            return true;
        default:
            return false;
    }
}

// Subset of `is_type_kw`: keywords that compose ONTO another type
// rather than being a standalone type. `signed int`, `unsigned long`,
// `long double` etc. → the modifiers attach via `Node::type_modifiers`.
inline bool is_type_modifier_kw(KeywordId k) {
    switch (k) {
        case KeywordId::Signed:
        case KeywordId::Unsigned:
        case KeywordId::Short:
        case KeywordId::Long:
            return true;
        default:
            return false;
    }
}

// "Primary" type keywords — the ones that fix what the BuiltinType
// represents (int / char / void / etc.). Modifier-only keywords use
// `Int` as the implicit primary.
inline bool is_primary_type_kw(KeywordId k) {
    switch (k) {
        case KeywordId::Int:
        case KeywordId::Char:
        case KeywordId::Char8T:
        case KeywordId::Char16T:
        case KeywordId::Char32T:
        case KeywordId::WCharT:
        case KeywordId::Bool:
        case KeywordId::Void:
        case KeywordId::Auto:
        case KeywordId::Float:
        case KeywordId::Double:
        case KeywordId::Float16:
        case KeywordId::Float32:
        case KeywordId::Float64:
        case KeywordId::Float128:
        case KeywordId::BFloat16:
        case KeywordId::GnuFloat128:
        case KeywordId::Int128:
            return true;
        default:
            return false;
    }
}

// Is a `ParenGroup` sitting immediately AFTER `before` allowed to be
// the prefix of a C-style cast? Only when a cast can actually start
// there: at the head of an expression, or after an operator /
// separator punctuator, or a unary-expression-prefix keyword.
// Everything else defers: a preceding folded expression means the
// ParenGroup is that callee's argument list, a closing bracket may be
// a template / named-cast `>`, and a leading statement/type keyword
// (`if` / `while` / `for` / `switch` / `new` / `decltype` / `sizeof` /
// …) owns its parens as a condition / operand — none of which may be
// swallowed as a cast.
//
// A still-UNFOLDED ParenGroup before it is not a folded expression, so
// it is never a callee whose argument list this could be: the one
// shape that puts a bare ParenGroup immediately before `(Name) operand`
// is an enclosing C-style cast — `(int)(T)x`, `(int)(MyAlias)x` — plus
// the statement forms whose parens the owning keyword already claimed
// (`if (c) (T)x;`). Deferring there let paren-expr lift `(T)` into a
// ParenExpr, after which cast-builtin swallowed it as the OUTER cast's
// operand and the real operand was stranded as a separate statement
// (`(int)(T)x` → `CastExpr(int, ParenExpr(T))` + `ExprStmt(x)`,
// reaching the lowerer as a Placeholder). The cast operand in
// [expr.cast] is itself a cast-expression, so the inner cast has to
// fold first. #832 / #669 follow-on.
//
// ONE copy, shared by `cast-builtin`, `cast-named-primary-ambig` and
// `brace-construct-expr` (#1316): all three decide the same question —
// "is the ParenGroup to my left a PENDING C-STYLE CAST?" — and a drift
// between them strands one spelling of the cast operand.
inline bool paren_group_may_start_cast(const Node* before) {
    if (!before) return true;
    if (before->kind == NodeKind::TokenPunct) {
        switch (before->punct_id) {
            case PunctuatorId::RightParen:
            case PunctuatorId::RightBracket:
            case PunctuatorId::RightBrace:
            case PunctuatorId::Greater:
                return false;
            default:
                return true;
        }
    }
    if (before->kind == NodeKind::TokenKw) {
        switch (before->keyword_id) {
            case KeywordId::Return:
            case KeywordId::Throw:
            case KeywordId::Case:
            case KeywordId::Else:
            case KeywordId::Do:
            case KeywordId::Delete:
            case KeywordId::CoReturn:
            case KeywordId::CoYield:
            case KeywordId::CoAwait:
                return true;
            default:
                return false;
        }
    }
    if (before->kind == NodeKind::ParenGroup) return true;
    // A preceding folded node (NameRef, BuiltinType, …) → the
    // ParenGroup is its argument list / not a cast position.
    return false;
}

// Raw-index slot lookup. Returns the child at raw vector index `i`,
// or nullptr if out-of-bounds OR if the slot is a tombstone (the
// child was consumed by a prior firing in the current step).
//
// Safe ONLY for indices that are guaranteed alive at the call site:
//   - the start position `i` passed by the driver to apply()
//   - a raw index just returned by `index_alive_offset`
// For sibling traversal use the 3-arg `peek(p, base, delta)` form
// instead — `peek(p, i + 1)` is a tombstone hazard.
inline const Node* peek(const Node& parent, std::size_t i) {
    return i < parent.children.size() ? parent.children[i].get() : nullptr;
}

// Walks backwards from `i` to find the nearest non-null preceding
// sibling. Skips tombstone slots that the driver inserts after
// firings (a position-stable mutation strategy: erase doesn't shift
// the children vector — it leaves nulls behind, compacted at end of
// step()). For dense (post-compaction) layouts this resolves to a
// single load.
inline const Node* peek_prev_alive(const Node& parent, std::size_t i) {
    while (i > 0) {
        --i;
        const Node* n = parent.children[i].get();
        if (n) return n;
    }
    return nullptr;
}

// `(this S& self)`: the node at `i` begins the type of an explicit object
// parameter ([dcl.fct]/6). `this` is folded into a ThisExpr by then, and no
// operand follows that directly, so a `&`, `&&` or `*` after the node
// declares and does not operate.
inline bool follows_explicit_object_this(const Node& parent, std::size_t i) {
    if (parent.kind != NodeKind::ParenGroup) return false;
    const Node* const before = peek_prev_alive(parent, i);
    return before && (before->kind == NodeKind::ThisExpr
                      || (before->kind == NodeKind::TokenKw && before->keyword_id == KeywordId::This));
}

// Symmetric: nearest non-null sibling AT or AFTER `i`.
inline const Node* peek_next_alive(const Node& parent, std::size_t i) {
    while (i < parent.children.size()) {
        const Node* n = parent.children[i].get();
        if (n) return n;
        ++i;
    }
    return nullptr;
}

// Returns the alive sibling at logical offset `delta` from `i`.
// `delta == 0` returns parent.children[i] (may be null if `i` is a
// tombstone). Positive delta walks forward, skipping tombstones,
// counting only ALIVE positions. Negative delta walks backward in
// the same fashion. Returns nullptr on out-of-bounds.
//
// This is THE SAFE default for sibling lookup. The 2-arg `peek(p, i)`
// form is only safe at a raw index already known to be alive (e.g.
// the start position `i` that the driver passed to apply); for any
// computed offset use this 3-arg form, NOT `peek(p, i + k)`.
//
// NULL CONTRACT (#314): a backward peek from `i > 0` still returns
// nullptr when NO alive sibling remains to the left. The commit paths
// (driver.cpp / skeleton.cpp) currently make that unreachable — a
// firing installs its replacement AT the start index and tombstones
// only slots ABOVE it, so raw slot 0 stays alive — but the guarantee
// belongs to the committer, not to this helper. Callers must
// null-check before `->`, exactly as they must for a forward peek
// that runs off the end.
inline const Node* peek(const Node& parent, std::size_t i, long delta) {
    if (delta == 0) return parent.children[i].get();
    if (delta > 0) {
        std::size_t pos = i;
        long remaining = delta;
        while (remaining > 0) {
            ++pos;
            if (pos >= parent.children.size()) return nullptr;
            if (parent.children.kind_at(pos) < kNodeKindSlots) --remaining;
        }
        return parent.children[pos].get();
    } else {
        if (i == 0) return nullptr;
        std::size_t pos = i;
        long remaining = -delta;
        while (remaining > 0) {
            if (pos == 0) return nullptr;
            --pos;
            if (parent.children.kind_at(pos) < kNodeKindSlots) --remaining;
        }
        return parent.children[pos].get();
    }
}

// Geometry-only backward walk: from `pos`, step back over `alive_steps`
// ALIVE siblings (skipping any tombstones in between) and return the
// resulting raw index. Stops at 0 if `alive_steps` exhausts the front.
// Doesn't dereference children — useful when the caller only needs the
// index (e.g. dirty-window floor computation in the driver).
inline std::size_t walk_back_alive(const Node& parent,
                                   std::size_t pos,
                                   std::size_t alive_steps) {
    while (alive_steps > 0 && pos > 0) {
        --pos;
        if (parent.children.kind_at(pos) < kNodeKindSlots) --alive_steps;
    }
    return pos;
}

// Index variant of the 3-arg `peek`: returns the raw vector index of
// the alive sibling at offset `delta` from `i`. Returns SIZE_MAX on
// out-of-bounds.
inline std::size_t index_alive_offset(const Node& parent, std::size_t i, long delta) {
    if (delta == 0)
        return parent.children.kind_at(i) < kNodeKindSlots ? i : static_cast<std::size_t>(-1);
    if (delta > 0) {
        std::size_t pos = i;
        long remaining = delta;
        while (remaining > 0) {
            ++pos;
            if (pos >= parent.children.size()) return static_cast<std::size_t>(-1);
            if (parent.children.kind_at(pos) < kNodeKindSlots) --remaining;
        }
        return pos;
    } else {
        if (i == 0) return static_cast<std::size_t>(-1);
        std::size_t pos = i;
        long remaining = -delta;
        while (remaining > 0) {
            if (pos == 0) return static_cast<std::size_t>(-1);
            --pos;
            if (parent.children.kind_at(pos) < kNodeKindSlots) --remaining;
        }
        return pos;
    }
}

// #3352 — does the declaration whose type is at raw index `i` stand
// under a template head (`template <> [inline constexpr …] int vt<char>`)?
// There a type followed by a template-id is the declarator of a variable
// template's specialisation and can be nothing else.
inline bool under_folded_template_head(const Node& parent, std::size_t i) {
    for (int off = -1; ; --off) {
        const std::size_t at = index_alive_offset(parent, i, off);
        if (at == static_cast<std::size_t>(-1)) return false;
        const Node& prev = *parent.children[at];
        if (prev.kind == NodeKind::TemplateParamList) return true;
        if (prev.kind != NodeKind::TokenKw) return false;
    }
}

// ---------------------------------------------------------------------
// ALIVE count -> RAW span (#1191, #1209).
//
// `RuleResult::consumed` is a RAW sibling span: `commit_rule_result`
// (rule.h) tombstones `[i + 1, i + consumed)` BY VECTOR INDEX. But
// `peek(p, i, k)` and `index_alive_offset(p, i, k)` count ALIVE
// siblings, stepping over the tombstones an earlier firing in this same
// block left behind. The two numbers are equal only when the window is
// tombstone-free, and a rule must never assume that: rules run to a
// fixpoint inside one block and compaction happens once at the end, so a
// nested fold (`W < T >` -> TemplateId, `[: r :]` -> SpliceExpr, ...)
// leaves its tombstones sitting INSIDE the window a later rule matches.
//
// A rule that `peek()`s its way across `alive_count` siblings and then
// returns that LITERAL count consumes the wrong slots: the erase stops
// short, a live neighbour beyond the window is left untouched while one
// of the rule's OWN inputs stays alive with its children moved out of
// it. That half-moved node is what `paren-expr` spun on forever in
// #1191.
//
// So: every rule that matched over ALIVE siblings must convert before
// returning. `raw_span(p, i, alive_count)` is the ONE implementation of
// that conversion — the raw distance from `i` through the last of the
// `alive_count` alive siblings starting AT `i`, inclusive.
//
// Returns 0 when the window runs off the end of the child list; a
// `consumed` of 0 is not a valid fold, so a caller that cannot prove the
// window exists must treat 0 as "no match" and `return {};`.
inline std::size_t raw_span(const Node& parent, std::size_t i,
                            std::size_t alive_count) {
    if (alive_count == 0) return 0;
    const std::size_t last =
        index_alive_offset(parent, i, static_cast<long>(alive_count) - 1);
    if (last == static_cast<std::size_t>(-1) || last < i) return 0;
    return last + 1 - i;
}

inline bool is_kw(const Node* n, KeywordId id) {
    return n && n->kind == NodeKind::TokenKw && n->keyword_id == id;
}

// ---------------------------------------------------------------------
// Control-flow CONDITION look-behind (#1015, hoisted for #1017).
//
// Three rules — cast-unary-ambig, unary-prefix and expr-stmt — all need
// the same question answered about a paren node they are about to claim:
// "is this the CONDITION of a control-flow head?". If it is, it is not
// an operand of anything, and claiming it strands the keyword (the
// stranded `TokenKw` then lowers to a Placeholder and traps at run
// time — #1015). Each rule used to hand-roll the walk, and the three
// keyword sets had already drifted apart (unary-prefix's omitted `for`,
// #1017). ONE table, ONE walk, three call sites — do not add a fourth
// copy.
//
// `is_condition_keyword` is the table: exactly the keywords whose
// parens introduce a condition. `return (a) * b` and `case (a) * b:`
// ARE multiplies, so `return` / `case` must stay out of it.
inline bool is_condition_keyword(const Node* n) {
    if (!n || n->kind != NodeKind::TokenKw) return false;
    switch (n->keyword_id) {
        case KeywordId::If:
        case KeywordId::For:
        case KeywordId::Switch:
        case KeywordId::While:
            return true;
        default:
            return false;
    }
}

// Walk left from slot `i + start` over what may legitimately sit
// between a control-flow keyword and its condition parens — an
// `AttributeList`, `constexpr` (`if constexpr (p) …`) or `consteval` —
// and return the keyword node if the walk lands on one, else nullptr.
//
// `start` is the offset of the FIRST slot to inspect, relative to `i`:
// -1 when `i` itself is the paren node (cast-unary-ambig, expr-stmt),
// -2 when the paren sits at `i - 1` (unary-prefix, whose `i` is the
// `*` / `&` operator). A fixed peek instead of this walk is exactly
// what #1015's `if constexpr` half got wrong.
//
// `landed`, when non-null, receives the offset (relative to `i`) the
// walk stopped at — i.e. the slot the returned keyword occupies. Only
// `empty-stmt`'s `body_position` needs it, to look ONE slot further
// left for the `do` of a `do while (c) ;` (#663); everything else
// wants the keyword alone. It is written on every path, including the
// refusing one, so a caller may use it to inspect what the walk
// actually found.
inline const Node* condition_keyword_before(const Node& parent,
                                            std::size_t i,
                                            long start,
                                            long* landed = nullptr) {
    long back = start;
    const Node* h = peek(parent, i, back);
    while (h && (h->kind == NodeKind::AttributeList
                 || is_kw(h, KeywordId::Constexpr)
                 || is_kw(h, KeywordId::Consteval))) {
        h = peek(parent, i, --back);
    }
    if (landed) *landed = back;
    return is_condition_keyword(h) ? h : nullptr;
}

// Does the live sibling at offset `off` from `i` END a control-flow
// HEAD — so that whatever starts at `off + 1` opens its braceless
// BODY? (#1075)
//
// Two legs, mirroring `empty-stmt`'s `body_position` (misc_stmts.cpp):
//   * `else` / `do`, where the keyword is the whole head; and
//   * the head's parens — a folded `ParenExpr` condition, or a
//     for-header still spelled `ParenGroup` — with a control keyword
//     behind it, found by the SHARED table and walk
//     (`condition_keyword_before`, #1017/#1052 D6). No second copy of
//     either.
//
// Several rules carry an anti-greedy guard of the form "if my left
// sibling is not a finished statement, defer: it is a callee, or a
// declaration tail, that some other rule still has to claim"
// (member-access's call-arg tail, comma-stmt's statement boundary). A
// control-flow head is exactly the left context where that premise is
// false: nothing further left will ever claim us, so the guard defers
// forever and the keyword strands as a bare `TokenKw` that lowers to a
// Placeholder and traps at run time.
//
// One-sided by construction, and the exact complement of the refusal
// `func-call` makes for the same shape (#1055): it answers true only
// for those two shapes and never for an ordinary operand.
inline bool opens_braceless_body(const Node& parent,
                                 std::size_t i,
                                 long off) {
    const Node* n = peek(parent, i, off);
    if (!n) return false;
    if (is_kw(n, KeywordId::Else) || is_kw(n, KeywordId::Do)) return true;
    if (n->kind != NodeKind::ParenExpr
        && n->kind != NodeKind::ParenGroup) return false;
    return condition_keyword_before(parent, i, off - 1) != nullptr;
}

// The offset of the first live sibling at `off` or to the left of it that is
// no attribute-specifier: `[[likely]]` belongs to the statement behind it.
inline long before_attributes(const Node& parent, std::size_t i, long off) {
    for (const Node* n = peek(parent, i, off);
         n && n->kind == NodeKind::AttributeList; n = peek(parent, i, off)) --off;
    return off;
}

// Does the live sibling at offset `off` from `i` END the head of an
// identifier label — `L :` — so that whatever starts at `off + 1` is
// the label's statement? (#2751)
//
// `[stmt.label]`: `identifier : statement`, the statement any
// statement at all, so the same anti-greedy guards as above meet a
// left context that is no finished statement and that nothing further
// left will ever claim: `L: x = 1, x += 41;` deferred `comma-stmt`
// forever, `expr-stmt` took the last operand alone, and `label-stmt`
// never saw a statement after the colon. The label itself must sit at
// a statement boundary — nothing to its left, a finished statement, a
// control-flow head (`if (c) L: …`) or another label (`A: B: …`) —
// which is what tells it from a `?:` whose middle operand is a name
// (`c ? a : b, d;`). Labels live only in a Block, as `label-stmt`
// takes them; a ParenGroup's `:` (a range-for) never qualifies.
inline bool closes_label_head(const Node& parent,
                              std::size_t i,
                              long off) {
    if (parent.kind != NodeKind::Block) return false;
    for (;;) {
        const Node* colon = peek(parent, i, off);
        if (!colon || colon->kind != NodeKind::TokenPunct
            || colon->punct_id != PunctuatorId::Colon) {
            return false;
        }
        const Node* name = peek(parent, i, off - 1);
        if (!name || name->kind != NodeKind::NameRef) return false;
        off = before_attributes(parent, i, off - 2);
        const Node* before = peek(parent, i, off);
        if (!before || is_stmt_kind(before->kind)
            || opens_braceless_body(parent, i, off)) {
            return true;
        }
        // `A: B: …` — the label before must hold as well
    }
}

// #732 — a keyword whose operand is an EXPRESSION, so a `Name * Name` /
// `Name & Name` right after it is a multiplication / bitwise AND, never
// a declarator: `return`, `co_return`, `co_yield` ([expr.yield]),
// `throw`, `case`, `co_await` and `sizeof` without parentheses. The declarator rules
// consult this one list.
inline bool keyword_takes_expression_operand(const Node* n) {
    return is_kw(n, KeywordId::Return) || is_kw(n, KeywordId::CoReturn)
        || is_kw(n, KeywordId::CoYield) || is_kw(n, KeywordId::Throw)
        || is_kw(n, KeywordId::Case) || is_kw(n, KeywordId::Sizeof) || is_kw(n, KeywordId::CoAwait);
}

// Does the live sibling at offset `off` from `i` open the operand of a
// keyword that takes a FULL expression — i.e. one whose grammar
// operand is `expression`, so a top-level comma belongs to it? (#1085)
//
// Exactly two keywords qualify, and the [stmt.return] / [stmt.coroutine]
// grammar is why: `return expr-or-braced-init-list ;` and
// `co_return expr-or-braced-init-list ;` take an `expression`, so
// `return p, q;` returns `q`. Every OTHER operand-taking keyword takes
// something narrower — `throw` and `co_yield` are themselves
// assignment-expressions, `delete` takes a cast-expression, `co_await`
// a unary-expression — so `throw a, b;` is `(throw a), b;` and folding
// the comma into their operand would change the meaning. This helper
// must therefore stay a two-entry table, NOT the six-keyword
// "operand position" table the two cast rules carry.
//
// Like `opens_braceless_body` this exists for the anti-greedy guards
// of the form "my left sibling must be a finished statement": a
// `return` keyword is not a statement, nothing further left will ever
// claim the comma list, so the guard defers forever and the keyword
// strands as a bare `TokenKw` (Placeholder, trap at run time).
inline bool opens_full_expression(const Node& parent,
                                  std::size_t i,
                                  long off) {
    const Node* n = peek(parent, i, off);
    if (!n) return false;
    return is_kw(n, KeywordId::Return) || is_kw(n, KeywordId::CoReturn);
}

// Step past an optional trailing exception specification on a
// function-shape declarator (after `(params)`, after any `const`).
// Accepts: `noexcept`, `noexcept(expr)` (as bare keyword + paren, or
// as a pre-folded `NoexceptExpr` node), and the legacy C++03
// dynamic spec `throw()` / `throw(T1, T2, …)`. Returns the index
// after the spec, or `idx` unchanged if none present. Returns
// `static_cast<std::size_t>(-1)` on a malformed shape that runs off
// the end of `parent.children`.
//
// As a side-effect, sets `parent.is_noexcept = true` when the spec
// statically implies "this function does not throw":
//   * bare `noexcept` keyword (implicit `noexcept(true)`),
//   * `noexcept(true)` with a literal `true` operand,
//   * legacy empty `throw()` (means "throws nothing").
// `noexcept(<non-trivial expr>)` is left unmarked — we'd need to
// const-evaluate the expression and v1 takes the conservative
// "might throw" stance to keep terminate-on-escape off in those
// cases. Pre-folded `NoexceptExpr` operator forms reach here through
// the operator-folding pass with a `BoolLit true` shape, which we
// also recognise.
// C++26 / P2900 — `pre(cond)` / `post(cond)` / `post(name: cond)`
// contract specifiers sit in the function-declarator trailer between
// the virt-specifier-seq (`override` / `final`) and the trailing
// return type.
//
// Two-phase API to keep try_match nullopt-safe:
//   (1) `scan_contract_clauses` — pure peek. Walks forward over any
//       clause-shaped sibling sequence and returns the post-trailer
//       index. Does NOT mutate `parent`. Safe to call inside a rule
//       that may abort later.
//   (2) `take_contract_clauses` — given the index range [start..end),
//       moves matching clauses' Expr children into fresh
//       ContractClause nodes pushed onto `out`, and tombstones the
//       consumed slots. Only call once the surrounding rule is
//       committed to its match.
//
// Three shapes recognised:
//   (a) `CallExpr(NameRef "pre"|"post", ArgList(Expr))` — the most
//       common case, after func-call folded `name(cond)` first.
//   (b) `NameRef "pre"|"post"` then `ParenExpr(Expr)` — pre-fold.
//   (c) `NameRef "post"` then `ParenGroup [NameRef, ':', Expr]` —
//       the `post(name: cond)` result-name form.
inline bool is_punct(const Node* n, PunctuatorId id);
namespace detail {
inline bool contract_is_name(const Node* n) {
    return n
        && n->kind == NodeKind::NameRef
        && (n->text == "pre" || n->text == "post");
}
// Tries one clause starting at `parent.children[idx]`. On success
// sets `*end_inclusive` to the last consumed raw index and returns
// true. No mutation.
inline bool contract_match_at(const Node& parent, std::size_t idx,
                               std::size_t* end_inclusive) {
    if (idx >= parent.children.size()) return false;
    const Node* head = parent.children[idx].get();
    if (!head) return false;
    if (head->kind == NodeKind::CallExpr
        && head->children.size() == 2
        && contract_is_name(head->children[0].get())
        && head->children[1]
        && head->children[1]->kind == NodeKind::ArgList) {
        const Node& args = *head->children[1];
        if (args.children.size() == 1
            && args.children[0]
            && is_expr_kind(args.children[0]->kind)) {
            *end_inclusive = idx;
            return true;
        }
        return false;
    }
    if (!contract_is_name(head)) return false;
    const std::size_t arg_idx = index_alive_offset(parent, idx, 1);
    if (arg_idx == static_cast<std::size_t>(-1)) return false;
    const Node* arg = parent.children[arg_idx].get();
    if (!arg) return false;
    if (arg->kind == NodeKind::ParenExpr
        && arg->children.size() == 1
        && arg->children[0]
        && is_expr_kind(arg->children[0]->kind)) {
        *end_inclusive = arg_idx;
        return true;
    }
    if (arg->kind == NodeKind::ParenGroup) {
        if (arg->children.size() == 1
            && arg->children[0]
            && is_expr_kind(arg->children[0]->kind)) {
            *end_inclusive = arg_idx;
            return true;
        }
        if (head->text == "post"
            && arg->children.size() == 3
            && arg->children[0]
            && arg->children[0]->kind == NodeKind::NameRef
            && is_punct(arg->children[1].get(), PunctuatorId::Colon)
            && arg->children[2]
            && is_expr_kind(arg->children[2]->kind)) {
            *end_inclusive = arg_idx;
            return true;
        }
    }
    return false;
}
}  // namespace detail

inline std::size_t scan_contract_clauses(const Node& parent,
                                          std::size_t idx) {
    while (true) {
        std::size_t end_idx = 0;
        if (!detail::contract_match_at(parent, idx, &end_idx)) break;
        const std::size_t next = index_alive_offset(parent, end_idx, 1);
        if (next == static_cast<std::size_t>(-1)) return next;
        idx = next;
    }
    return idx;
}

inline void take_contract_clauses(Node& parent, std::size_t idx,
                                   std::size_t end_idx,
                                   std::vector<NodePtr>* out) {
    while (idx < end_idx) {
        std::size_t last = 0;
        if (!detail::contract_match_at(parent, idx, &last)) break;
        Node* head = parent.children[idx].get();
        auto clause = std::make_unique<Node>();
        clause->kind = NodeKind::ContractClause;
        clause->start_loc = head->start_loc;
        if (head->kind == NodeKind::CallExpr) {
            // (a)
            Node& callee = *head->children[0];
            Node& args = *head->children[1];
            clause->end_loc = head->end_loc;
            clause->text = callee.text;
            clause->children.push_back(std::move(args.children[0]));
        } else {
            // (b) or (c)
            const std::size_t arg_idx = index_alive_offset(parent, idx, 1);
            Node* arg = parent.children[arg_idx].get();
            clause->end_loc = arg->end_loc;
            clause->text = head->text;
            if (arg->kind == NodeKind::ParenExpr
                || (arg->kind == NodeKind::ParenGroup
                     && arg->children.size() == 1)) {
                clause->children.push_back(std::move(arg->children[0]));
            } else {
                // (c) result-name form
                clause->children.push_back(std::move(arg->children[0]));
                clause->children.push_back(std::move(arg->children[2]));
            }
        }
        if (out) out->push_back(std::move(clause));
        for (std::size_t k = idx; k <= last; ++k) {
            parent.children[k].reset();
        }
        const std::size_t next = index_alive_offset(parent, last, 1);
        if (next == static_cast<std::size_t>(-1)) break;
        idx = next;
    }
}

// #569 — trailing requires-clause scan/take pair (same split as the
// contract-clause helpers above). The clause grammar is `requires
// constraint-logical-or-expression` ([dcl.decl]/4). A single already-
// reduced expression is the common folded shape, but a conjunction /
// disjunction (`requires A<T> && B<T> { body }`) reaches the
// declarator UNfolded: `binary-op` deliberately defers when the right
// operand is a type-shape node immediately followed by a Block (its
// brace-init guard), and a concept-id before the function body is
// exactly that silhouette. So the declarator rules fold the chain
// themselves:
//   (1) `scan_requires_clause` — pure peek. `idx` must sit on the
//       `requires` keyword; returns the PHYSICAL index of the LAST
//       chain term of `expr ((&& | ||) expr)*`, or npos when the
//       shape isn't a clause (first term unreduced).
//   (2) `take_requires_clause` — builds `RequiresClause(tree)` from
//       the scanned range, folding left-associatively with `&&`
//       binding tighter than `||` ([expr.log.and]/[expr.log.or]),
//       moving the terms out of `parent`. Caller consumes the range.
inline std::size_t scan_requires_clause(const Node& parent,
                                         std::size_t req_kw_idx) {
    const std::size_t first = index_alive_offset(parent, req_kw_idx, 1);
    if (first == static_cast<std::size_t>(-1)) {
        return static_cast<std::size_t>(-1);
    }
    const Node* term = parent.children[first].get();
    if (!term || !is_expr_kind(term->kind)) {
        return static_cast<std::size_t>(-1);
    }
    std::size_t last = first;
    while (true) {
        const std::size_t op_idx = index_alive_offset(parent, last, 1);
        if (op_idx == static_cast<std::size_t>(-1)) break;
        const Node* op = parent.children[op_idx].get();
        if (!is_punct(op, PunctuatorId::LogicalAnd)
            && !is_punct(op, PunctuatorId::LogicalOr)) {
            break;
        }
        const std::size_t next_idx = index_alive_offset(parent, op_idx, 1);
        if (next_idx == static_cast<std::size_t>(-1)) break;
        const Node* next = parent.children[next_idx].get();
        if (!next || !is_expr_kind(next->kind)) break;
        last = next_idx;
    }
    return last;
}

inline NodePtr take_requires_clause(Node& parent,
                                     std::size_t req_kw_idx,
                                     std::size_t last_term_idx) {
    const Node& kw_n = *parent.children[req_kw_idx];
    const Node& last_n = *parent.children[last_term_idx];
    auto rc = std::make_unique<Node>();
    rc->kind = NodeKind::RequiresClause;
    rc->start_loc = kw_n.start_loc;
    rc->end_loc = last_n.end_loc;

    // Re-walk the scanned chain, collecting terms and operators.
    std::vector<NodePtr> terms;
    std::vector<PunctuatorId> ops;
    std::size_t cur = index_alive_offset(parent, req_kw_idx, 1);
    terms.push_back(std::move(parent.children[cur]));
    while (cur != last_term_idx) {
        const std::size_t op_idx = index_alive_offset(parent, cur, 1);
        ops.push_back(parent.children[op_idx]->punct_id);
        parent.children[op_idx].reset();
        cur = index_alive_offset(parent, op_idx, 1);
        terms.push_back(std::move(parent.children[cur]));
    }

    const auto join = [](NodePtr l, NodePtr r, PunctuatorId op) {
        auto b = std::make_unique<Node>();
        b->kind = NodeKind::BinaryOp;
        b->punct_id = op;
        b->start_loc = l->start_loc;
        b->end_loc = r->end_loc;
        b->children.push_back(std::move(l));
        b->children.push_back(std::move(r));
        return b;
    };
    // Two tiers: fold `&&` runs first, `||` joins the runs.
    std::vector<NodePtr> or_terms;
    NodePtr cur_and = std::move(terms[0]);
    for (std::size_t k = 0; k < ops.size(); ++k) {
        if (ops[k] == PunctuatorId::LogicalAnd) {
            cur_and = join(std::move(cur_and), std::move(terms[k + 1]),
                           PunctuatorId::LogicalAnd);
        } else {
            or_terms.push_back(std::move(cur_and));
            cur_and = std::move(terms[k + 1]);
        }
    }
    or_terms.push_back(std::move(cur_and));
    NodePtr tree = std::move(or_terms[0]);
    for (std::size_t k = 1; k < or_terms.size(); ++k) {
        tree = join(std::move(tree), std::move(or_terms[k]),
                    PunctuatorId::LogicalOr);
    }
    rc->children.push_back(std::move(tree));
    return rc;
}

// #2010 — the BACKWARD twin of `scan_requires_clause`: is the live
// sibling at `term_idx` the LAST term of a `requires term ((&& | ||)
// term)*` chain? A requires-clause sits between a template head and
// the declaration it constrains (`template<class U> requires C<U>
// S(U)`), and its last term is very often a concept-id — a TemplateId,
// which is also TYPE-kind. Read naively, that term looks like a
// return type (func-decl / func-def would fold `C<U> S(U u);` as a
// function NAMED `S` returning `C<U>`) or like an ongoing
// decl-specifier (`at_member_decl_start` refused the ctor name `S`
// after it). Neither is possible: a constraint-logical-or-expression
// is built of primary expressions only ([temp.pre]/9), so nothing
// after its last term belongs to it. Pure peek; walks alive siblings.
// Returns the PHYSICAL index of that chain's `requires` keyword, or npos.
inline std::size_t requires_clause_start(const Node& parent,
                                          std::size_t term_idx) {
    constexpr std::size_t npos = static_cast<std::size_t>(-1);
    if (term_idx == npos) return npos;
    std::size_t cur = term_idx;
    while (true) {
        const Node* t = parent.children[cur].get();
        if (!t || !is_expr_kind(t->kind)) return npos;
        const std::size_t before = index_alive_offset(parent, cur, -1);
        if (before == npos) return npos;
        const Node* b = parent.children[before].get();
        if (is_kw(b, KeywordId::Requires)) return before;
        if (!is_punct(b, PunctuatorId::LogicalAnd)
            && !is_punct(b, PunctuatorId::LogicalOr)) {
            return npos;
        }
        cur = index_alive_offset(parent, before, -1);
        if (cur == npos) return npos;
    }
}

inline bool ends_requires_clause(const Node& parent, std::size_t term_idx) {
    return requires_clause_start(parent, term_idx)
        != static_cast<std::size_t>(-1);
}

// The type-suffix composers (pointer-type / reference-type) refuse to
// fold `T *` / `T &` when an EXPRESSION sits just left of `T` — then the
// `*` / `&` is a binary operator. The last term of a requires-clause is
// expression-kind but ends the clause: `template<class U> requires C<U>
// S& set(U)` declares `set` returning `S&` (#2010 review — without this
// the `&` stayed raw and ctor-def took `set(U u) {…}` as a CONSTRUCTOR).
inline bool left_is_expr_operand(const Node& parent, std::size_t i,
                                 const Node* prev) {
    // A linkage language string is a declaration specifier, not the
    // left operand of the pointer/reference in `extern "C++" T* f()`.
    if (prev && prev->kind == NodeKind::StringLit
        && is_decl_scope_kind(parent.kind)
        && is_kw(peek(parent, i, -2), KeywordId::Extern)) return false;
    return prev && is_expr_kind(prev->kind)
        && !ends_requires_clause(parent, index_alive_offset(parent, i, -1));
}

// #2010 — is the declaration starting at `i` the declaration of a
// template head still in raw sibling form — `TemplateParamList
// [requires-clause] [decl-specifier keywords] <decl at i>`? Walks left
// over the leading requires-clause and the `explicit` / `constexpr` /
// … keywords (decl-modifier wraps them only AFTER the declarator
// rules fire), plus `explicit(bool)`'s parenthesised operand.
// ctor-decl / ctor-def gate their trailing requires-clause on it:
// the clause is parked as the ctor's LAST child only for
// `template-decl` to hoist into the TemplateDecl's own RequiresClause
// slot, because every CtorDef consumer reads the body as
// `children.back()`. A NON-template ctor has no head to hoist into.
// The `>` of a head that waits for an operator in it, `template <class U,
// bool B = !v<U>>`, stands for it: `deduction-guide` made a guide without
// parameters of what follows (#3554).
inline bool closes_list(const Node* n);
inline bool under_template_head(const Node& parent, std::size_t i) {
    constexpr std::size_t npos = static_cast<std::size_t>(-1);
    std::size_t cur = index_alive_offset(parent, i, -1);
    while (cur != npos) {
        const Node* n = parent.children[cur].get();
        if (!n) return false;
        if (n->kind == NodeKind::TemplateParamList || closes_list(n)) return true;
        if (n->kind == NodeKind::TokenKw) {
            switch (n->keyword_id) {
                case KeywordId::Explicit:
                case KeywordId::Constexpr:
                case KeywordId::Consteval:
                case KeywordId::Inline:
                case KeywordId::Static:
                case KeywordId::Friend:
                case KeywordId::Virtual:
                    break;
                default:
                    return false;
            }
        } else if ((n->kind == NodeKind::ParenGroup
                    || n->kind == NodeKind::ParenExpr)
                   && cur > 0
                   && is_kw(peek_prev_alive(parent, cur), KeywordId::Explicit)) {
            // `explicit(cond)` — the keyword is the next step left.
        } else {
            const std::size_t kw = requires_clause_start(parent, cur);
            if (kw == npos) return false;
            cur = kw;
        }
        cur = index_alive_offset(parent, cur, -1);
    }
    return false;
}

// `explicit` or `explicit(c)` stands before `i`.
inline bool follows_explicit(const Node& parent, std::size_t i) {
    const Node* const before = peek(parent, i, -1);
    const bool condition = before && (before->kind == NodeKind::ParenExpr || before->kind == NodeKind::ParenGroup);
    return is_kw(condition ? peek(parent, i, -2) : before, KeywordId::Explicit);
}

// [dcl.fct]/7 — the cv-qualifier-seq that may follow a non-static
// member function's parameter list: `const` and/or `volatile`, in
// either order, at most one of each. Returns the index of the first
// live sibling past the sequence, or -1 when the scan walks off the
// end of the child list (which an EMPTY sequence never does — `idx`
// comes back untouched, so a caller that already validated `idx` need
// not re-check for a shape with no cv-qualifier at all).
//
// `volatile` is ABSORBED AND DROPPED as a SEMANTIC — the same
// treatment `absorb_member_fn_suffix` (#795)
// already gives it on the pointer-to-member side. Nothing downstream
// models volatile, and a volatile member function otherwise behaves
// exactly like the unqualified one. `out_is_volatile` still reports
// it, for the one thing that DOES need to tell them apart: a class
// declaring the `f()` / `f() volatile` pair would otherwise have two
// indistinguishable overloads (see `Node::is_volatile_method`).
//
// #852: before this helper each member-declarator rule (func-def,
// func-decl, conversion-op-decl) hand-rolled a single `const` test,
// so `int get() volatile { … }` never folded into a FuncDef. The
// whole member survived as loose ClassBody siblings, the method was
// never collected, and the call trapped on an IR
// `Placeholder "method not found"` two phases later — an accepts-
// then-traps hole, since unfolded tokens raise no diagnostic.
inline std::size_t absorb_cv_qualifier_seq(const Node& parent,
                                            std::size_t idx,
                                            bool* out_is_const = nullptr,
                                            bool* out_is_volatile = nullptr) {
    bool seen_const = false;
    bool seen_volatile = false;
    while (idx != static_cast<std::size_t>(-1)
           && idx < parent.children.size()) {
        const Node* tok = parent.children[idx].get();
        if (!seen_const && is_kw(tok, KeywordId::Const)) {
            seen_const = true;
        } else if (!seen_volatile && is_kw(tok, KeywordId::Volatile)) {
            seen_volatile = true;
        } else {
            break;
        }
        idx = index_alive_offset(parent, idx, 1);
    }
    // Recorded BEFORE any -1 return: a suffix that ENDS the child
    // list still has a verdict to report (#835's parameter-position
    // case, see `absorb_member_fn_suffix`).
    if (seen_const && out_is_const) *out_is_const = true;
    if (seen_volatile && out_is_volatile) *out_is_volatile = true;
    return idx;
}

// `= default ;` — the tail an OUT-OF-LINE explicitly-defaulted special
// member wears where an inline definition wears a Block (#1053):
// `A::A() = default;`, `A::A(const A&) = default;`, `A::~A() = default;`.
// Returns the index of the `;`, or -1 when `idx` does not start that
// tail. `= delete` is deliberately NOT accepted here:
// [dcl.fct.def.delete]/1 requires a deleted definition to be the FIRST
// declaration, so an out-of-line one is ill-formed and must keep
// falling through to whatever claims it today.
inline std::size_t match_defaulted_tail(const Node& parent,
                                        std::size_t idx) {
    constexpr auto kNone = static_cast<std::size_t>(-1);
    if (idx == kNone || idx >= parent.children.size()) return kNone;
    if (!is_punct(parent.children[idx].get(), PunctuatorId::Assign)) {
        return kNone;
    }
    const std::size_t kw = index_alive_offset(parent, idx, 1);
    if (kw == kNone) return kNone;
    if (!is_kw(parent.children[kw].get(), KeywordId::Default)) return kNone;
    const std::size_t semi = index_alive_offset(parent, kw, 1);
    if (semi == kNone) return kNone;
    if (!is_punct(parent.children[semi].get(), PunctuatorId::Semicolon)) {
        return kNone;
    }
    return semi;
}

// The exception specification after a function declarator's
// parameter list ([except.spec]/1):
//   * `noexcept` (no parentheses) is `noexcept(true)`: it sets
//     `*out_is_noexcept`;
//   * legacy `throw()` keeps its meaning — non-throwing, same flag;
//   * `noexcept(constant-expression)` sets NO flag. The condition is
//     handed back in `*out_condition` as `NoexceptSpec(<expression>)`,
//     exactly as written — a literal `noexcept(false)` included, so it
//     stays distinguishable from a declarator with no specification.
//     Its value is the semantic phases' business (`fold_noexcept_operator`
//     folds a constant condition, `stamp_exception_specs` a named one,
//     instantiation a dependent one); no token here is pre-judged.
// At skeleton time the parentheses may still hold raw, unfolded
// siblings (`N > 0`); the condition then keeps the whole group,
// `NoexceptSpec(ParenGroup(...))`, the main fixpoint folds its contents,
// and `noexcept-spec-condition` (noexcept_typeid_expr.cpp) lifts the
// finished expression out of the group.
// A caller that passes no `out_condition` drops the condition; every
// function-like declarator passes one.
inline std::size_t absorb_exception_spec(const Node& parent,
                                          std::size_t idx,
                                          bool* out_is_noexcept = nullptr,
                                          NodePtr* out_condition = nullptr) {
    const auto advance = [&](std::size_t cur) {
        return index_alive_offset(parent, cur, 1);
    };
    const auto mark_noexcept = [&] {
        if (out_is_noexcept) *out_is_noexcept = true;
    };
    const auto keep_condition = [&](const Node& group) {
        if (!out_condition) return;
        const Node* only = nullptr;
        std::size_t live = 0;
        for (const auto& c : group.children) {
            if (!c) continue;
            ++live;
            only = c.get();
        }
        auto spec = std::make_unique<Node>();
        spec->kind = NodeKind::NoexceptSpec;
        spec->start_loc = group.start_loc;
        spec->end_loc = group.end_loc;
        if (live == 1 && is_expr_kind(only->kind)) {
            // `NoexceptExpr(e)`, `ParenExpr(e)` or a group whose
            // contents already folded to one expression.
            spec->children.push_back(deep_copy(*only));
        } else {
            spec->children.push_back(deep_copy(group));
        }
        *out_condition = std::move(spec);
    };

    if (idx >= parent.children.size()) return idx;
    const Node* tok = parent.children[idx].get();
    if (!tok) return idx;
    if (tok->kind == NodeKind::NoexceptExpr) {
        // `noexcept ( e )` that the noexcept-operator rule folded
        // before this declarator rule fired: its operand IS the
        // condition.
        keep_condition(*tok);
        return advance(idx);
    }
    if (is_kw(tok, KeywordId::Noexcept)) {
        std::size_t next = advance(idx);
        if (next == static_cast<std::size_t>(-1)) return next;
        const Node* maybe_paren = parent.children[next].get();
        if (maybe_paren
            && (maybe_paren->kind == NodeKind::ParenGroup
                 || maybe_paren->kind == NodeKind::ParenExpr)) {
            keep_condition(*maybe_paren);
            return advance(next);
        }
        // Bare `noexcept` keyword: implicit `noexcept(true)`.
        mark_noexcept();
        return next;
    }
    if (is_kw(tok, KeywordId::Throw)) {
        std::size_t next = advance(idx);
        if (next == static_cast<std::size_t>(-1)) return next;
        const Node* maybe_paren = parent.children[next].get();
        if (!maybe_paren
            || (maybe_paren->kind != NodeKind::ParenGroup
                 && maybe_paren->kind != NodeKind::ParenExpr)) {
            // `throw expr;` inside a function body — not a spec; bail
            // out by returning the original idx so the rule sees the
            // throw token in place.
            return idx;
        }
        // Legacy `throw()` is non-throwing; `throw(T...)` lists
        // permitted types but doesn't imply nothrow.
        bool empty = true;
        for (const auto& c : maybe_paren->children) {
            if (c) { empty = false; break; }
        }
        if (empty) mark_noexcept();
        return advance(next);
    }
    return idx;
}

// A function TYPE keeps its written `noexcept(condition)` as its LAST
// child, after the return type and the ParamList, until semantics
// folds it into `is_noexcept` (`fold_noexcept_operator`,
// `stamp_exception_specs`). No-op for a null condition.
inline void attach_exception_condition(Node& fn_type, NodePtr condition) {
    if (condition) fn_type.children.push_back(std::move(condition));
}

// The declarator suffix a POINTER-TO-MEMBER-FUNCTION type may carry
// after its parameter list — `cv-qualifier-seq_opt ref-qualifier_opt
// noexcept-specifier_opt` ([dcl.fct]/1, [dcl.mptr]). Plain function
// pointers can only carry the exception spec (`int (*)() const` is
// ill-formed), which is why this leg is not in `absorb_exception_spec`
// itself; a function type by itself (`F<int(char) const>`) carries it too.
//
// #795: without the cv leg, `int (S::*g)() const = &S::get;` never
// reached its `=` / `;` terminator, member-func-pointer-decl declined,
// and the ENTIRE declaration survived as unfolded tokens — the name
// `g` was then undeclared at every use. The non-const spelling worked,
// which is what made the gap look like a semantic bug.
//
// Returns the index of the first sibling past the suffix, or -1 when
// the scan walks off the end of the child list.
//
// #835: "walks off the end" is not an error in PARAMETER position — a
// parameter's suffix legitimately ENDS the enclosing parameter
// ParenGroup (`f(int (S::*g)() const)` has the `const` as its last
// live child), and there is no sibling past it to name. `out_hit_end`
// distinguishes that from "no suffix here": it is set only on a -1
// return, and a -1 return can ONLY happen after at least one suffix
// token was consumed, so every live child from `idx` on belongs to the
// suffix and the caller can claim through the last one. Both cv and
// noexcept verdicts are recorded BEFORE that return, which the
// pre-#835 ordering dropped on exactly this path.
// #1983 — everything the suffix spells, recorded for the POINTED-TO
// function type. `ref` is `Amp` (`&`), `LogicalAnd` (`&&`) or
// `Invalid` — the same encoding a member FuncDef's `punct_id` uses.
struct MemberFnSuffix {
    bool is_const = false;
    bool is_volatile = false;
    bool is_noexcept = false;
    // `noexcept(condition)` as written (`absorb_exception_spec`).
    NodePtr condition;
    PunctuatorId ref = PunctuatorId::Invalid;
};

// #1983 — stamp a parsed suffix onto the member pointer's FunctionType
// with the carriers a member FuncDef / FuncDecl already uses for its
// own qualifiers (`keyword_id` = Const, `is_volatile_method`,
// `punct_id` = the ref-qualifier, `is_noexcept`), so "which cv / ref
// does this member function type carry" reads the same on both sides
// of [over.over]. Before #1983 only `const` and `noexcept` were
// recorded, `volatile` / `&` / `&&` were absorbed and DROPPED, and
// nothing downstream read the `const` either — so
// `int (M::*b)() const = &M::im;` bound the non-const overload.
inline void stamp_member_fn_suffix(Node& fn_type, const MemberFnSuffix& s) {
    fn_type.is_noexcept = s.is_noexcept;
    attach_exception_condition(fn_type, s.condition ? deep_copy(*s.condition) : nullptr);
    if (s.is_const) fn_type.keyword_id = KeywordId::Const;
    if (s.is_volatile) fn_type.is_volatile_method = true;
    if (s.ref != PunctuatorId::Invalid) fn_type.punct_id = s.ref;
}

inline std::size_t absorb_member_fn_suffix(const Node& p, std::size_t idx,
                                           MemberFnSuffix* out,
                                           bool* out_hit_end = nullptr) {
    bool* out_is_noexcept = &out->is_noexcept;
    const auto hit_end = [&]() {
        if (out_hit_end) *out_hit_end = true;
        return static_cast<std::size_t>(-1);
    };
    // cv-qualifier-seq: `const` and/or `volatile`, either order, at
    // most one of each ([dcl.fct]/7). Shared with the three member-
    // declarator rules since #852 — `absorb_cv_qualifier_seq` also
    // records the const verdict before reporting the walked-off-the-
    // end -1, which is what this site needs.
    idx = absorb_cv_qualifier_seq(p, idx, &out->is_const, &out->is_volatile);
    if (idx == static_cast<std::size_t>(-1)) return hit_end();
    // ref-qualifier `&` / `&&`, between cv-seq and exception-spec.
    if (is_punct(p.children[idx].get(), PunctuatorId::Amp)
        || is_punct(p.children[idx].get(), PunctuatorId::LogicalAnd)) {
        out->ref = p.children[idx]->punct_id;
        idx = index_alive_offset(p, idx, 1);
        if (idx == static_cast<std::size_t>(-1)) return hit_end();
    }
    // A BARE `noexcept` that ends the child list: `absorb_exception_spec`
    // needs a sibling after the keyword to classify the spec, so it
    // reports -1 without recording the verdict. Recognise the tail
    // spelling here — the same special case `func-pointer-param`
    // carries for `int (*fp)(int) noexcept`. #835.
    if (is_kw(p.children[idx].get(), KeywordId::Noexcept)
        && index_alive_offset(p, idx, 1) == static_cast<std::size_t>(-1)) {
        if (out_is_noexcept) *out_is_noexcept = true;
        return hit_end();
    }
    const std::size_t after = absorb_exception_spec(p, idx, out_is_noexcept,
                                                    &out->condition);
    if (after == static_cast<std::size_t>(-1)) return hit_end();
    return after;
}

// `T(U) const`, `T(U) & noexcept` before the `>`, `,` or `...` of a template's
// list: `T(U)`, with `idx` behind its `)`, is no call.
inline bool function_qualifiers_end_slot(const Node& p, std::size_t idx) {
    if (idx >= p.children.size()) return false;
    MemberFnSuffix suffix;
    const std::size_t end = absorb_member_fn_suffix(p, idx, &suffix);
    if (end == idx || end >= p.children.size()) return false;
    const Node* const next = p.children[end].get();
    return is_punct(next, PunctuatorId::Greater) || is_punct(next, PunctuatorId::RightShift)
        || is_punct(next, PunctuatorId::Comma) || is_punct(next, PunctuatorId::Ellipsis);
}

// `class TT` in `template <template <class X, class Y = X*> class TT>`, whose
// inner head still waits for the default or has just become a list: a name
// behind it and before a `>`, `,` or `=` is a parameter's, no type.
inline bool is_template_template_parameter_key(const Node& p, std::size_t i) {
    const Node* const before = peek(p, i, -1);
    const Node* const name = peek(p, i, 1);
    const Node* const next = peek(p, i, 2);
    return before
        && (is_punct(before, PunctuatorId::Greater) || is_punct(before, PunctuatorId::RightShift)
            || before->kind == NodeKind::TemplateParamList)
        && name && name->kind == NodeKind::NameRef
        && (is_punct(next, PunctuatorId::Greater) || is_punct(next, PunctuatorId::RightShift)
            || is_punct(next, PunctuatorId::Comma) || is_punct(next, PunctuatorId::Assign));
}

// `int`, `const T`, `T*`: a type that no expression spells.
inline bool is_no_value_type(const Node& t) {
    return t.kind == NodeKind::BuiltinType || t.kind == NodeKind::QualifiedType
        || t.kind == NodeKind::PointerType || t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::MemberPointerType;
}

// Scan past the virt-specifier-seq (`override` / `final`, in any order
// and any number per [class.mem.general]) that may sit between a member
// function's exception-spec and its body / `= default` / `;`. Both are
// CONTEXTUAL keywords, so they arrive as plain `NameRef`s. Returns the
// index of the first sibling that is not a virt-specifier, or -1 when
// the run walks off the end. `out_is_final` is set when `final` was
// seen (feeds `Node::is_final`, i.e. the `__is_final` intrinsic).
inline std::size_t absorb_virt_specifiers(const Node& parent,
                                          std::size_t idx,
                                          bool* out_is_final = nullptr,
                                          bool* out_is_override = nullptr) {
    while (idx != static_cast<std::size_t>(-1) && idx < parent.children.size()) {
        const Node* tok = parent.children[idx].get();
        if (!tok || tok->kind != NodeKind::NameRef) break;
        if (tok->text != "override" && tok->text != "final") break;
        if (tok->text == "final" && out_is_final) *out_is_final = true;
        if (tok->text == "override" && out_is_override) *out_is_override = true;
        idx = index_alive_offset(parent, idx, 1);
    }
    return idx;
}

inline bool is_punct(const Node* n, PunctuatorId id) {
    return n && n->kind == NodeKind::TokenPunct && n->punct_id == id;
}

// True when the sibling immediately left of `i` is a `++`/`--` that is
// still an unfolded POSTFIX operator — i.e. it has an Expr of its own
// to its left, so `postfix-inc-dec` will claim it and the pair will
// become an Expr sitting directly left of `i`.
//
// Both unary-prefix rules gate on "no Expr to the left" to tell `-x`
// from `a - x` (and `*p` from `a * p`). A pending `a++` breaks that
// test: at the `-` of `a++ - 2` the left neighbour is the raw `++`
// token, not an Expr, so the sign rule fires and mis-reads the
// subtraction as a unary minus — stranding the `a++` and dropping the
// whole declaration (#668). Treating a pending postfix as an Expr
// restores the disambiguation; postfix-inc-dec folds first and the
// binary reading lands on the next pass.
//
// The `while (cond) ++x;` exception is mirrored from postfix-inc-dec's
// own guard: a ParenExpr pinned as a control-flow condition is NOT the
// postfix operand, so the `++` there really is a prefix operator and
// we must not defer to a fold that will never happen.
inline bool left_is_pending_postfix(const Node& p, std::size_t i) {
    // `f<N - 1>() * N`: the empty group after a `>` is a call's, whose
    // template-id is not folded yet — `()` is no operand of its own.
    const Node* group = i >= 2 ? peek(p, i, -1) : nullptr;
    if (group && group->kind == NodeKind::ParenGroup && is_punct(peek(p, i, -2), PunctuatorId::Greater)
        && std::none_of(group->children.begin(), group->children.end(),
                        [](const NodePtr& c) { return c != nullptr; })) return true;
    const Node* op = peek(p, i, -1);
    if (!is_punct(op, PunctuatorId::PlusPlus)
        && !is_punct(op, PunctuatorId::MinusMinus)) {
        return false;
    }
    const Node* operand = peek(p, i, -2);
    if (!operand || !is_expr_kind(operand->kind)) return false;
    if (operand->kind == NodeKind::ParenExpr
        && condition_keyword_before(p, i, -3)) {
        return false;
    }
    return true;
}

// True when the sibling immediately left of `i` is a PREFIX unary
// operator token that has not folded yet and whose operand is the
// already-folded inner half of a STACKED prefix chain — `**pp`,
// `***q`, `- -x`, `!!x`, `-**pp`. Rules that combine `i` with an
// operator to its RIGHT (binary-op, ternary-expr) must defer on this
// shape: every prefix unary binds tighter than every binary operator
// and tighter than `?:`, so the pending `*` owns `i` before the
// operator does.
//
// Why the chain has to be spelled out (#896): the driver scans one
// rule across the whole block before moving to the next, and a
// firing that cannot re-match the SAME rule's first position
// advances that rule's cursor past it (driver.cpp, the `re_match`
// branch). unary-prefix's first position is the OPERATOR token, so
// after it folds the inner `*pp` of `**pp` its cursor has already
// passed the outer `*`, which therefore waits for the next pass —
// but binary-op's scan comes later in THIS pass and grabs the
// half-built operand first. `**pp = 9` came out as `*(*pp = 9)`:
// the store landed on `p`, not on `*p`. A single prefix operator is
// immune because it sits at a position the unary rule reaches
// before it fires anywhere to its right.
//
// The CB-147 prev-punct guard in binary-op hides most of this by
// accident (a pending `*`/`-` scores as a tighter binary operator),
// which is why only the assignment tier, the relational tier and
// `?:` were visibly broken.
//
// Deadlock contract: the operand must already be a `UnaryOp`, which
// is what makes the deferral safe — it is the one operand shape that
// trips NONE of the declines in unary-prefix / unary-logical-sign
// (`&Name<…>`, the `~Foo()` dtor shape, a postfix `(`/`[`/`++`
// suffix), so the outer prefix operator is guaranteed to fold on the
// next pass. A bare NameRef operand is deliberately NOT covered:
// `&foo < x` is a shape unary-prefix declines by design, and
// deferring there would strand the comparison forever.
inline bool left_is_pending_prefix_unary(const Node& p, std::size_t i) {
    const Node* op = peek(p, i, -1);
    // sizeof sizeof x + n: the outer sizeof still owns the complete
    // unary operand before any binary operator may consume it.
    if (is_kw(op, KeywordId::Sizeof)) {
        const Node* operand = peek(p, i);
        return operand && is_expr_kind(operand->kind);
    }
    if (!op || op->kind != NodeKind::TokenPunct) return false;
    switch (op->punct_id) {
        case PunctuatorId::Star:
        case PunctuatorId::Amp:
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::LogicalNot:
        case PunctuatorId::Tilde:
        case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus:
            break;
        default:
            return false;
    }
    const Node* operand = peek(p, i);
    if (!operand || operand->kind != NodeKind::UnaryOp) return false;
    // `op` is only a PREFIX operator when nothing (or a non-Expr)
    // sits to its left; otherwise `a * *p` is a multiplication and
    // binary-op is right to claim it. Mirrors the left check both
    // unary rules make, including their `while (cond) *p++;`
    // exception — a ParenExpr pinned as a control-flow condition is
    // not an operand.
    const Node* before = peek(p, i, -2);
    if (before && is_expr_kind(before->kind)) {
        if (before->kind != NodeKind::ParenExpr) return false;
        if (!condition_keyword_before(p, i, -3)) return false;
    }
    // A pending postfix `a++` left of `op` makes `op` binary after
    // all (#668) — and both unary rules decline there, so deferring
    // would wait on a fold that never comes.
    const std::size_t op_idx = index_alive_offset(p, i, -1);
    if (op_idx != static_cast<std::size_t>(-1)
        && left_is_pending_postfix(p, op_idx)) {
        return false;
    }
    return true;
}

// A new-type-id starts after `new` or its placement argument list.
inline bool left_is_new_type(const Node& p, std::size_t i) {
    const Node* prev = peek(p, i, -1);
    return is_kw(prev, KeywordId::New)
        || (prev && (prev->kind == NodeKind::ParenGroup
                     || prev->kind == NodeKind::ParenExpr)
            && is_kw(peek(p, i, -2), KeywordId::New));
}

// True when the sibling immediately left of `i` is the `->` of a
// TRAILING RETURN TYPE — i.e. `i` holds the return type of
// `(params) [specifiers] -> T`, not the right-hand side of a member
// access `p->m`.
//
// The name-less pointer-/reference-type branches key off a punctuator
// terminator (`;`, `,`, `)`, `>`), which covers every trailing-return
// DECLARATION. A DEFINITION terminates with its body Block instead, so
// `-> int* { … }` never folded: the `*` stayed a loose token and the
// whole declaration went with it — for a lambda, the entire VarDecl
// (#720).
//
// Telling the two `->`s apart is what the left walk is for: a trailing
// return type is preceded by the parameter ParenGroup, possibly across
// the cv-/ref-qualifiers, `noexcept` and attributes that may sit in
// between; a member access is preceded by an expression.
inline bool left_is_trailing_return_arrow(const Node& p, std::size_t i) {
    if (i == 0) return false;
    if (!is_punct(peek(p, i, -1), PunctuatorId::Arrow)) return false;
    for (long back = 2; back <= 12; ++back) {
        const Node* x = peek(p, i, -back);
        if (!x) return false;
        if (x->kind == NodeKind::ParenGroup) return true;
        if (x->kind == NodeKind::AttributeList
            || x->kind == NodeKind::NoexceptExpr) continue;
        if (x->kind == NodeKind::TokenKw) {
            switch (x->keyword_id) {
                case KeywordId::Const:
                case KeywordId::Volatile:
                case KeywordId::Noexcept:
                case KeywordId::Mutable:
                case KeywordId::Constexpr:
                case KeywordId::Consteval:
                case KeywordId::Static:
                    continue;
                default:
                    return false;
            }
        }
        // Ref-qualifier `&` / `&&` on a member function declarator.
        if (is_punct(x, PunctuatorId::Amp)
            || is_punct(x, PunctuatorId::LogicalAnd)) continue;
        return false;
    }
    return false;
}

inline NodePtr fresh(NodeKind k, const Node& start, const Node& end) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = start.start_loc;
    n->end_loc = end.end_loc;
    return n;
}

// The initializer of an array in parentheses, `int a[3](1, 2);` and
// `new int[3](1, 2)` ([dcl.init.general]/16.5), as the expression rules leave
// it: `ParenExpr` around one element (`ParenGroup` around a braced one),
// `ParenGroup{ArgList}` around more.
inline bool is_parenthesized_initializer(const Node* n) {
    return n && n->children.size() == 1 && n->children[0]
        && (n->kind == NodeKind::ParenExpr
            || (n->kind == NodeKind::ParenGroup && (n->children[0]->kind == NodeKind::ArgList
                                                    || n->children[0]->kind == NodeKind::InitList)));
}

// The same as a list. An element of it initializes one element of the array,
// may narrow and has no braces to leave out: `call_arguments` on an `InitList`
// says so.
inline NodePtr list_from_parentheses(NodePtr from) {
    NodePtr list = fresh(NodeKind::InitList, *from, *from);
    list->call_arguments = true;
    if (from->children[0]->kind == NodeKind::ArgList) {
        list->children = std::move(from->children[0]->children);
    } else {
        list->children = std::move(from->children);
    }
    return list;
}

inline NodePtr take_substatement(NodePtr body) {
    // [stmt.pre]: an unbraced declaration has its own block scope and
    // lifetime, just as if it were enclosed in braces (#2248).
    if (!body || !is_declaration_statement(*body)) return body;
    auto block = fresh(NodeKind::Block, *body, *body);
    block->children.push_back(std::move(body));
    return block;
}

// Is `n` a label whose statement comes behind it: `case 4:`, `default:`, or `again: case 4:`?
inline bool is_open_label(const Node* n) {
    while (n && n->kind == NodeKind::LabelStmt && !n->children.empty()) n = n->children.back().get();
    return n && (n->kind == NodeKind::CaseLabel || n->kind == NodeKind::DefaultLabel);
}

// The last node of the substatement that starts at `i`, or -1 when there is
// none or it is not complete. The labels before a statement are a part of it
// ([stmt.label]/1). A declaration of several declarators is one
// statement, of which `multi-decl` leaves a node for each, all but the last
// marked `declaration_continues`.
inline std::size_t substatement_end(const Node& p, std::size_t i) {
    if (is_open_label(peek(p, i)))
        do i = index_alive_offset(p, i, 1);
        while (i != static_cast<std::size_t>(-1) && peek(p, i)
               && (is_open_label(peek(p, i)) || peek(p, i)->kind == NodeKind::AttributeList));
    for (std::size_t at = i; at != static_cast<std::size_t>(-1); at = index_alive_offset(p, at, 1)) {
        const Node* n = peek(p, at);
        if (at == i ? !is_substatement(n) : !is_declaration_statement(*n)) break;
        while ((n->kind == NodeKind::DeclModifierList || n->kind == NodeKind::LabelStmt)
               && !n->children.empty())
            n = n->children.back().get();
        if (!n->declaration_continues) return at;
    }
    return static_cast<std::size_t>(-1);
}

// The substatement in the nodes from `first` to `last`.
inline NodePtr take_substatement(Node& p, std::size_t first, std::size_t last) {
    if (first == last) return take_substatement(std::move(p.children[first]));
    auto block = fresh(NodeKind::Block, *p.children[first], *p.children[last]);
    for (std::size_t at = first; at <= last; ++at)
        if (p.children[at]) block->children.push_back(std::move(p.children[at]));
    return block;
}

// The initializer behind the `=` of a declarator of the type `type`. A `{…}`
// is marked as the one of a copy-list-initialization, and `T x = (e);` is stored
// as the `T x = e;` it is: a ParenExpr in the slot is the argument of `T x(e);`,
// where an `explicit` constructor is a candidate. For `decltype(auto)` the
// parentheses count ([dcl.type.decltype]/1).
inline NodePtr take_copy_initializer(const Node& type, NodePtr init) {
    if (init->kind == NodeKind::InitList) {
        init->punct_id = PunctuatorId::Assign;
        return init;
    }
    if (type.kind == NodeKind::DecltypeExpr && type.children.size() == 1 && type.children[0]
        && type.children[0]->kind == NodeKind::BuiltinType
        && type.children[0]->keyword_id == KeywordId::Auto) return init;
    while (init->kind == NodeKind::ParenExpr && init->children.size() == 1 && init->children[0]
           && init->children[0]->kind != NodeKind::FoldExpr)
        init = std::move(init->children[0]);
    return init;
}

// An init-statement moved into the slot 0 of an `IfStmt` / `SwitchStmt`
// / `ForStmt`: a structured binding declaration and an alias are wrapped in a
// Block (see `is_header_stmt`, #2720); everything else is moved as is.
inline NodePtr take_init_statement(NodePtr init) {
    if (!init || (init->kind != NodeKind::StructuredBindingDecl && !is_alias_decl(init.get()))) return init;
    auto block = fresh(NodeKind::Block, *init, *init);
    block->children.push_back(std::move(init));
    return block;
}

// Reclassify ONE element of an already-decided braced-init list.
//
// The `block` rule wraps every `{ … }` as a `Block` before anything
// knows what it is, so a nested brace element of a brace-init arrives
// here as a raw `Block`. Both rules that BUILD an `InitList` —
// `init-list` (the `= { … }` / `Type name { … }` declaration spelling)
// and `brace-construct-expr` (the `Type{ … }` prvalue spelling) — must
// convert those nested Blocks, and they must convert them the SAME way:
// they are two spellings of one initialisation, and lowering has only
// the `InitList` shape to work with (`lower_aggregate_element` keys the
// nested-aggregate and value-init cases off `NodeKind::InitList`; a
// surviving raw `Block` falls off every one of them and the whole
// aggregate lands at `Placeholder "call target unresolved"`).
//
// Only call this once the caller has already committed to "this Block
// IS a braced-init list" — the function itself applies no context
// heuristic, it only refuses a Block whose children are not a
// comma-separated run of expression-shaped nodes (or nested Blocks),
// handing such a Block back untouched.
//
// #865: `brace-construct-expr` moved its Block's children over
// verbatim, leaving nested Blocks for `init-list` to fold "on a
// re-pass" — but once inside an `InitList` parent the commas are gone,
// so `init-list`'s prev-sibling test can never fire again and the
// re-pass never came. `U{1, {}, 3}` survived only because the middle
// element's comma let `init-list` fold it BEFORE the prvalue rule ran;
// a LEADING nested brace (`U{{}, 2, 3}`, `U{{1,2}, 3}`) had no such
// comma to its left and stayed a `Block` forever, while the same list
// in the declaration spelling (`U u{{1,2}, 3}`) worked.
inline NodePtr fold_brace_init_element(NodePtr c) {
    if (!c || c->kind != NodeKind::Block) return c;
    for (const auto& cc : c->children) {
        if (is_punct(cc.get(), PunctuatorId::Comma)) continue;
        if (!cc || (!is_expr_kind(cc->kind)
                    && cc->kind != NodeKind::Block)) {
            return c;  // not a valid init shape — leave it alone
        }
    }
    auto il = fresh(NodeKind::InitList, *c, *c);
    for (auto& cc : c->children) {
        if (is_punct(cc.get(), PunctuatorId::Comma)) continue;
        il->children.push_back(fold_brace_init_element(std::move(cc)));
    }
    return il;
}

// Clones of the contiguous run of declaration-modifier keywords ending
// immediately before index `i`, in SOURCE (outside-in) order.
//
// Every rule that splits one declarator out of a multi-declarator list
// needs them: in `static constexpr int a = 1, b = 2;` the modifiers are
// siblings of the leading `Type Name`, not yet wrapped in a
// DeclModifierList (`decl-modifier` runs after all the splitters), and
// it only ever wraps the FIRST VarDecl — so a split that does not
// replay them leaves `b` neither static nor constexpr. Callers push the
// clones back into the parent as trailing nodes, ahead of the re-emitted
// base type. Shared so the keyword set cannot drift between the
// splitters (multi-decl, func-pointer-decl, array-pointer-decl). #567.
inline std::vector<NodePtr> clone_leading_decl_modifiers(const Node& p,
                                                         std::size_t i) {
    std::vector<NodePtr> mods;  // collected inside-out
    long lookback = 1;
    while (i >= static_cast<std::size_t>(lookback)) {
        const Node* prev = peek(p, i, -lookback);
        // #785 — `alignas(8) char a, b;`: the alignment-specifier
        // appertains to EVERY declarator of the declaration
        // ([dcl.align]/1 via [dcl.attr.grammar]/5), so the
        // `alignas (arg)` pair is replayed like a modifier keyword.
        if (prev && (prev->kind == NodeKind::ParenExpr
                     || prev->kind == NodeKind::ParenGroup)
            && i >= static_cast<std::size_t>(lookback + 1)) {
            const Node* kw = peek(p, i, -(lookback + 1));
            if (kw && kw->kind == NodeKind::TokenKw
                && kw->keyword_id == KeywordId::Alignas) {
                mods.push_back(deep_copy(*prev));
                mods.push_back(deep_copy(*kw));
                lookback += 2;
                continue;
            }
        }
        // `[[gnu::aligned(16)]] int a, b;`: of every declarator too ([dcl.pre]/3). One that stood behind the first declarator
        // is of that one alone.
        if (prev && ((prev->kind == NodeKind::AttributeList && !prev->is_pack) || is_raw_attribute_group(prev))) {
            mods.push_back(deep_copy(*prev));
            ++lookback;
            continue;
        }
        if (prev && prev->kind == NodeKind::AttributeList) {
            ++lookback;
            continue;
        }
        if (!prev || prev->kind != NodeKind::TokenKw) break;
        bool is_mod = false;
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
            case KeywordId::ThreadLocal:
            // #2733 — `typedef` is a decl-specifier too ([dcl.typedef]/1):
            // in `typedef int A, (*F)();` every declarator names a TYPE.
            // Replayed, it puts `typedef-decl`'s `[typedef, VarDecl]`
            // window in front of each split-off declarator.
            case KeywordId::Typedef:
                is_mod = true;
                break;
            default:
                break;
        }
        if (!is_mod) break;
        mods.push_back(deep_copy(*prev));
        ++lookback;
    }
    for (std::size_t a = 0, b = mods.size(); a + 1 < b; ++a, --b) {
        mods[a].swap(mods[b - 1]);
    }
    return mods;
}

// Precedence of a binary punctuator. Returns 0 for non-binary-op
// punctuators. Higher = tighter binding. Numbers are our internal
// scale, not the C++ standard's level numbers — the ordering matches
// the standard (`*` tightest, `=`/compound-assign loosest).
inline int op_precedence(PunctuatorId p) {
    switch (p) {
        // Pointer-to-member binds tightest among binary ops — directly
        // above `*`/`/`/`%`. C++ standard puts `.*`/`->*` between
        // postfix and multiplicative; we lump them with the other
        // tight binary ops because postfix is handled by separate
        // rules anyway.
        case PunctuatorId::DotStar:
        case PunctuatorId::ArrowStar:    return 75;
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:      return 70;
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:        return 60;
        case PunctuatorId::LeftShift:
        case PunctuatorId::RightShiftOperator:
        case PunctuatorId::RightShift:   return 55;
        case PunctuatorId::Spaceship:    return 52;  // <=> sits between shifts and comparisons
        case PunctuatorId::Less:
        case PunctuatorId::Greater:
        case PunctuatorId::LessOperator:
        case PunctuatorId::GreaterOperator:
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
        // precedence. They are right-associative — binary-op defers
        // when the operator after its right operand is also
        // assignment-tier, see `is_assign_punct` (#229).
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

// The operator a token spells: `<` for both kinds of `<` token
// (parser/angle_roles.h). An expression node carries this id.
inline PunctuatorId spelled_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::LessOperator:       return PunctuatorId::Less;
        case PunctuatorId::GreaterOperator:    return PunctuatorId::Greater;
        case PunctuatorId::RightShiftOperator: return PunctuatorId::RightShift;
        default:                               return p;
    }
}

// Is this `<` known to open a template-argument (or template-parameter)
// list, this `>` / `>>` to close one? False means undecided.
inline bool opens_list(const Node* n) {
    return n && n->is_pack && is_punct(n, PunctuatorId::Less);
}
inline bool closes_list(const Node* n) {
    return n && n->is_pack && (is_punct(n, PunctuatorId::Greater)
                               || is_punct(n, PunctuatorId::RightShift));
}

// `Node::int_value` of a `>>` whose first half closes a list, and of the `>`
// that ends a template-parameter-list.
inline constexpr int kSecondHalfCloses = 1;
inline constexpr int kSecondHalfCompares = 2;
inline constexpr int kSecondHalfClosesHead = 3;
inline constexpr int kClosesHead = 4;

// Does the `,` on the left of `p.children[i]` separate the arguments of a template, `D<int, T{1}> d;`?
inline bool follows_comma_of_open_list(const Node& p, std::size_t i) {
    if (!is_punct(peek(p, i, -1), PunctuatorId::Comma)) return false;
    int closed = 0;
    for (std::size_t k = i; k-- > 0;) {
        const Node* const c = p.children[k].get();
        if (is_punct(c, PunctuatorId::Semicolon)) return false;
        if (closes_list(c)) {
            const bool both = is_punct(c, PunctuatorId::RightShift)
                && (c->int_value == kSecondHalfCloses || c->int_value == kSecondHalfClosesHead);
            closed += both ? 2 : 1;
        } else if (opens_list(c) && closed-- == 0) {
            return true;
        }
    }
    return false;
}

// The `>` that is left of a `>>` when its first half has closed a list.
inline NodePtr second_half_of(const Node& shift) {
    auto gt = std::make_unique<Node>();
    gt->kind = NodeKind::TokenPunct;
    gt->punct_id = shift.int_value == kSecondHalfCompares
        ? PunctuatorId::GreaterOperator : PunctuatorId::Greater;
    gt->is_pack = shift.int_value == kSecondHalfCloses
        || shift.int_value == kSecondHalfClosesHead;
    if (shift.int_value == kSecondHalfClosesHead) gt->int_value = kClosesHead;
    gt->start_loc = shift.start_loc;
    gt->end_loc = shift.end_loc;
    return gt;
}

// Does the node at `i` go on a nested-name-specifier whose template-id still
// waits for its arguments: `T` in `B<1 | 2>::T x;`? No rule may start there,
// but those that make a node of one token.
inline bool continues_raw_template_id_slow(const Node& p, std::size_t i) {
    if (!is_punct(peek(p, i, -1), PunctuatorId::ScopeResolution)) return false;
    const NodeKind k = peek(p, i)->kind;
    if (k == NodeKind::TokenId || k == NodeKind::TokenKw) return false;
    const Node* angle = peek(p, i, -2);
    return closes_list(angle) && angle->int_value != kClosesHead;
}
inline bool continues_raw_template_id(const Node& p, std::size_t i) {
    if (i == 0) return false;
    // Asked before every rule: the common answer first.
    const Node* left = p.children[i - 1].get();
    if (left && left->punct_id != PunctuatorId::ScopeResolution) return false;
    return continues_raw_template_id_slow(p, i);
}

// Precedence of the binary operator `n` can be; 0 for an angle of a list.
inline int infix_precedence(const Node* n) {
    if (!n || n->kind != NodeKind::TokenPunct || opens_list(n) || closes_list(n)) return 0;
    return op_precedence(n->punct_id);
}

// Simple-assignment or any compound-assignment punctuator — the one
// right-associative binary tier. Kept next to `op_precedence` so the
// two stay in sync (both list the same eleven punctuators).
inline bool is_assign_punct(PunctuatorId p) {
    switch (p) {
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
        case PunctuatorId::RightShiftAssign: return true;
        default:                             return false;
    }
}

// #763 — a punctuator that, sitting immediately LEFT of a type slot,
// proves the slot is an expression operand and not a declarator's
// type. Two families, both invisible to `op_precedence` (which
// returns 0 for all of them):
//
//   - the prefix-only unary operators `!` `~` `++` `--`. Their right
//     operand is always an expression; C++ has no declarator whose
//     type specifier can follow one. Unlike `-` / `+` / `*` / `&`
//     they have no binary counterpart, so `op_precedence` scores
//     them 0 and the generic operator-punct guard in
//     `pointer-type` / `reference-type` lets them through — which is
//     how `bool b = !t && u;` used to fold as the rvalue-reference
//     declaration `t&& u` and lose the whole `b` VarDecl.
//   - the ternary separators `?` / `:`. The slot after either is an
//     operand of the surrounding conditional.
//
// One-sided by construction: it only ever makes a declarator rule
// DECLINE, and the punctuators listed here are still raw tokens at
// skeleton time (the expression rules that would consume them run
// much later, in the main fixpoint).
inline bool left_punct_pins_expression_operand(const Node* prev) {
    if (!prev || prev->kind != NodeKind::TokenPunct) return false;
    switch (prev->punct_id) {
        case PunctuatorId::LogicalNot:
        case PunctuatorId::Tilde:
        case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus:
        case PunctuatorId::Question:
        case PunctuatorId::Colon:  return true;
        default:                   return false;
    }
}

// #819 — the exception to the `:` arm above: the colon that TERMINATES
// a `case` / `default` label. A label ends a statement, so the slot
// after it opens a fresh one and may perfectly well start with a
// declarator's type — `switch (x) { default: T* p = &n; … }` is a
// declaration, not a stray type followed by `*p = &n`.
//
// The two colons cannot be told apart from the punctuator alone, and
// the callers are `pointer-type` / `reference-type`, which are
// SKELETON-ONLY rules (spike_rules.cpp registers them via
// `skeleton_only()`, priority 133/134). They therefore run long before
// `case-label` / `default-label` (main fixpoint, 391/392) fold the
// label away: the raw `:` is the only thing they ever see, and a
// declined fold is never retried. That is why `default: T* p = &n;`
// mis-parsed while the SAME declaration one statement later was fine.
//
// `i` is the type slot; the scan starts at its left neighbour, which
// the caller has already established is a `:`, and walks left over
// live siblings looking for the label's introducer. It stops at
// anything that proves this is not a label: a `?` (a ternary's colon
// always has its `?` as a live sibling at this level — the pre-fold
// sweep has already collapsed every bracketing pair into a group
// node), another `:`, a `;`, or a folded statement. Bounded, and
// one-sided by construction: it can only ever let a declarator rule
// fire that would otherwise have declined.
inline bool left_colon_closes_switch_label(const Node& p, std::size_t i) {
    std::size_t scanned = 0;
    for (std::size_t j = i; j-- > 0; ) {
        const Node* c = p.children[j].get();
        if (!c) continue;  // tombstone
        if (++scanned > 32) return false;
        if (scanned == 1) {  // the `:` itself
            if (!is_punct(c, PunctuatorId::Colon)) return false;
            continue;
        }
        if (c->kind == NodeKind::TokenKw) {
            // `case` / `default` introduce a label; any other keyword
            // may legitimately sit inside a case's constant expression
            // (`case sizeof(int):`), so keep walking.
            if (c->keyword_id == KeywordId::Case
                || c->keyword_id == KeywordId::Default) return true;
            continue;
        }
        if (c->kind == NodeKind::TokenPunct) {
            switch (c->punct_id) {
                case PunctuatorId::Question:
                case PunctuatorId::Colon:
                case PunctuatorId::Semicolon: return false;
                default: break;
            }
            continue;
        }
        if (is_stmt_kind(c->kind)) return false;
    }
    return false;
}

// #813 — PROOF that a `(` group is a call's ARGUMENT list and not a
// function PARAMETER list.
//
// `Name * Name` / `Name & Name` inside a paren group is
// [dcl.ambig.res] in miniature, and the two readings are spelled
// identically:
//
//     f(a, x * y)             // call: multiply two locals
//     void h(U u, T * p);     // declaration: a pointer parameter
//
// `pointer-type` / `reference-type` used to take "a `,` sits
// immediately left" (and, at the head slot, "some later `,` exists")
// as proof of a fresh parameter slot. A comma separates call
// arguments just as readily, and there the fold is LOSSY rather than
// late: the composed `PointerType(x) y` pair makes `arg-list`
// decline, `param-list` then claims the whole group, and the
// enclosing statement dissolves — `f(a, x*y)` reached the interpreter
// as a Placeholder and `f(x*y, a)` became a ParamList inside a
// stranded ParenGroup.
//
// The proof is the one #763's guard (e) already established for the
// strict function-type composer: a comma-separated SLOT that holds a
// single node which is a value, not a declarator. A parameter list
// slot is `Type [* & const …] Name` — two nodes at minimum — or a
// bare unnamed type. So one lone `a` / `1` / `p->q` among the slots
// says "these are arguments" about the WHOLE group, which is exactly
// what the ambiguous slot next door needs to know.
//
// A lone NameRef / QualifiedName counts, per that same precedent: an
// unnamed parameter spelled as a bare type name next to a NAMED
// pointer parameter (`h(U, T* p)`) is far rarer than a variable
// argument, and at declaration scope the prefold silhouette
// (`is_pack`) has already settled the question before we get here.
//
// One-sided by construction — it only ever makes a declarator rule
// DECLINE, and only for the bare-`NameRef`-typed shape. A builtin or
// compound type at the head is not ambiguous with an expression and
// never consults this.
inline bool paren_group_shows_call_argument_proof(const Node& p) {
    if (p.kind != NodeKind::ParenGroup) return false;
    // The prefold declarator silhouettes (CB-104 operator head,
    // CB-194 `Type Name (`, #484 ctor head, #763 lambda declarator)
    // already proved a parameter list. Never contradict them.
    if (p.is_pack) return false;
    if (p.call_arguments) return true;
    // A lone slot child that cannot stand in type position: any
    // expression kind that is not also a type spelling. `TemplateId`
    // is both, so it is not proof; `NameRef` / `QualifiedName` are
    // too, but guard (e) settled that call reading already.
    auto lone_child_is_value = [](const Node* c) {
        if (!c) return false;
        if (c->kind == NodeKind::NameRef
            || c->kind == NodeKind::QualifiedName
            || c->kind == NodeKind::ParenGroup) return true;   // `f(a * b, (c * d))`
        return is_expr_kind(c->kind) && !is_type_kind(c->kind);
    };
    // The second proof, for the slots that are runs rather than single
    // nodes (`f(a + 1, x * y)`): a punctuator no PARAMETER DECLARATOR
    // can carry. Deliberately excludes everything a declarator or a
    // template-argument list may legitimately spell — `*` `&` `&&`
    // (declarator operators), `<` `>` `<<` `>>` `<=` `>=` (angle
    // brackets in disguise), `::`, `...`, and `:` (a range-for
    // header's `for (T& e : v)` is a ParenGroup too).
    auto punct_is_expression_only = [](PunctuatorId id) {
        switch (id) {
            case PunctuatorId::Plus:
            case PunctuatorId::Minus:
            case PunctuatorId::Slash:
            case PunctuatorId::Percent:
            case PunctuatorId::Caret:
            case PunctuatorId::Pipe:
            case PunctuatorId::LogicalOr:
            case PunctuatorId::LogicalNot:
            case PunctuatorId::Tilde:
            case PunctuatorId::PlusPlus:
            case PunctuatorId::MinusMinus:
            case PunctuatorId::Equal:
            case PunctuatorId::NotEqual:
            case PunctuatorId::Question:
            case PunctuatorId::Dot:
            case PunctuatorId::Arrow:
                return true;
            default:
                return false;
        }
    };
    // The third proof — guard (e) again, one level down: a slot
    // spelled `Name ( … )` where the parens are themselves call-
    // shaped (empty, or a single value child). `f(fn(a), x * y)`.
    // The declaration reading of that slot is a function-TYPED
    // parameter (`U f(V)`) or a redundantly parenthesised declarator
    // (`U (v)`); #763 already ruled that a paren holding one bare name
    // is call evidence, and at declaration scope `is_pack` has settled
    // the question long before we get here.
    auto paren_is_call_shaped = [&](const Node& g) {
        const Node* sole = nullptr;
        std::size_t n = 0;
        for (std::size_t j = 0; j < g.children.size(); ++j) {
            if (g.children.kind_at(j) >= kNodeKindSlots) continue;  // tombstoned
            const Node* c = g.children[j].get();
            if (!c) continue;
            ++n;
            if (n > 1) return false;
            sole = c;
        }
        return n == 0 || lone_child_is_value(sole);
    };
    // Walk the top-level comma-separated slots. A comma nested inside
    // an unfolded `<…>` argument list splits a slot too early, which
    // can only ever SPLIT one slot into several multi-child ones —
    // never manufacture a lone one — so it cannot create a false
    // proof.
    const Node* first = nullptr;
    const Node* only = nullptr;
    std::size_t in_slot = 0;
    // Everything after a top-level `=` in a slot is a DEFAULT
    // ARGUMENT — an expression by definition, and no evidence at all
    // about the declarator in front of it. `void h(T* p, int n = -1)`
    // must not read its `-` as proof of a call.
    bool past_assign = false;
    bool expr_punct = false;
    for (std::size_t k = 0; k <= p.children.size(); ++k) {
        const bool end = (k == p.children.size());
        const Node* c = nullptr;
        if (!end) {
            if (p.children.kind_at(k) >= kNodeKindSlots) continue;  // tombstoned
            c = p.children[k].get();
            if (!c) continue;
        }
        if (end || (c->kind == NodeKind::TokenPunct
                    && c->punct_id == PunctuatorId::Comma)) {
            if (expr_punct) return true;
            if (in_slot == 1 && lone_child_is_value(only)) return true;
            if (in_slot == 2 && first
                && (first->kind == NodeKind::NameRef
                    || first->kind == NodeKind::QualifiedName)
                && only && only->kind == NodeKind::ParenGroup
                && paren_is_call_shaped(*only)) {
                return true;
            }
            in_slot = 0;
            first = nullptr;
            only = nullptr;
            past_assign = false;
            expr_punct = false;
            continue;
        }
        if (in_slot == 0) first = c;
        ++in_slot;
        only = c;
        if (c->kind == NodeKind::TokenPunct) {
            if (c->punct_id == PunctuatorId::Assign) {
                past_assign = true;
            } else if (!past_assign
                       && punct_is_expression_only(c->punct_id)) {
                expr_punct = true;
            }
        }
    }
    return false;
}

inline bool block_proves_no_declaration(const Node& p);

// `X * name{…}` with `X` at `i`: a product where an operand begins (`V q = a * V{1, 2};`,
// `f(a * V{1, 2})`, `for (int y : a * V{1, 2})`, `int q[]{a * V{1, 2}, 5};`), a pointer where a declaration may
// (`T* p{};`, `if (T* p{f()})`).
inline bool multiplies_after_an_operand(const Node& p, std::size_t i) {
    const Node* const before = peek(p, i, -1);
    if (!before) return p.kind == NodeKind::ArgList || p.call_arguments || block_proves_no_declaration(p);
    if (before->kind == NodeKind::TokenKw) {
        return before->keyword_id == KeywordId::Return || before->keyword_id == KeywordId::Throw
            || before->keyword_id == KeywordId::CoReturn || before->keyword_id == KeywordId::CoYield;
    }
    if (before->kind != NodeKind::TokenPunct) return false;
    switch (before->punct_id) {
        case PunctuatorId::Colon:       // not `public: T* p{};`
        case PunctuatorId::Semicolon:   // the second and the third part of `for (…; …; …)`
            return p.kind == NodeKind::ParenGroup;
        case PunctuatorId::Less: case PunctuatorId::LessOperator:
        case PunctuatorId::Comma: case PunctuatorId::Plus: case PunctuatorId::Minus: case PunctuatorId::Star: case PunctuatorId::Slash:
        case PunctuatorId::Percent: case PunctuatorId::Pipe: case PunctuatorId::Caret: case PunctuatorId::Amp:
        case PunctuatorId::LogicalAnd: case PunctuatorId::LogicalOr: case PunctuatorId::LogicalNot:
        case PunctuatorId::Equal: case PunctuatorId::NotEqual: case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual: case PunctuatorId::Spaceship: case PunctuatorId::LeftShift:
        case PunctuatorId::Question:
            return true;
        default:
            return is_assign_punct(before->punct_id);
    }
}

// May the name `t` at `i` be a value: in `(a * b)` and `(n::v * b)`, but not in `(typename T::t * p)`
// and not in a group that is proven a parameter list?
inline bool may_name_a_value(const Node& p, std::size_t i, const Node& t) {
    return t.kind == NodeKind::NameRef
        || (t.kind == NodeKind::QualifiedName && !(p.kind == NodeKind::ParenGroup && p.is_pack)
            && !is_kw(peek(p, i, -1), KeywordId::Typename));
}

// A braced group that PROVES it declares nothing — the brace-level
// twin of `paren_group_shows_call_argument_proof` above.
//
// Every C++ declaration is terminated by a `;` at its OWN brace level.
// So a `Block` with no live top-level `;` is not a compound statement
// holding declarations; it is a braced initializer-list (`return {1,
// a * b, false}`, `T v = {x & y, z}`, the inner `{…}` of `{{a * b, c}}`)
// or a body that declares nothing either way. Inside one the
// `Type * Name` / `Type & Name` DECLARATOR reading is impossible by
// construction: the `*` is a multiplication and the `&` a bitwise AND.
//
// Semicolons at a NESTED brace level do not count and must not — in
// `{ []{ int* q; return q; }(), a * b }` that `;` sits inside the
// lambda's own Block node, not among these children, and the outer
// braces are still an initializer list.
//
// Consulted ONLY for the bare `Type * Name` declarator shape. The
// NAME-LESS pointer/reference spellings (`static_cast<Foo*>(p)`,
// `vector<int*, A>{}`, `(int*)0`) are type-position folds that appear
// inside braced initializers all the time and must keep firing — their
// `*` has a punctuator, not a name, on its right and so was never
// ambiguous with a multiplication in the first place.
//
// Timing: pointer-type / reference-type are `skeleton_only`, and at
// composer time a Block's statements are still raw tokens with their
// `;` live among these children. The folded-statement test keeps the
// answer honest for any later caller. #918.
inline bool block_proves_no_declaration(const Node& p) {
    if (p.kind != NodeKind::Block) return false;
    for (std::size_t k = 0; k < p.children.size(); ++k) {
        if (p.children.kind_at(k) >= kNodeKindSlots) continue;  // tombstoned
        const Node* c = p.children[k].get();
        if (!c) continue;
        if (c->kind == NodeKind::TokenPunct
            && c->punct_id == PunctuatorId::Semicolon) return false;
        // An already-folded statement or declaration swallowed its own
        // `;` on the way in — a compound statement either way. A nested
        // `Block` child is excluded: it is `is_stmt_kind`, but it is
        // also how an aggregate initializer spells a sub-object.
        if (c->kind != NodeKind::Block && is_stmt_kind(c->kind)) {
            return false;
        }
    }
    return true;
}

// `[Name, op, name, (…) or […], after]` at `i` of a block, `op` one of `*`, `&`,
// `&&`: does `after` prove `name(…)` an operand of an expression? Behind a
// declarator with parentheses a block has `;`, `,` or a keyword (`noexcept`),
// behind one with brackets an initializer as well; an operator, a member access,
// a further call or subscript continue an expression (`q && f(1) && g(2);`).
inline bool operand_follows_declarator_shape(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::Block || !is_expr_kind(p.children[i]->kind)) return false;
    const Node* const term = peek(p, i, 3);
    const Node* const after = peek(p, i, 4);
    if (!term || !after) return false;
    const bool brackets = term->kind == NodeKind::BracketGroup;
    if (after->kind == NodeKind::TokenPunct)
        return after->punct_id != PunctuatorId::Semicolon && after->punct_id != PunctuatorId::Comma
            && !(brackets && after->punct_id == PunctuatorId::Assign);
    if (brackets) return after->kind == NodeKind::ParenGroup;
    if (after->kind != NodeKind::BracketGroup) return after->kind == NodeKind::ParenGroup;
    const Node* const inner = peek(*after, 0, 0);   // `[[…]]` is an attribute
    return inner && inner->kind != NodeKind::BracketGroup;
}

// Is this ParenGroup the function-shape (empty, or single ParamList
// child)? Used by func-def / func-decl / ctor-* / dtor-* to
// distinguish a declarator from an expression-statement call.
inline bool is_func_param_paren(const Node* pg) {
    if (!pg) return false;
    // Single-unnamed-Type ParenGroup, or — when paren-expr already
    // wrapped it — a ParenExpr containing a single NameRef /
    // QualifiedName. The latter happens for `Cls(nullptr_t)` inside
    // a class body where paren-expr fired before ctor-def could
    // see the `(NameRef)` shape; the NameRef is unambiguously a
    // type at parse time (the resolver hasn't pinned it yet, but
    // the surrounding member-context guarantees the parameter
    // interpretation). Accept both shapes so ctor-def / dtor-def /
    // func-decl can claim the right form.
    if (pg->kind == NodeKind::ParenExpr
        && pg->children.size() == 1
        && pg->children[0]
        && (pg->children[0]->kind == NodeKind::NameRef
             || pg->children[0]->kind == NodeKind::QualifiedName)) {
        return true;
    }
    if (pg->kind != NodeKind::ParenGroup) return false;
    if (pg->children.empty()) return true;
    if (pg->children.size() == 1
        && pg->children[0]->kind == NodeKind::ParamList) return true;
    // Single-unnamed-Type child — `(const T&)`, `(int)`. The param-
    // list rule refuses to fold this (it's ambiguous with a cast
    // operand) so the surrounding func-decl / ctor-decl rules opt
    // in via this helper when their context already disambiguates.
    if (pg->children.size() == 1
        && is_type_kind(pg->children[0]->kind)) return true;
    return false;
}

// #713 — the "vexing parse" silhouette a SINGLE-parameter function
// declarator collapses into when the parameter type is a bare name:
// `void f(Node& root);` reaches the declaration rules as
// `[Type, Name, ParenExpr(BinaryOp(&, NameRef Node, NameRef root))]`,
// because `reference-type` / `pointer-type` cannot tell `Node & root`
// from a bitwise-AND without a comma to their right. `func-param-rescue`
// decodes the shape back into a ParamList; this predicate names it so
// the higher-priority `var-decl` — which would otherwise claim the
// ParenExpr as a direct-initialiser and turn the declaration into a
// variable — can defer to the rescue. [dcl.ambig.res] agrees with the
// deferral: what can be a declaration IS a declaration.
//
// The predicate comes in two layers because the SAME mis-fold reaches
// the declaration rules inside more than one container: a ParenExpr for
// the plain declarator, and an ArgList when `func-call` got to the head
// first (#1007 — an out-of-line ctor has no return type to outrank it).
// `is_vexing_param_binop` names the shared core.
inline bool is_vexing_param_binop(const Node* inner) {
    if (!inner || inner->kind != NodeKind::BinaryOp) return false;
    if (inner->punct_id != PunctuatorId::Amp
        && inner->punct_id != PunctuatorId::Star
        && inner->punct_id != PunctuatorId::LogicalAnd) return false;
    if (inner->children.size() != 2) return false;
    if (!inner->children[0] || !inner->children[1]) return false;
    if (!is_type_kind(inner->children[0]->kind)) return false;
    return inner->children[1]->kind == NodeKind::NameRef;
}

inline bool is_vexing_param_paren_expr(const Node* pe) {
    if (!pe || pe->kind != NodeKind::ParenExpr) return false;
    if (pe->children.size() != 1 || !pe->children[0]) return false;
    return is_vexing_param_binop(pe->children[0].get());
}

// Decode a `is_vexing_param_binop` node back into the one-parameter
// `ParamList(ParamDecl(Reference|PointerType(X), y))` it was spelled as.
// The `&&` form MUST stamp `punct_id` on the ReferenceType — an
// unstamped node is undefined, not defaulted (the two consumers read
// it opposite ways), and template deduction's forwarding-reference case
// keys on it.
inline NodePtr make_vexing_param_list(const Node& binop) {
    const Node& lhs = *binop.children[0];
    const Node& rhs = *binop.children[1];
    const NodeKind wrap_kind = (binop.punct_id == PunctuatorId::Star)
        ? NodeKind::PointerType
        : NodeKind::ReferenceType;
    auto wrap = fresh(wrap_kind, lhs, lhs);
    if (wrap_kind == NodeKind::ReferenceType) wrap->punct_id = binop.punct_id;   // `&` or `&&`; a pointer has none
    wrap->children.push_back(deep_copy(lhs));

    auto pd = fresh(NodeKind::ParamDecl, lhs, rhs);
    pd->children.push_back(std::move(wrap));
    pd->children.push_back(deep_copy(rhs));

    auto pl = fresh(NodeKind::ParamList, lhs, rhs);
    pl->children.push_back(std::move(pd));
    return pl;
}

// #947 — the SECOND silhouette a single-parameter declarator collapses
// into, and the reason `is_vexing_param_paren_expr` above is not enough
// on its own: a named reference/pointer-to-array parameter
// `int f(int (&a)[3]);` arrives as
//   `ParenExpr(SubscriptExpr(CallExpr(T, ArgList(UnaryOp &|*(a))), N))`
// because `T(&a)` reads as a call and `[N]` as a subscript. This names
// exactly the shape `FuncParamRescueRule`'s CB-56 branch already knows
// how to decode, so `var-decl` can defer to it the same way #713 has it
// defer for `void f(Node& root);`. Without the deferral the declaration
// froze into a variable — harmless at namespace scope (the definition
// re-parses), fatal in a class body, where the member function became a
// data member and the out-of-line definition bound to nothing.
inline bool is_array_declarator_paren_expr(const Node* pe) {
    if (!pe || pe->kind != NodeKind::ParenExpr) return false;
    if (pe->children.size() != 1 || !pe->children[0]) return false;
    const Node* sub = pe->children[0].get();
    // #849's default-argument wrapper: `int f(int (*a)[3] = &arr);`
    // reaches the rescue as `BinaryOp(=, SubscriptExpr, Init)`, and the
    // rescue peels it — so the deferral has to see through it too.
    if (sub->kind == NodeKind::BinaryOp
        && sub->punct_id == PunctuatorId::Assign
        && sub->children.size() == 2
        && sub->children[0] && sub->children[1]
        && is_expr_kind(sub->children[1]->kind)) {
        sub = sub->children[0].get();
    }
    if (!sub || sub->kind != NodeKind::SubscriptExpr) return false;
    if (sub->children.size() != 2 || !sub->children[0] || !sub->children[1]) {
        return false;
    }
    const Node& size_n = *sub->children[1];
    if (size_n.kind != NodeKind::NameRef
        && size_n.kind != NodeKind::IntegerLit) return false;
    const Node& call = *sub->children[0];
    if (call.kind != NodeKind::CallExpr || call.children.size() != 2) {
        return false;
    }
    if (!call.children[0] || !call.children[1]) return false;
    if (!is_type_kind(call.children[0]->kind)) return false;
    const Node& arglist = *call.children[1];
    if (arglist.kind != NodeKind::ArgList || arglist.children.size() != 1) {
        return false;
    }
    const Node* u = arglist.children[0].get();
    if (!u || u->kind != NodeKind::UnaryOp) return false;
    if (u->punct_id != PunctuatorId::Amp
        && u->punct_id != PunctuatorId::Star) return false;
    return u->children.size() == 1 && u->children[0]
        && u->children[0]->kind == NodeKind::NameRef;
}

// #3221 — `V& (g)(V& a) {…}` / `V* (h)(int);`: a declaration at namespace or
// class scope, where no expression statement can stand, with its name in
// parentheses before the parameter clause. `i` is the type's slot, the `&` /
// `*` follows it.
inline bool grouped_function_name_follows(const Node& p, std::size_t i) {
    if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) {
        return false;
    }
    const Node* prev = i > 0 ? peek(p, i, -1) : nullptr;
    const bool after_member = is_kw(prev, KeywordId::Virtual)
        || is_kw(prev, KeywordId::Friend)
        || (prev && (prev->kind == NodeKind::AccessSpec
                     || prev->kind == NodeKind::CtorDecl
                     || prev->kind == NodeKind::CtorDef));
    if (!after_member && !left_is_declaration_boundary(prev)) return false;
    const Node* name = peek(p, i, 2);
    const Node* params = peek(p, i, 3);
    if (!name || !params
        || (name->kind != NodeKind::ParenGroup
            && name->kind != NodeKind::ParenExpr)
        || (params->kind != NodeKind::ParenGroup
            && params->kind != NodeKind::ParenExpr)) return false;
    const Node* sole = nullptr;
    for (const auto& c : name->children) {
        if (!c) continue;
        if (sole) return false;
        sole = c.get();
    }
    if (sole && sole->kind == NodeKind::QualifiedName) {   // `V& (V::add)(int k) { … }`, not the object `V& (V::one)(v);`
        const Node* const behind = peek(p, i, 4);
        return behind && (behind->kind == NodeKind::Block || is_kw(behind, KeywordId::Const) || is_kw(behind, KeywordId::Noexcept));
    }
    return sole && sole->kind == NodeKind::NameRef;
}

// #968 — the THIRD one: the unnamed parameter of function type in
// `int h(void (T));` reads as the functional cast `void(T)`,
// `ParenExpr(CallExpr(BuiltinType, ArgList(T)))`. Only the position proves
// the parameter: a class member has no parenthesised initializer and a
// variable no body. Elsewhere scope_builder asks lookup about `T`
// (`reread_cast_as_function_parameter`).
inline bool is_function_param_call(const Node* call) {
    if (!call || call->kind != NodeKind::CallExpr
        || call->children.size() != 2
        || !call->children[0] || !call->children[1]
        || !(call->children[0]->kind == NodeKind::BuiltinType
             || call->children[0]->kind == NodeKind::NameRef
             || call->children[0]->kind == NodeKind::QualifiedName
             || call->children[0]->kind == NodeKind::TemplateId)
        || call->children[1]->kind != NodeKind::ArgList
        || call->children[1]->children.size() != 1) return false;
    const Node* t = call->children[1]->children[0].get();
    while (t && t->kind == NodeKind::SubscriptExpr && t->children.size() == 2) t = t->children[0].get();   // `int(T[3])`
    return t && (t->kind == NodeKind::NameRef
                 || t->kind == NodeKind::QualifiedName
                 || t->kind == NodeKind::TemplateId);
}

inline bool is_function_param_paren_expr(const Node* pe) {
    return pe && pe->kind == NodeKind::ParenExpr && pe->children.size() == 1
        && is_function_param_call(pe->children[0].get());
}

// The parameter such a call spells, as a pointer to function ([dcl.fct]/5).
// `int(x)` with `x` not a type is a parenthesised parameter NAME
// ([dcl.ambig.res]/3); only lookup knows, so `parser_rescue`
// (`rescue_parenthesized_param_name`) turns that one back.
inline NodePtr take_type_id(NodePtr e);
inline NodePtr make_function_param_decl(const Node& result, const Node& of) {
    auto own = fresh(NodeKind::ParamList, of, of);
    auto one = fresh(NodeKind::ParamDecl, of, of);
    one->children.push_back(take_type_id(deep_copy(of)));
    own->children.push_back(std::move(one));
    auto fn = fresh(NodeKind::FunctionType, result, of);
    fn->children.push_back(deep_copy(result));
    fn->children.push_back(std::move(own));
    auto ptr = fresh(NodeKind::PointerType, result, of);
    ptr->children.push_back(std::move(fn));
    auto pd = fresh(NodeKind::ParamDecl, result, of);
    pd->children.push_back(std::move(ptr));
    return pd;
}

inline NodePtr make_function_param_decl(const Node& call) {
    NodePtr pd = make_function_param_decl(*call.children[0], *call.children[1]->children[0]);
    pd->end_loc = pd->children[0]->end_loc = pd->children[0]->children[0]->end_loc = call.end_loc;
    return pd;
}

// `void(typename A::t(), int)`: a list may arrive as one comma expression.
inline void collect_comma_operands(const Node* e, std::vector<const Node*>& out) {
    if (!e || e->kind != NodeKind::CommaExpr) return out.push_back(e);
    for (const auto& c : e->children) collect_comma_operands(c.get(), out);
}

// A type-id that an expression rule folded first ([dcl.name]): `int()` and
// `void(S(S), int)` are functional casts by their shape, `T[2]` is a
// subscript. A caller that has proved a type-id position asks this and
// rebuilds the type with `take_type_id`.
inline bool reads_as_type_id(const Node* e) {
    if (!e) return false;
    if (is_type_kind(e->kind)) return true;
    if (e->kind == NodeKind::SubscriptExpr) {
        return !e->children.empty() && e->children.size() <= 2 && reads_as_type_id(e->children[0].get())
            && (e->children.size() == 1 || (e->children[1] && is_expr_kind(e->children[1]->kind)));
    }
    if (e->kind != NodeKind::CallExpr || e->children.size() != 2 || !e->children[0] || !e->children[1]
        || !is_type_kind(e->children[0]->kind) || e->children[0]->kind == NodeKind::PackExpansion
        || (e->children[0]->kind == NodeKind::NameRef && is_intrinsic_callee_name(e->children[0]->text))
        || e->children[1]->kind != NodeKind::ArgList)
        return false;
    std::vector<const Node*> operands;
    for (const auto& a : e->children[1]->children) collect_comma_operands(a.get(), operands);
    for (const Node* a : operands)
        if (!reads_as_type_id(a)) return false;
    return true;
}

// `S& ()`, `int* (char, long)`, `S* p(int)` as an element of a parameter list: `t`,
// at `i`, and the ptr-operator behind it are the return type of a function type.
// A product or a bit-and has no operand `()`, nor one that is a type or a list
// of types.
inline bool ptr_operator_in_function_type(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::ParenGroup) return false;
    const Node* group = peek(p, i, 2);
    const int name = group && group->kind == NodeKind::NameRef ? 1 : 0;
    if (name) group = peek(p, i, 3);
    if (!group || group->kind != NodeKind::ParenGroup || group->children.size() > 1) return false;
    if (group->children.empty() && name) return false;   // `a * f()`
    if (group->children.size() == 1) {
        const Node* only = group->children[0].get();
        // `int* (p)`, `const S& (p)` (#3391): a parameter whichever way it is meant,
        // since no value stands before the operator. `parser_rescue` asks whether
        // `p` is a type, as it does for `int (p)`.
        const Node* of = peek(p, i, 0);
        const bool one_name = only && only->kind == NodeKind::NameRef && !name && of
            && (of->kind == NodeKind::BuiltinType || of->kind == NodeKind::QualifiedType
                || of->kind == NodeKind::PointerType);
        if (!only || (only->kind != NodeKind::ParamList && only->kind != NodeKind::BuiltinType && !one_name
                      && (!is_type_kind(only->kind) || is_expr_kind(only->kind))))
            return false;
    }
    const Node* before = peek_prev_alive(p, i);
    const Node* after = peek(p, i, 3 + name);
    return (!before || is_punct(before, PunctuatorId::Comma)) && (!after || is_punct(after, PunctuatorId::Comma));
}

inline NodePtr take_type_id(NodePtr e) {
    if (e->kind == NodeKind::SubscriptExpr) {
        auto arr = fresh(NodeKind::ArrayType, *e, *e);
        NodePtr of = take_type_id(std::move(e->children[0]));
        // `T[2][3]`: the chain nests to the left, the array type to the right.
        Node* inner = of.get();
        while (inner->kind == NodeKind::ArrayType && inner->children[0]->kind == NodeKind::ArrayType)
            inner = inner->children[0].get();
        const bool nested = inner->kind == NodeKind::ArrayType;
        arr->children.push_back(nested ? std::move(inner->children[0]) : std::move(of));
        if (e->children.size() == 2) arr->children.push_back(std::move(e->children[1]));
        if (!nested) return arr;
        inner->children[0] = std::move(arr);
        return of;
    }
    if (e->kind != NodeKind::CallExpr) return e;
    auto fn = fresh(NodeKind::FunctionType, *e, *e);
    fn->children.push_back(std::move(e->children[0]));
    auto pl = fresh(NodeKind::ParamList, *e->children[1], *e->children[1]);
    std::vector<const Node*> operands;
    for (const auto& a : e->children[1]->children) collect_comma_operands(a.get(), operands);
    for (const Node* a : operands) {
        auto pd = fresh(NodeKind::ParamDecl, *a, *a);
        pd->children.push_back(take_type_id(deep_copy(*a)));
        pl->children.push_back(std::move(pd));
    }
    fn->children.push_back(std::move(pl));
    return fn;
}

// `K[3]`, `n::K[2][3]`, `V<int>[3] = nullptr`: an unnamed parameter, an array of a named type,
// reads as a subscript. The caller has to prove from the place that it is one, otherwise
// the scope builder asks lookup about the name (`reread_cast_as_function_parameter`).
inline bool reads_as_unnamed_array(const Node* e) {
    if (e && e->kind == NodeKind::BinaryOp && e->punct_id == PunctuatorId::Assign && e->children.size() == 2)
        e = e->children[0].get();
    if (!e || e->kind != NodeKind::SubscriptExpr || !reads_as_type_id(e)) return false;
    while (e->kind == NodeKind::SubscriptExpr) e = e->children[0].get();
    return e->kind == NodeKind::NameRef || e->kind == NodeKind::QualifiedName || e->kind == NodeKind::TemplateId;
}

inline bool is_unnamed_array_paren_expr(const Node* pe) {
    return pe && pe->kind == NodeKind::ParenExpr && pe->children.size() == 1
        && reads_as_unnamed_array(pe->children[0].get());
}

// Is the `k`-th child an array of a named type and a whole entry of the list?
inline bool is_array_slot(const Node& group, std::size_t k) {
    const Node* const before = k == 0 ? nullptr : peek(group, k, -1);
    const Node* const after = peek(group, k, 1);
    return reads_as_unnamed_array(group.children[k].get()) && (!before || is_punct(before, PunctuatorId::Comma))
        && (!after || is_punct(after, PunctuatorId::Comma));
}

// `int (K, int)`, a whole entry of the list, too? `int (x)` may be a parameter `x`: `make_function_param_decl`.
inline bool is_function_type_slot(const Node& group, std::size_t k) {
    const Node* const before = k == 0 ? nullptr : peek(group, k, -1);
    const Node* const after = peek(group, k, 1);
    const Node* const call = group.children[k].get();
    return call && call->kind == NodeKind::CallExpr && reads_as_type_id(call) && (!before || is_punct(before, PunctuatorId::Comma))
        && (!after || is_punct(after, PunctuatorId::Comma));
}

inline NodePtr take_unnamed_array_param(NodePtr e) {
    auto pd = fresh(NodeKind::ParamDecl, *e, *e);
    NodePtr init;
    if (e->kind == NodeKind::BinaryOp) {
        init = std::move(e->children[1]);
        NodePtr type = std::move(e->children[0]);
        e = std::move(type);
    }
    pd->children.push_back(take_type_id(std::move(e)));
    if (init) {
        // The place of the name stays, as `param-list` keeps it.
        auto stub = std::make_unique<Node>();
        stub->kind = NodeKind::NameRef;
        stub->start_loc = pd->start_loc;
        stub->end_loc = pd->end_loc;
        pd->children.push_back(std::move(stub));
        pd->children.push_back(std::move(init));
    }
    return pd;
}

// `int`, `const char*`: the `...` behind such a parameter is a C ellipsis ([dcl.fct]/4).
inline bool names_no_pack(const Node* type) {
    while (type && !type->children.empty()
           && (type->kind == NodeKind::PackExpansion || type->kind == NodeKind::PointerType
               || type->kind == NodeKind::ReferenceType || type->kind == NodeKind::QualifiedType))
        type = type->children[0].get();
    return type && type->kind == NodeKind::BuiltinType && type->keyword_id != KeywordId::Auto;
}

// Build a ParamList from a ParenGroup that the call-side has confirmed
// to be in a function-head context. Handles the three shapes accepted
// by `is_func_param_paren`:
//   - empty ParenGroup     → empty ParamList
//   - one ParamList child  → consume that ParamList
//   - one Type-shape child → synthesise a ParamList of one unnamed
//                            ParamDecl
// …plus one shape that `is_func_param_paren` deliberately does NOT
// accept but the two ungated function-pointer declarator callers
// (func-pointer-decl / -type / -param, and the template-head fn-ptr
// non-type parameter slot) do reach — see the ArgList branch below.
inline NodePtr take_param_list_from(Node& pg_node) {
    auto pl = fresh(NodeKind::ParamList, pg_node, pg_node);
    if (pg_node.children.empty()) return pl;
    auto& only = pg_node.children[0];
    // [dcl.fct]/4: a sole unnamed unqualified void means no parameters.
    // This commit point already proved a function head, so `(void)x`
    // remains a cast and named/cv-qualified void is not erased (#2214).
    const Node* void_type = only.get();
    if ((void_type->kind == NodeKind::ParamList || void_type->kind == NodeKind::ArgList)
        && void_type->children.size() == 1 && void_type->children[0])
        void_type = void_type->children[0].get();
    if (void_type->kind == NodeKind::ParamDecl && void_type->children.size() == 1
        && void_type->children[0] && !void_type->is_pack)
        void_type = void_type->children[0].get();
    if (pg_node.children.size() == 1 && void_type->kind == NodeKind::BuiltinType
        && void_type->keyword_id == KeywordId::Void && !void_type->type_modifiers)
        return pl;
    if (only->kind == NodeKind::ParamList) return std::move(only);
    // A bare `(...)` the `param-list` rule has not folded yet — the
    // SKELETON composer runs the abstract function-declarator rules
    // before any `param-list` pass. Build the SAME shape `param-list`
    // builds for it (ParamList{VariadicEllipsis}); dropping the
    // punctuator made `int (*)(...)` the zero-parameter
    // `int (*)()`, while the named `int (*f)(...)` kept it.
    if (is_punct(only.get(), PunctuatorId::Ellipsis)) {
        bool alone = true;
        for (std::size_t k = 1; k < pg_node.children.size(); ++k) {
            if (pg_node.children[k]) { alone = false; break; }
        }
        if (alone) {
            pl->children.push_back(
                fresh(NodeKind::VariadicEllipsis, *only, *only));
            return pl;
        }
    }
    // #519 — an all-unnamed param list whose FIRST type is a bare
    // NameRef (`int (*F)(MyC, int)`) folds into an ArgList, not a
    // ParamList: `arg-list` accepts type-shaped elements too and wins
    // on priority, and the declarator's trailing `(` carries no
    // `is_pack` param-list hint (its left sibling is the `(*F)`
    // ParenExpr, which none of close_frame's silhouettes match). The
    // callers above are the only ones that can reach this shape —
    // every other caller gates on `is_func_param_paren`, which
    // rejects an ArgList child — and dropping it silently synthesised
    // a ZERO-parameter FunctionType, losing the arity of the whole
    // list. Rebuild the parameters from the ArgList when every
    // element is type-shaped; a non-type element means the group
    // really is an expression list, so leave it alone.
    if (only->kind == NodeKind::ArgList && !only->children.empty()) {
        bool all_types = true;
        for (const auto& a : only->children) {
            if (!reads_as_type_id(a.get())) { all_types = false; break; }
        }
        if (all_types) {
            for (auto& a : only->children) {
                auto pd = fresh(NodeKind::ParamDecl, *a, *a);
                pd->children.push_back(take_type_id(std::move(a)));
                pl->children.push_back(std::move(pd));
            }
            return pl;
        }
    }
    // #2822 — a sole NAMED pointer / reference parameter whose type is a
    // bare name, `int (*f)(N* n)` / `(N& n)` / `(N&& n)`: with no comma
    // to its right `pointer-type` / `reference-type` cannot tell it from
    // a product, so the group holds `BinaryOp(*|&|&&, N, n)` (raw, or
    // lifted to a ParenExpr) — the #713 vexing-parse silhouette. The
    // caller has already proved a function declarator, so decode it the
    // way `func-param-rescue` does; falling through built a ZERO-
    // parameter FunctionType (`wrong number of arguments`).
    if (pg_node.children.size() == 1 && is_vexing_param_binop(only.get())) {
        return make_vexing_param_list(*only);
    }
    // `template <int (*...F)(int a, long)>`: the list is still its tokens, `int`, `a`, `,`, `long`.
    if (pg_node.children.size() > 1) {
        std::vector<std::vector<NodePtr*>> parts(1);
        for (NodePtr& c : pg_node.children) {
            if (!c) continue;
            if (is_punct(c.get(), PunctuatorId::Comma)) parts.emplace_back();
            else parts.back().push_back(&c);
        }
        const auto ellipsis = [&](const std::vector<NodePtr*>& part) {
            return &part == &parts.back() && part.size() == 1 && is_punct(part[0]->get(), PunctuatorId::Ellipsis); };
        if (std::all_of(parts.begin(), parts.end(), [&](const std::vector<NodePtr*>& part) {
                return ellipsis(part) || (!part.empty() && part.size() <= 2 && reads_as_type_id(part[0]->get())
                                          && (part.size() == 1 || (*part[1])->kind == NodeKind::NameRef)); })) {
            for (const std::vector<NodePtr*>& part : parts) {
                Node& last = **part.back();
                if (ellipsis(part)) { pl->children.push_back(fresh(NodeKind::VariadicEllipsis, last, last)); continue; }
                auto pd = fresh(NodeKind::ParamDecl, **part[0], last);
                const bool variadic = &part == &parts.back() && part.size() == 1 && last.kind == NodeKind::PackExpansion
                    && names_no_pack(&last);   // `char...`
                pd->children.push_back(variadic ? std::move(last.children[0]) : take_type_id(std::move(*part[0])));
                if (part.size() == 2) pd->children.push_back(std::move(*part[1]));
                pl->children.push_back(std::move(pd));
                if (variadic) pl->children.push_back(fresh(NodeKind::VariadicEllipsis, last, last));
            }
            return pl;
        }
    }
    if (reads_as_type_id(only.get())) {
        auto pd = fresh(NodeKind::ParamDecl, *only, *only);
        const bool variadic = only->kind == NodeKind::PackExpansion && names_no_pack(only.get());
        pd->children.push_back(variadic ? std::move(only->children[0]) : take_type_id(std::move(only)));
        pl->children.push_back(std::move(pd));
        if (variadic) pl->children.push_back(fresh(NodeKind::VariadicEllipsis, pg_node, pg_node));
    } else if ((only->kind == NodeKind::NameRef
                 || only->kind == NodeKind::QualifiedName)
               && pg_node.kind == NodeKind::ParenExpr) {
        // CB-183.a/b — ParenExpr-wrapped NameRef as a single-unnamed
        // parameter (e.g. `Cls(nullptr_t)`). is_func_param_paren
        // accepted this shape; synthesize a ParamDecl just like the
        // type-kind branch above.
        auto pd = fresh(NodeKind::ParamDecl, *only, *only);
        pd->children.push_back(std::move(only));
        pl->children.push_back(std::move(pd));
    }
    return pl;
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
    // Walk past tombstones from prior firings (e.g. reference-type
    // collapses `Type &` into a single slot, leaving a `&` tombstone
    // right before the function name). Without skipping, the lookup
    // returns null and the caller wrongly thinks i is at the start.
    const Node* prev = peek_prev_alive(p, i);
    if (!prev) return true;
    if (is_type_kind(prev->kind)) {
        // #2010 — a type-kind left sibling that is the last term of a
        // template head's requires-clause (`template<class U> requires
        // C<U> S(U)`) ends the clause, not an ongoing decl-specifier:
        // the name after it starts the member.
        const std::size_t prev_idx = index_alive_offset(p, i, -1);
        return prev_idx != static_cast<std::size_t>(-1)
            && ends_requires_clause(p, prev_idx);
    }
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

// #655 / #1794 — the punctuators that, immediately before an `operator`
// keyword, pin it as a CALLEE in an expression: no declarator can follow
// them. `=` `,` `;` `==` `!=` `!` (#655), and the binary / compound
// operators an operand of which the explicit call can be
// (`a + operator[](2)`, `c ? operator()(1) : 0`, `r += operator()(x)`).
// Deliberately NOT here: `*` `&` `&&` (a declarator's ptr-operators and a
// return type's), `<` `>` `>>` (a template-argument list around a type),
// `::` (a qualifier — judged by what precedes it) and `:` (an access
// specifier or a label opens a member declaration: `public: operator
// bool()`). Shared by close_frame's argument-group pin (parser.cpp
// `operator_kw_is_expression_pinned`) and the operator-name rule's
// `explicit_call_pin`, which must agree.
inline bool punct_pins_operator_call(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Assign:
        case PunctuatorId::Comma:
        case PunctuatorId::Semicolon:
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
        case PunctuatorId::LogicalNot:
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::Caret:
        case PunctuatorId::Pipe:
        case PunctuatorId::LogicalOr:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship:
        case PunctuatorId::LeftShift:
        case PunctuatorId::LessOperator:
        case PunctuatorId::GreaterOperator:
        case PunctuatorId::RightShiftOperator:
        case PunctuatorId::Question:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign:
            return true;
        default:
            return false;
    }
}

// `static constexpr unsigned m = ~one();`, `int n = a * ~f(4);`,
// `int b : ~f(-5);`: the `~` at `i` follows an operator, so it is the
// complement and names no destructor.
inline bool tilde_is_complement(const Node& p, std::size_t i) {
    const Node* before = peek_prev_alive(p, i);
    if (!before || before->kind != NodeKind::TokenPunct) return false;
    switch (before->punct_id) {
        case PunctuatorId::Semicolon: return false;
        case PunctuatorId::Star:
        case PunctuatorId::Amp:
        case PunctuatorId::LogicalAnd: return true;
        case PunctuatorId::Colon: {   // `public: ~S();`
            const Node* access = peek(p, i, -2);
            return !is_kw(access, KeywordId::Public) && !is_kw(access, KeywordId::Protected)
                && !is_kw(access, KeywordId::Private);
        }
        default: return punct_pins_operator_call(before->punct_id);
    }
}

// #3058 — the punctuators that pin an `operator` keyword as a CALLEE
// only inside an EXPRESSION frame: a function or lambda body, or a
// paren / bracket group, where no operator declarator can stand.
// `*` `&` `&&` (binary or unary: `t * operator()(1)`, `x < y &&
// operator<(x, y)`), `<` `>` `>>` (`t < operator()(20)`), `~` and
// `:` (a conditional's second arm, a label, a case). At namespace or
// class scope the first six end a return type (`T& operator=(…)`,
// `V<int> operator+(…)`) and `:` an access specifier, which is why
// `punct_pins_operator_call` above leaves them out. Only prefold knows
// the frame: close_frame's `operator_kw_is_expression_pinned` applies
// this set outside a declaration scope and leaves the call's argument
// group UNMARKED, and the operator-name rule reads that verdict back
// through `expression_frame_call_pin` below, so the two sites cannot
// disagree.
inline bool punct_pins_operator_call_in_expression_frame(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Star:
        case PunctuatorId::Amp:
        case PunctuatorId::LogicalAnd:
        case PunctuatorId::Less:
        case PunctuatorId::Greater:
        case PunctuatorId::RightShift:
        case PunctuatorId::Tilde:
        case PunctuatorId::Colon:
            return true;
        default:
            return false;
    }
}

// The NameRef spelling of a punctuator operator (`"operator+"`, …).
// Shared by member-access (#622, `obj.operator@(args)`) and
// operator-name (#655, free `operator@(args)`): scope-builder registers
// operator functions under this STRING key and the resolver / IR call
// paths key on a NameRef's `text`, so both sites hand downstream the
// NameRef it already resolves. Static literals — the string_view
// outlives the AST.
inline std::string_view spell_operator_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Plus:             return "operator+";
        case PunctuatorId::Minus:            return "operator-";
        case PunctuatorId::Star:             return "operator*";
        case PunctuatorId::Slash:            return "operator/";
        case PunctuatorId::Percent:          return "operator%";
        case PunctuatorId::Amp:              return "operator&";
        case PunctuatorId::Pipe:             return "operator|";
        case PunctuatorId::Caret:            return "operator^";
        case PunctuatorId::Tilde:            return "operator~";
        case PunctuatorId::LogicalNot:       return "operator!";
        case PunctuatorId::Assign:           return "operator=";
        case PunctuatorId::Less:             return "operator<";
        case PunctuatorId::Greater:          return "operator>";
        case PunctuatorId::Equal:            return "operator==";
        case PunctuatorId::NotEqual:         return "operator!=";
        case PunctuatorId::LessEqual:        return "operator<=";
        case PunctuatorId::GreaterEqual:     return "operator>=";
        case PunctuatorId::Spaceship:        return "operator<=>";
        case PunctuatorId::LogicalAnd:       return "operator&&";
        case PunctuatorId::LogicalOr:        return "operator||";
        case PunctuatorId::LeftShift:        return "operator<<";
        case PunctuatorId::RightShift:       return "operator>>";
        case PunctuatorId::PlusAssign:       return "operator+=";
        case PunctuatorId::MinusAssign:      return "operator-=";
        case PunctuatorId::StarAssign:       return "operator*=";
        case PunctuatorId::SlashAssign:      return "operator/=";
        case PunctuatorId::PercentAssign:    return "operator%=";
        case PunctuatorId::AmpAssign:        return "operator&=";
        case PunctuatorId::PipeAssign:       return "operator|=";
        case PunctuatorId::CaretAssign:      return "operator^=";
        case PunctuatorId::LeftShiftAssign:  return "operator<<=";
        case PunctuatorId::RightShiftAssign: return "operator>>=";
        case PunctuatorId::PlusPlus:         return "operator++";
        case PunctuatorId::MinusMinus:       return "operator--";
        case PunctuatorId::Arrow:            return "operator->";
        case PunctuatorId::ArrowStar:        return "operator->*";
        case PunctuatorId::Comma:            return "operator,";
        case PunctuatorId::LeftParen:        return "operator()";
        case PunctuatorId::LeftBracket:      return "operator[]";
        default:                             return {};
    }
}

// The NameRef spelling of a folded OperatorName that names an
// operator FUNCTION by a punctuator or `new` / `delete` (array forms
// keep their `[]`: `"operator delete[]"`, the key scope-builder's
// `simple_operator_name_text` files them under). Empty for a
// conversion-function-id (its target rides as the node's child) and a
// literal operator, whose keys are composite.
inline std::string_view spell_operator_function_id(const Node& op) {
    if (op.kind != NodeKind::OperatorName) return {};
    if (op.keyword_id == KeywordId::New)
        return op.punct_id == PunctuatorId::LeftBracket ? "operator new[]"
                                                        : "operator new";
    if (op.keyword_id == KeywordId::Delete)
        return op.punct_id == PunctuatorId::LeftBracket ? "operator delete[]"
                                                        : "operator delete";
    if (op.keyword_id != KeywordId::Invalid || !op.children.empty()
        || !op.ud_suffix.empty()) return {};
    return spell_operator_punct(op.punct_id);
}

// #655 — a LEFT PIN for an explicit call of a free operator function:
// only anchors that cannot open a declarator convert — `=` `,` `;` `==`
// `!=` `!` `return`, or the head position of an argument/init slot.
// #2300 T7d-2b review r1 B2 — a `::` in front (`::operator new(n)`)
// is pinned by what precedes the `::`: a nested-name-specifier's `::`
// follows a name, never one of these anchors.
inline bool explicit_call_pin(const Node& p, std::size_t i, int back = 1) {
    const Node* prev = peek(p, i, -back);
    if (!prev)
        return p.kind == NodeKind::ParenGroup || p.kind == NodeKind::ParenExpr
            || p.kind == NodeKind::ArgList || p.kind == NodeKind::InitList
            || p.kind == NodeKind::Block || p.kind == NodeKind::BracketGroup;
    if (prev->kind == NodeKind::TokenPunct) {
        if (punct_pins_operator_call(prev->punct_id)) return true;
        switch (prev->punct_id) {
            case PunctuatorId::ScopeResolution:
                return back == 1 && explicit_call_pin(p, i, 2);
            default:
                return false;
        }
    }
    // A statement's head inside a block: the statement before it is
    // already folded (`void* v = ::operator new(8); ::operator delete(v);`).
    if (p.kind == NodeKind::Block && is_substatement(prev)) return true;
    // A substatement's head: after `else` / `do`, or after the closing
    // paren of an `if` / `while` / `for` / `switch` header
    // (`if constexpr (c) ::operator delete(p); else ::operator delete(p, n);`).
    if (is_kw(prev, KeywordId::Else) || is_kw(prev, KeywordId::Do)) return true;
    if (prev->kind == NodeKind::ParenGroup) {
        const Node* kw = peek(p, i, -back - 1);
        if (is_kw(kw, KeywordId::Constexpr) || is_kw(kw, KeywordId::Consteval))
            kw = peek(p, i, -back - 2);
        if (is_kw(kw, KeywordId::If) || is_kw(kw, KeywordId::While)
            || is_kw(kw, KeywordId::For) || is_kw(kw, KeywordId::Switch))
            return true;
        // The type of a cast: `= (int*)::operator new(4)`.
        return explicit_call_pin(p, i, back + 1);
    }
    return is_kw(prev, KeywordId::Return) || is_kw(prev, KeywordId::CoReturn);
}

// #3058 — the rule-side half of `punct_pins_operator_call_in_expression_frame`:
// an `operator` keyword after one of those punctuators is a callee when
// prefold left its call group `tail` UNMARKED. close_frame marks the
// parameter group of every operator declarator at a declaration scope
// (`is_pack`), so an unmarked group there means prefold judged the
// keyword's frame an expression frame and pinned it.
inline bool expression_frame_call_pin(const Node& p, std::size_t i,
                                      const Node* tail) {
    const Node* prev = peek(p, i, -1);
    // `b ? f : ::operator new(n)`: what precedes the global qualifier decides, as in close_frame.
    // The `>` before a `::` ends a template-id that qualifies the name, `q.P<int>::operator int()`.
    if (is_punct(prev, PunctuatorId::ScopeResolution)) {
        prev = peek(p, i, -2);
        if (is_punct(prev, PunctuatorId::Greater) || is_punct(prev, PunctuatorId::RightShift)) return false;
    }
    if (!prev || prev->kind != NodeKind::TokenPunct
        || !punct_pins_operator_call_in_expression_frame(prev->punct_id))
        return false;
    return tail && tail->kind == NodeKind::ParenGroup && !tail->is_pack;
}

// [dcl.spec]/[dcl.stc] #1828 — in `static struct { … } v;` /
// `static const enum { A } e;` the storage-class, cv and constexpr
// specifiers written BEFORE a class- / enum-specifier belong to the
// DECLARATION, i.e. to its init-declarators, not to the type. The
// class-decl and enum-decl rules fold only the specifier and hand the
// type name back as `trailing` (#566 / #584), so without this the
// leading `static` wrapped the ClassDecl (or stayed a loose token) and
// the VarDecl that follows lost it: under `--program` two TUs' TU-local
// `sv` became ONE object (or a "redefinition"). This MOVES the run of
// such keywords immediately before `p.children[i]` (the class-key /
// `enum`) out of the parent — tombstoning their slots — and returns
// them in source order, to be spliced back in front of the trailing
// type name so the rest reads `static const T v;`. One-sided: only a
// run that starts a declaration (preceded by nothing, `;`, `{`, `}`,
// `:` or an already-folded node) moves; `friend`, attributes and
// anything else stop the run and stay where they are.
//
// #2749 — `typedef` moves with the run: it is a decl-specifier of the
// whole declaration ([dcl.typedef]/1), so in `typedef struct { … } S,
// *PS;` EVERY declarator names a type. Left in front of the ClassDecl,
// `typedef-decl`'s `[typedef, ClassDecl, VarDecl]` window claimed only
// the first declarator, and the declarator-list splitters found no
// `typedef` to replay (`clone_leading_decl_modifiers` stops at the
// ClassDecl), so `PS`, `&RS`, `A2[2]` became untyped variables. Moved,
// the rest reads `typedef T S, *PS;` — the #2733 replay path.
inline bool is_declarator_specifier_kw(const Node* n) {
    if (!n || n->kind != NodeKind::TokenKw) return false;
    switch (n->keyword_id) {
        case KeywordId::Static:
        case KeywordId::Extern:
        case KeywordId::ThreadLocal:
        case KeywordId::Const:
        case KeywordId::Volatile:
        case KeywordId::Constexpr:
        case KeywordId::Constinit:
        case KeywordId::Inline:
        case KeywordId::Mutable:
        case KeywordId::Register:
            return true;
        default:
            return false;
    }
}
inline bool is_gnu_attribute_word(const Node* n) {
    return n && (n->kind == NodeKind::TokenId || n->kind == NodeKind::NameRef)
        && (n->text == "__attribute__" || n->text == "__attribute");
}
inline std::vector<NodePtr> take_leading_declarator_specifiers(Node& p,
                                                               std::size_t i) {
    std::vector<std::size_t> idx;
    std::size_t j = i;
    std::size_t boundary = static_cast<std::size_t>(-1);
    while (j > 0) {
        --j;
        const Node* n = p.children[j].get();
        if (!n) continue;  // tombstone
        if (is_declarator_specifier_kw(n) || is_kw(n, KeywordId::Typedef)
            || n->kind == NodeKind::AttributeList || is_raw_attribute_group(n)) {
            idx.push_back(j);
            continue;
        }
        // `alignas(16) struct { … } a, b;`, `__attribute__((aligned(16))) struct { … } a;`
        std::size_t word = j;
        while (word > 0 && !p.children[--word]) {}
        if ((n->kind == NodeKind::ParenExpr || n->kind == NodeKind::ParenGroup) && word != j
            && (is_kw(p.children[word].get(), KeywordId::Alignas) || is_gnu_attribute_word(p.children[word].get()))) {
            idx.push_back(j);
            idx.push_back(word);
            j = word;
            continue;
        }
        boundary = j;
        break;
    }
    if (idx.empty()) return {};
    if (boundary != static_cast<std::size_t>(-1)) {
        const Node* b = p.children[boundary].get();
        const bool raw_token = static_cast<int>(b->kind)
                               <= static_cast<int>(NodeKind::TokenEof);
        const bool ok_punct = b->kind == NodeKind::TokenPunct
            && (b->punct_id == PunctuatorId::Semicolon
                || b->punct_id == PunctuatorId::LeftBrace
                || b->punct_id == PunctuatorId::RightBrace
                || b->punct_id == PunctuatorId::Colon);
        if (raw_token && !ok_punct) return {};
    }
    std::vector<NodePtr> out;
    for (auto it = idx.rbegin(); it != idx.rend(); ++it) {
        out.push_back(std::move(p.children[*it]));
        p.children.erase_tomb(*it);
    }
    return out;
}

// The `(Class::*Name)` declarator slot of a pointer-to-member-FUNCTION.
// Two shapes reach a rule, depending on whether `unary-prefix` has
// already claimed the `* Name` run inside the paren-group:
//
//   raw 4-child:  [Class, ::, *, NameRef]
//   post-unary:   [Class, ::, UnaryOp(*, NameRef)]
//
// Shared by `member-func-pointer-decl` and `member-func-pointer-param`
// (#835) — the declarator is identical in both positions; only the
// terminator and the node they emit differ — and by `multi-decl` and
// `is_parenthesised_declarator` below, which recognise it as a
// declarator of a multi-declarator list (#2646).
inline bool match_member_ptr_declarator(const Node& declarator,
                                        bool* out_unary) {
    if (declarator.kind != NodeKind::ParenGroup) return false;
    const Node* cls = nullptr;
    const Node* sep = nullptr;
    const Node* name_n = nullptr;
    if (declarator.children.size() == 4) {
        cls = declarator.children[0].get();
        sep = declarator.children[1].get();
        if (!is_punct(declarator.children[2].get(), PunctuatorId::Star)) {
            return false;
        }
        name_n = declarator.children[3].get();
        *out_unary = false;
    } else if (declarator.children.size() == 3) {
        cls = declarator.children[0].get();
        sep = declarator.children[1].get();
        const Node* uo = declarator.children[2].get();
        if (!uo || uo->kind != NodeKind::UnaryOp
            || uo->punct_id != PunctuatorId::Star
            || uo->children.size() != 1) return false;
        name_n = uo->children[0].get();
        *out_unary = true;
    } else {
        return false;
    }
    if (!cls || !is_type_kind(cls->kind)) return false;
    if (!is_punct(sep, PunctuatorId::ScopeResolution)) return false;
    return name_n && name_n->kind == NodeKind::NameRef;
}

// The name a declarator declares: `x`, or `S::x` for a member defined
// outside its class or namespace ([dcl.meaning.general]/1).
inline bool is_declarator_name(const Node* n) {
    return n && (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName);
}

// Shared by `multi-decl` and the fn-ptr / array-pointer splitters of
// func_pointer.cpp (#2733), which meet the same folded silhouette
// right after their own comma.
// A declarator past the first comma can reach us ALREADY FOLDED AS AN
// EXPRESSION: `subscript-expr` (178) and `unary-prefix` (210) sit ahead
// of this rule, and when they ran there was no type to the left of
// `*p` / `b[3]` to stop them. So `int a = 1, b[3], *p;` shows up as
// `int a = 1 , SubscriptExpr(b,3) , UnaryOp(*,p)`. Recognise the
// expression silhouette of a declarator: a `*`/`&` unary and/or
// subscript chain bottoming out in a NameRef. #489.
inline bool is_folded_declarator(const Node* d) {
    while (d) {
        if (d->kind == NodeKind::NameRef) return true;
        if (d->kind == NodeKind::UnaryOp
            && (d->punct_id == PunctuatorId::Star
                || d->punct_id == PunctuatorId::Amp)
            && d->children.size() == 1
            && d->children[0]) {
            d = d->children[0].get();
            continue;
        }
        if (d->kind == NodeKind::SubscriptExpr
            && d->children.size() == 2
            && d->children[0] && d->children[1]) {
            d = d->children[0].get();
            continue;
        }
        return false;
    }
    return false;
}

// Turn the expression silhouette back into `Type NameRef`. The
// declarator operator NEAREST the name binds tightest, so it is the
// OUTERMOST type node: `int *p[3]` (array of pointers) folds to
// `UnaryOp(*, SubscriptExpr(p,3))` and must rebuild as
// `ArrayType(PointerType(int), 3)`. Walking the expression from the
// outside in and wrapping `base` at each step produces exactly that
// nesting — and matches `array-type`'s own multi-dimension order
// (`int m[3][4]` -> `ArrayType(ArrayType(int,4),3)`).
//
// Precondition: `is_folded_declarator(decl.get())`.
inline void rebuild_declarator(const Node& base, NodePtr decl,
                        NodePtr& out_type, NodePtr& out_name) {
    std::vector<NodePtr> layers;  // outside-in
    NodePtr cur = std::move(decl);
    while (cur && !is_declarator_name(cur.get())) {
        NodePtr inner = std::move(cur->children[0]);
        layers.push_back(std::move(cur));
        cur = std::move(inner);
    }
    NodePtr type = deep_copy(base);
    for (auto& layer : layers) {
        if (layer->kind == NodeKind::UnaryOp) {
            const NodeKind k = (layer->punct_id == PunctuatorId::Star)
                                   ? NodeKind::PointerType
                                   : NodeKind::ReferenceType;
            auto wrap = fresh(k, *type, *layer);
            if (k == NodeKind::ReferenceType) wrap->punct_id = layer->punct_id;
            wrap->children.push_back(std::move(type));
            type = std::move(wrap);
        } else {
            auto wrap = fresh(NodeKind::ArrayType, *type, *layer);
            wrap->children.push_back(std::move(type));
            wrap->children.push_back(std::move(layer->children[1]));
            type = std::move(wrap);
        }
    }
    out_type = std::move(type);
    out_name = std::move(cur);
}

// Peel the layers a DECLARATOR contributed off an already-folded type,
// so the declarators that follow in the list get the DECLARATION's
// base type. `int *p, q;` reaches this rule as `PointerType(int) p , q`
// — `pointer-type` (93) runs well ahead of us (276) — but the standard
// says `q` is a plain `int`. Same for `int a[2], b;` (`array-type`
// already folded `ArrayType(int,2)`) and `int &r = x, y;`. #489.
//
// #2781 — a cv-qualifier on a POINTER belongs to the declarator too:
// `int *const p, q;` arrives as `QualifiedType(const, PointerType(int))`,
// and `q` is still a plain `int`. Only a QualifiedType wrapping a
// PointerType is peeled — `const int *p` is `PointerType(QualifiedType
// (int))`, whose inner `const` is the decl-specifier's and stays.
// #2806 — the ptr-operator's cv-qualifier-SEQ is the declarator's as a
// whole: `int *const volatile p, q;` arrives as `QualifiedType(volatile,
// QualifiedType(const, PointerType(int)))`, so a QualifiedType is peeled
// when its chain of QualifiedTypes ends at the PointerType.
inline bool qualifies_pointer(const Node* t) {
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t && (t->kind == NodeKind::PointerType
                 || t->kind == NodeKind::MemberPointerType);
}

inline const Node* peel_declarator_layers(const Node* t) {
    while (t && !t->children.empty() && t->children[0]
           && (t->kind == NodeKind::PointerType
               || t->kind == NodeKind::ReferenceType
               || t->kind == NodeKind::ArrayType
               || t->kind == NodeKind::FunctionType
               // #3093 — `int S::*dx, y;`: the `S::*` is the leading
               // declarator's ptr-operator ([dcl.mptr]/1), `y` an int.
               || t->kind == NodeKind::MemberPointerType
               || (t->kind == NodeKind::QualifiedType
                   && qualifies_pointer(t)))) {
        t = t->children[0].get();
    }
    return t;
}

// An init-declarator past the first comma whose expression reading has
// already folded: nothing to its left is a type there, so the expression
// rules run first. Every part of `declarator initializer(opt) ;`
// ([dcl.decl.general]/1) can be inside the one node:
//
//   *p = &q      BinaryOp(=, UnaryOp(*, p), …)
//   *p(&q)       UnaryOp(*, CallExpr(p, ArgList))        #2807
//   &r{q}        UnaryOp(&, CallExpr(r, InitList))
//   (b) = 2      BinaryOp(=, ParenExpr(b), 2)            #2747
//   b[2]{1, 2}   CallExpr(SubscriptExpr(b, 2), InitList)
//   g()          CallExpr(g, ArgList())   — a function declarator
//   … ;          ExprStmt(any of the above)
//
// The call is the declarator's direct initializer: postfix binds tighter
// than a ptr-operator, so it sits below every `*` / `&`. Parentheses
// around a declarator do not alter its type ([dcl.meaning.general]/5).
// `(*p)(x)` is refused — there the call is a function declarator's
// parameter list, the fn-pointer rules' business.
struct LaterDeclarator {
    bool matched = false;
    bool wrapped = false;   // swallowed by expr-stmt, with its `;`
    bool assigned = false;  // carries `= init`
    bool direct = false;    // carries `(init)` / `{init}`
    bool plain = false;     // a bare name and nothing else
    bool qualified = false; // the name is `S::m`
};

inline LaterDeclarator match_later_declarator(const Node* n) {
    LaterDeclarator m;
    if (!n) return m;
    if (n->kind == NodeKind::ExprStmt && n->children.size() == 1
        && n->children[0]) {
        m.wrapped = true;
        n = n->children[0].get();
    }
    if (n->kind == NodeKind::BinaryOp && n->punct_id == PunctuatorId::Assign
        && n->children.size() == 2 && n->children[0] && n->children[1]) {
        m.assigned = true;
        n = n->children[0].get();
    }
    m.plain = !m.wrapped && !m.assigned && is_declarator_name(n);
    bool paren_args = false;
    while (n) {
        switch (n->kind) {
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
                m.matched = true;
                m.qualified = n->kind == NodeKind::QualifiedName;
                return m;
            case NodeKind::ParenExpr:
                if (n->children.size() != 1) return m;
                break;
            case NodeKind::UnaryOp:
                if ((n->punct_id != PunctuatorId::Star
                     && n->punct_id != PunctuatorId::Amp)
                    || n->children.size() != 1 || paren_args) return m;
                break;
            case NodeKind::SubscriptExpr:
                if (n->children.size() != 2 || !n->children[1]
                    || paren_args) return m;
                break;
            case NodeKind::CallExpr: {
                if (m.assigned || m.direct || n->children.size() != 2
                    || !n->children[1]) return m;
                const NodeKind args = n->children[1]->kind;
                if (args != NodeKind::ArgList && args != NodeKind::InitList) {
                    return m;
                }
                m.direct = true;
                paren_args = args == NodeKind::ArgList;
                break;
            }
            default:
                return m;
        }
        n = n->children[0].get();
    }
    return m;
}

// Take such a node apart over the declaration's `base` type: `type` and
// `name` as `rebuild_declarator` gives them, and in `rest` the raw run
// that followed the declarator-id (`= init`, `(args)`, `{init}`, the
// swallowed `;`) — the `Type Name …` stream `var-decl`, `func-decl` and
// `multi-decl` read. Precondition: `match_later_declarator` matched it.
// `skip_outer_star` drops the outermost `*`: in `S::*pm` it belongs to
// the pointer-to-member operator the caller has put into `base`.
inline void rebuild_later_declarator(const Node& base, NodePtr node,
                                     NodePtr& type, NodePtr& name,
                                     std::vector<NodePtr>& rest,
                                     bool skip_outer_star = false) {
    NodePtr semi;
    if (node->kind == NodeKind::ExprStmt) {
        semi = fresh(NodeKind::TokenPunct, *node, *node);
        semi->punct_id = PunctuatorId::Semicolon;
        hoist_child(node, 0);
    }
    if (node->kind == NodeKind::BinaryOp) {
        auto eq = fresh(NodeKind::TokenPunct, *node, *node);
        eq->punct_id = PunctuatorId::Assign;
        rest.push_back(std::move(eq));
        rest.push_back(std::move(node->children[1]));
        hoist_child(node, 0);
    }
    // Splice the parentheses and the direct-initializer call out of the
    // chain; what is left is the `is_folded_declarator` silhouette.
    for (NodePtr* slot = &node; !is_declarator_name(slot->get());) {
        Node& cur = **slot;
        if (cur.kind == NodeKind::ParenExpr) {
            hoist_child(*slot, 0);
            continue;
        }
        if (cur.kind == NodeKind::CallExpr) {
            NodePtr args = std::move(cur.children[1]);
            if (args->kind == NodeKind::ArgList) {
                // The shapes `paren-expr` / `arg-list` leave after a
                // `Type Name`: one expression, or a list. An empty list
                // is a function declarator's parameter clause.
                const bool one = args->children.size() == 1;
                auto parens = fresh(one ? NodeKind::ParenExpr
                                        : NodeKind::ParenGroup, *args, *args);
                if (one) {
                    parens->children.push_back(std::move(args->children[0]));
                } else if (!args->children.empty()) {
                    parens->children.push_back(std::move(args));
                } else {
                    parens->is_pack = true;
                }
                args = std::move(parens);
            }
            rest.push_back(std::move(args));
            hoist_child(*slot, 0);
            continue;
        }
        if (skip_outer_star && cur.kind == NodeKind::UnaryOp) {
            skip_outer_star = false;
            hoist_child(*slot, 0);
            continue;
        }
        slot = &cur.children[0];
    }
    if (semi) rest.push_back(std::move(semi));
    rebuild_declarator(base, std::move(node), type, name);
}

// Assemble the `trailing` / `trailing_extra` stream a multi-declarator
// split must push back into the parent: the cloned modifiers, then the
// declaration's base type, so the next declarator reads as
// `[mods] Type …` again.
//
// #2733 — the declarator right after our comma may already have
// folded as an EXPRESSION: nothing stood to its left to stop
// `unary-prefix` / `subscript-expr` from claiming `*z` or `b[3]`, and
// when our own initialiser took an extra pass to fold, `binary-op` and
// `expr-stmt` may have gone on to claim `*z = nullptr ;` whole. The
// base type we re-emit cannot reach it any more (no rule reads
// `Type UnaryOp(*, z)`), so claim that node too and hand back the
// declarator rebuilt — `PointerType(int) z [= init] [;]` — the same
// rebuild `multi-decl` performs on its own post-comma silhouette.
// `comma` is the separator, already inside `r.consumed`.
inline void emit_multi_decl_tail(RuleResult& r, Node& p, std::size_t i,
                                 std::size_t comma, std::vector<NodePtr> mods,
                                 NodePtr base_type) {
    NodePtr name;
    std::vector<NodePtr> rest;
    const std::size_t at = index_alive_offset(p, comma, 1);
    if (at != static_cast<std::size_t>(-1)) {
        const LaterDeclarator d = match_later_declarator(p.children[at].get());
        // A parenthesised head keeps its raw suffix: `(*q)(int)` and
        // `(*q)[3]` are read once the base type stands in front of them.
        if (d.matched && !d.plain
            && p.children[at]->kind != NodeKind::ParenExpr) {
            NodePtr rebuilt;
            rebuild_later_declarator(*base_type, std::move(p.children[at]),
                                     rebuilt, name, rest);
            base_type = std::move(rebuilt);
            r.consumed = at + 1 - i;
        }
    }
    if (mods.empty()) {
        r.trailing = std::move(base_type);
    } else {
        r.trailing = std::move(mods.front());
        for (std::size_t k = 1; k < mods.size(); ++k) {
            r.trailing_extra.push_back(std::move(mods[k]));
        }
        r.trailing_extra.push_back(std::move(base_type));
    }
    if (name) r.trailing_extra.push_back(std::move(name));
    for (auto& n : rest) r.trailing_extra.push_back(std::move(n));
}

// Is this type the `auto` placeholder, cv-qualified or not?
inline bool is_cv_auto_type(const Node* t) {
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return t && t->kind == NodeKind::BuiltinType
        && t->keyword_id == KeywordId::Auto;
}

// Is the BracketGroup at `i` the identifier list of a structured binding
// ([dcl.pre]/6: `cv auto ref-qualifier(opt) [ … ]`)? `auto` before a
// bracket is nothing else: an array of `auto` is ill-formed and neither a
// subscript nor a lambda can follow a type. So the rules that read a
// BracketGroup as an array bound (`array-type`), a capture list
// (`lambda-expr`) or leave the braces after it alone (`init-list`) ask
// this first.
inline bool is_binding_identifier_list(const Node& p, std::size_t i) {
    const Node* bg = i == static_cast<std::size_t>(-1) ? nullptr : peek(p, i);
    if (!bg || bg->kind != NodeKind::BracketGroup) return false;
    long back = 1;
    if (is_punct(peek(p, i, -back), PunctuatorId::Amp)
        || is_punct(peek(p, i, -back), PunctuatorId::LogicalAnd)) ++back;
    while (is_kw(peek(p, i, -back), KeywordId::Const)
           || is_kw(peek(p, i, -back), KeywordId::Volatile)) ++back;
    const Node* t = peek(p, i, -back);
    if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
        t = t->children[0].get();
    }
    return is_cv_auto_type(t);
}

// Does the type at `t` stand after a declarator the list splitters have
// already taken — `VarDecl` / `FuncDecl` marked `declaration_continues`,
// their re-emitted specifiers in between? Then it is that declaration's
// base type, and what follows it is a declarator: proof the first
// declarator of a list cannot give when the type is a bare name
// (`T (*p)[2] = &a, (*q)[2] = p;` — `T(*q)` alone may be a call).
inline bool type_continues_declaration(const Node& p, std::size_t t) {
    if (t == static_cast<std::size_t>(-1)) return false;
    long back = 1;
    const Node* b = peek(p, t, -back);
    while (is_declarator_specifier_kw(b) || is_kw(b, KeywordId::Typedef)) {
        b = peek(p, t, -++back);
    }
    while (b && (b->kind == NodeKind::DeclModifierList
                 || b->kind == NodeKind::TypedefDecl)
           && !b->children.empty()) {
        b = b->children.back().get();
    }
    return b && b->declaration_continues
        && (b->kind == NodeKind::VarDecl || b->kind == NodeKind::FuncDecl);
}

// Does the group hold one parenthesised declarator: a name, or a `*` / `&`
// declarator, raw or folded? `struct G { … } (g);`, `S (*p) = &s;`.
inline bool is_paren_group_declarator(const Node* n) {
    if (!n || (n->kind != NodeKind::ParenGroup && n->kind != NodeKind::ParenExpr)) {
        return false;
    }
    const Node* first = nullptr;
    std::size_t alive = 0;
    for (const auto& c : n->children) {
        if (!c) continue;
        if (!first) first = c.get();
        ++alive;
    }
    return first && ((alive == 1 && (first->kind == NodeKind::NameRef
                                     || first->kind == NodeKind::UnaryOp))
                     || is_punct(first, PunctuatorId::Star)
                     || is_punct(first, PunctuatorId::Amp));
}

inline bool type_starts_statement(const Node& p, std::size_t t);

// #3295 — does the `typename` at `k` open a declaration whose first
// declarator is parenthesised? The keyword makes the name behind it a type,
// so [stmt.ambig]/1 needs only the shape of a declarator. One-sided: in a
// block `typename T::type(x);` stays with the scope builder
// (`reread_typename_call_as_declaration`), for a requires-body has the same
// silhouette. Proven here
//  * after `typedef` or a decl-specifier;
//  * at the start of a `for` / `if` / `switch` header, whose rules drop the
//    keyword;
//  * by a parameter clause that is no argument list, `typename T::num
//    (*p)(int) = f;`.
inline bool typename_opens_declaration(const Node& p, std::size_t k) {
    if (!is_kw(peek(p, k), KeywordId::Typename)) return false;
    const Node* t = peek(p, k, 1);
    if (!t || (t->kind != NodeKind::QualifiedName
               && t->kind != NodeKind::TemplateId)
        || !is_paren_group_declarator(peek(p, k, 2))) return false;
    const Node* after = peek(p, k, 3);
    if (!after) return false;
    const bool ends = is_punct(after, PunctuatorId::Semicolon)
        || is_punct(after, PunctuatorId::Comma)
        || is_punct(after, PunctuatorId::Assign);
    const Node* before = k > 0 ? peek(p, k, -1) : nullptr;
    if (p.kind == NodeKind::ParenGroup) {
        return ends && !before && is_statement_header(p);
    }
    if (p.kind != NodeKind::Block) return false;
    if (is_kw(before, KeywordId::Typedef) || is_declarator_specifier_kw(before)) {
        return ends || after->kind == NodeKind::ParenGroup
            || after->kind == NodeKind::BracketGroup;
    }
    if (before && !is_punct(before, PunctuatorId::Semicolon)
        && !is_stmt_kind(before->kind)) return false;
    const Node* param = nullptr;
    if (after->kind == NodeKind::ParenGroup) {
        for (const auto& c : after->children) {
            if (c) { param = c.get(); break; }
        }
    }
    if (param && param->kind == NodeKind::ParamList) return true;
    return param && param->kind == NodeKind::BuiltinType
        && after->children.back().get() == param;
}

// Can the name at `t`, standing before a parenthesised declarator, only be
// the type of a declaration? The parser has no lookup, so it answers for the
// places where no expression fits:
//  * at namespace scope, where no expression statement lives: `S (gs);`,
//    `S (*gp) = &gs;`, `n::S (a), b;` (#3132). A constructor's definition
//    has a body, `= default` or `= delete` after its parameters, a deduction
//    guide `->`;
//  * after a decl-specifier in a block: `static S (s);`;
//  * behind the body the name was split from: `struct G { … } (g), h;`, in
//    a block or a class (#1298);
//  * before a braced initializer in a block: `S (s){42};`, a call followed
//    by a block and a `;`.
// Every other `S (s);` in a block is the scope builder's to decide
// (`reread_call_as_declaration`).
inline bool only_a_declaration_fits(const Node& p, std::size_t t) {
    if (!is_paren_group_declarator(peek(p, t, 1))) return false;
    if (is_kw(peek(p, t, -1), KeywordId::Typename)) {
        return typename_opens_declaration(p, index_alive_offset(p, t, -1));
    }
    const Node* after = peek(p, t, 2);
    const bool braced = after && (after->kind == NodeKind::Block
                                  || after->kind == NodeKind::InitList);
    bool proven = p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody;
    if (p.kind == NodeKind::Block || p.kind == NodeKind::ClassBody) {
        const Node* b = peek(p, t, -1);
        const Node* head = peek(p, t);
        proven = b && head
            && (b->kind == NodeKind::ClassDecl || b->kind == NodeKind::EnumDecl)
            && !b->children.empty() && b->children[0]
            && b->children[0]->kind == NodeKind::NameRef
            && head->kind == NodeKind::NameRef
            && b->children[0]->text == head->text;
        if (p.kind == NodeKind::Block) {
            proven = proven || is_declarator_specifier_kw(b) || braced;
        }
    }
    if (!proven || !after) return false;
    if (braced) {
        const Node* end = peek(p, t, 3);
        if (p.kind != NodeKind::Block
            || (!is_punct(end, PunctuatorId::Semicolon)
                && !is_punct(end, PunctuatorId::Comma))) return false;
    } else if (is_punct(after, PunctuatorId::Assign)) {
        const Node* v = peek(p, t, 3);
        if (is_kw(v, KeywordId::Default) || is_kw(v, KeywordId::Delete)) return false;
    } else if (!is_punct(after, PunctuatorId::Semicolon)
               && !is_punct(after, PunctuatorId::Comma)
               && after->kind != NodeKind::ParenGroup
               && after->kind != NodeKind::ParenExpr
               && after->kind != NodeKind::BracketGroup) {
        return false;
    }
    return type_starts_statement(p, t);
}

// #2646 — the slot right of a declaration's type, when the declarator
// there is PARENTHESISED: the `(*p)` of `int (*p)()`, the `(*ops[2])`
// / `(*ops[])` of an array of function pointers, the `(&r)` of
// `int (&r)[3]`, the `(A::*p)` of a pointer to member function. The
// declarator-owning rules (`func-pointer-decl`, `array-pointer-decl`,
// `member-func-pointer-decl`) rank BELOW the expression rules, so the
// first declarator is still this raw silhouette when a later one is
// at risk of folding as an expression. Read-only; one-sided — a
// shape not listed answers false.
inline bool is_parenthesised_declarator(const Node* d) {
    if (!d) return false;
    // `*` / `&` / `&&` and subscript layers bottoming out in a NameRef,
    // with an operator outermost: `*p`, `*ops[2]`, `&r`.
    auto op_chain_to_name = [](const Node* n) {
        if (!n || n->kind != NodeKind::UnaryOp) return false;
        while (n) {
            if (n->kind == NodeKind::NameRef) return true;
            if (n->kind == NodeKind::UnaryOp
                && (n->punct_id == PunctuatorId::Star
                    || n->punct_id == PunctuatorId::Amp
                    || n->punct_id == PunctuatorId::LogicalAnd)
                && n->children.size() == 1) {
                n = n->children[0].get();
                continue;
            }
            if (n->kind == NodeKind::SubscriptExpr
                && !n->children.empty() && n->children.size() <= 2) {
                n = n->children[0].get();
                continue;
            }
            return false;
        }
        return false;
    };
    if (d->kind == NodeKind::ParenExpr) {
        return d->children.size() == 1
            && op_chain_to_name(d->children[0].get());
    }
    if (d->kind != NodeKind::ParenGroup) return false;
    bool unary_form = false;
    if (match_member_ptr_declarator(*d, &unary_form)) return true;
    // `(*ops[])` — the empty bracket never folds, so paren-expr leaves
    // the group raw: an operator chain followed only by BracketGroups.
    if (d->children.size() < 2
        || !op_chain_to_name(d->children[0].get())) return false;
    for (std::size_t j = 1; j < d->children.size(); ++j) {
        const Node* bg = d->children[j].get();
        if (!bg || bg->kind != NodeKind::BracketGroup) return false;
    }
    return true;
}

// #2733 — is the raw `:` at `colon` the end of a LABEL, so that the
// next sibling opens a fresh statement? A `case` / `default` label
// (`left_colon_closes_switch_label`), or an identifier label `L:`
// whose name itself starts a statement: nothing, a `;` / `{` / `}`, a
// folded statement or another label's `:` to its left. A ternary's
// `:` has an expression on its left whose own left is an operand or
// the `?`, and a bit-field's `:` has a type there — neither matches.
inline bool colon_closes_label(const Node& p, std::size_t colon) {
    if (colon == static_cast<std::size_t>(-1)
        || !is_punct(p.children[colon].get(), PunctuatorId::Colon)) {
        return false;
    }
    if (left_colon_closes_switch_label(p, colon + 1)) return true;
    const Node* name = peek(p, colon, -1);
    if (!name || name->kind != NodeKind::NameRef) return false;
    const long left = before_attributes(p, colon, -2);
    const Node* before = peek(p, colon, left);
    return !before
        || is_punct(before, PunctuatorId::Semicolon)
        || is_punct(before, PunctuatorId::LeftBrace)
        || is_punct(before, PunctuatorId::RightBrace)
        // Another label — not the `:` of an enclosing ternary.
        || (is_punct(before, PunctuatorId::Colon)
            && colon_closes_label(p, index_alive_offset(p, colon, left)))
        || is_stmt_kind(before->kind) || is_declaration_statement(*before)
        || before->kind == NodeKind::StructuredBindingDecl;
}

// Is `prev`, on the left of slot `i`, an operator with a right operand? `=`, `<`, `,`
// and the `>` of a template head may have a type there, and so may the `:` of a label.
inline bool is_operator_before(const Node& p, std::size_t i, const Node& prev) {
    if (prev.kind != NodeKind::TokenPunct) return false;
    switch (prev.punct_id) {
        case PunctuatorId::Assign:
        case PunctuatorId::Less:
        case PunctuatorId::Greater:
        case PunctuatorId::RightShift:
            return false;
        default:
            return op_precedence(prev.punct_id) > 0
                || (left_punct_pins_expression_operand(&prev)
                    && !colon_closes_label(p, index_alive_offset(p, i, -1)));
    }
}

// A ParenGroup whose contents can only be the head of a C-style cast
// to a built-in type: every live child is a folded builtin type spec,
// a cv-qualifier / type keyword still awaiting the type-keyword fold,
// or a `*`. The unfolded spellings matter: `(long long)`,
// `(unsigned int)` and `(const int)` only collapse to a single child
// on a LATER pass, and until then pointer-type would grab the `a * b`
// that follows the cast as a declarator (#461).
inline bool is_builtin_cast_head(const Node* pg) {
    if (!pg || pg->kind != NodeKind::ParenGroup) return false;
    bool any = false;
    for (std::size_t k = 0; k < pg->children.size(); ++k) {
        if (pg->children.kind_at(k) >= kNodeKindSlots) continue;  // tombstoned
        const Node* c = pg->children[k].get();
        if (!c) return false;
        any = true;
        switch (c->kind) {
            case NodeKind::BuiltinType:
            case NodeKind::PointerType:
            case NodeKind::QualifiedType:
                continue;
            case NodeKind::TokenKw:
                if (is_type_kw(c->keyword_id)
                    || c->keyword_id == KeywordId::Const
                    || c->keyword_id == KeywordId::Volatile) continue;
                return false;
            case NodeKind::TokenPunct:
                if (c->punct_id == PunctuatorId::Star) continue;
                return false;
            default:
                return false;
        }
    }
    return any;
}

// `(double)a * b`, `c = (T)a & b`, `return (T)a * *p`: is the slot at `i` the operand of a
// cast, and `*` or `&` behind it an operator? A name in the parentheses is a type where
// an operand is expected.
inline bool cast_precedes(const Node& p, std::size_t i) {
    const std::size_t at = index_alive_offset(p, i, -1);
    if (at == static_cast<std::size_t>(-1) || p.children[at]->kind != NodeKind::ParenGroup) return false;
    const Node* before = peek(p, at, -1);
    if (is_builtin_cast_head(p.children[at].get())) return !is_kw(before, KeywordId::Alignas);
    if (keyword_takes_expression_operand(before)) return true;
    if (p.kind == NodeKind::ParenGroup && (!before || is_punct(before, PunctuatorId::Comma))) return true;
    if (!before || (!is_punct(before, PunctuatorId::Assign) && !is_operator_before(p, at, *before))) return false;
    // `requires C<T> && (sizeof(T) > 1) T* f();`
    for (std::size_t k = at; k-- > 0;) {
        const Node* c = p.children[k].get();
        if (is_kw(c, KeywordId::Requires)) return false;
        if (c && (is_punct(c, PunctuatorId::Semicolon) || is_stmt_kind(c->kind))) break;
    }
    return true;
}

// #2499 — does the Block at alive index `b` of `p` close a STATEMENT —
// a compound statement, or the braced body of an `if` / `else` /
// `for` / `while` / `do` / `switch` / `try` / `catch`? Decided by what
// sits to its left: nothing, a `;` / `{` / `}`, a label's `:`, a folded
// statement, the keyword that owns a body, or the parens of a
// control-flow header. Every expression reading of a Block has
// something else there — a lambda's `]` / parameter list / specifiers,
// a brace-init's type or name, an `=` / `,` / `(` / `return` — so those
// all answer no. A Block after a Block (`{ } { }`) asks the question of
// the one before it.
inline bool block_ends_statement(const Node& p, std::size_t b) {
    while (b != static_cast<std::size_t>(-1)) {
        const std::size_t li = index_alive_offset(p, b, -1);
        if (li == static_cast<std::size_t>(-1)) return true;
        const Node* l = p.children[li].get();
        if (is_punct(l, PunctuatorId::Semicolon)
            || is_punct(l, PunctuatorId::LeftBrace)
            || is_punct(l, PunctuatorId::RightBrace))
            return true;
        if (is_punct(l, PunctuatorId::Colon)) return colon_closes_label(p, li);
        if (l->kind == NodeKind::Block) { b = li; continue; }
        if (is_stmt_kind(l->kind)) return true;
        // `else { }`, `do { } while`, `try { }`.
        if (is_kw(l, KeywordId::Else) || is_kw(l, KeywordId::Do)
            || is_kw(l, KeywordId::Try))
            return true;
        // `if consteval { }` / `if !consteval { }` — but `consteval` is
        // also a LAMBDA specifier (`[](int x) consteval { … }(k) - 1`),
        // whose body is an operand, so only the `if` form counts.
        if (is_kw(l, KeywordId::Consteval)) {
            const Node* k = peek(p, li, -1);
            if (is_punct(k, PunctuatorId::LogicalNot)) k = peek(p, li, -2);
            return is_kw(k, KeywordId::If);
        }
        if (l->kind != NodeKind::ParenGroup) return false;
        const Node* k = peek(p, li, -1);
        if (is_kw(k, KeywordId::Constexpr)) k = peek(p, li, -2);  // if constexpr
        return is_kw(k, KeywordId::If) || is_kw(k, KeywordId::While)
            || is_kw(k, KeywordId::For) || is_kw(k, KeywordId::Switch)
            || is_kw(k, KeywordId::Catch);
    }
    return false;
}

// Is the `>` at `at` surely the operator: does no `<` it could close stand
// before it in the statement?
inline bool greater_closes_nothing(const Node& p, std::size_t at) {
    if (closes_list(p.children[at].get())) return false;
    int closers = 1;
    for (std::size_t k = at; k-- > 0;) {
        const Node* n = p.children[k].get();
        if (!n) continue;
        if (is_punct(n, PunctuatorId::Semicolon) || n->kind == NodeKind::Block) break;
        if (is_punct(n, PunctuatorId::Greater)) ++closers;
        else if (is_punct(n, PunctuatorId::RightShift)) closers += 2;
        else if (is_punct(n, PunctuatorId::Less) && --closers <= 0) return false;
    }
    // (`a > b > (T)-1`: with a `<` for some of them, any may be closed)
    return true;
}

// The POSITION form of `paren_group_may_start_cast`: is the ParenGroup
// at alive index `g` of `p` in C-style cast position? The node table
// above decides everything but the one left neighbour it cannot judge
// alone. A folded STATEMENT to the left (an `if` / `for` / an
// `ExprStmt`, …) ends the previous statement just as its `;` did, so
// the group starts a new one. A `Block` to the left is either such a
// statement end or an expression's braces (a lambda body, a
// brace-init), and `block_ends_statement` tells which. Before #2499 both
// read as "a folded callee": `{ } (void)S{};` and `if (k) { } (S)s;`
// left the cast unfolded and lowered to a Placeholder.
inline bool paren_group_may_start_cast(const Node& p, std::size_t g) {
    const std::size_t bi = index_alive_offset(p, g, -1);
    if (bi == static_cast<std::size_t>(-1)) return true;
    const Node* before = p.children[bi].get();
    if (before->kind == NodeKind::Block) return block_ends_statement(p, bi);
    if (is_stmt_kind(before->kind)) return true;
    if (is_punct(before, PunctuatorId::Greater) && greater_closes_nothing(p, bi)) return true;
    if (opens_braceless_body(p, g, -1)) return true;   // `while (c) (T)x;`, `(c)` folded
    return paren_group_may_start_cast(before);
}

// Is `n` a template-id or a name qualified by one: `B<N + 1>`, `B<N + 1>::T`?
inline bool names_with_template_id(const Node* n) {
    return n && (n->kind == NodeKind::TemplateId
                 || (n->kind == NodeKind::QualifiedName
                     && std::any_of(n->children.begin(), n->children.end(),
                                    [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; })));
}

// `using P = B<1 | 2>*;`, `static_cast<B<N + 1>&>(b)`, `using P = typename
// B<N - 1>::T*;` — is the template-id at `i`, or the name qualified by one,
// followed by ptr-operators that no operand follows? A type then, never
// the left operand of a product (#3242).
inline bool abstract_ptr_operator_follows(const Node& p, std::size_t i) {
    const Node* t = peek(p, i);
    if (!names_with_template_id(t)) return false;
    long off = 1;
    const Node* n = peek(p, i, off);
    if (!is_punct(n, PunctuatorId::Star) && !is_punct(n, PunctuatorId::Amp)
        && !is_punct(n, PunctuatorId::LogicalAnd)) return false;
    while (is_punct(n, PunctuatorId::Star) || is_punct(n, PunctuatorId::Amp)
           || is_punct(n, PunctuatorId::LogicalAnd)
           || is_kw(n, KeywordId::Const) || is_kw(n, KeywordId::Volatile)) {
        n = peek(p, i, ++off);
    }
    // `-> B<N - 1>* { … }`
    if (n && (n->kind == NodeKind::Block || n->kind == NodeKind::TryStmt)) return left_is_trailing_return_arrow(p, i);
    return !n || is_punct(n, PunctuatorId::Semicolon)
        || is_punct(n, PunctuatorId::Comma) || is_punct(n, PunctuatorId::Assign)
        || is_punct(n, PunctuatorId::Greater)
        || is_punct(n, PunctuatorId::RightShift);
}

// Does a slot of the head of `if`, `while`, `switch` or `for` that may hold a declaration begin at `i` of `p`: the
// first one, or the condition behind an init-statement?
inline bool begins_declaring_slot(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::ParenGroup) return false;
    const Node* const before = peek_prev_alive(p, i);
    if (!before) return p.keyword_id != KeywordId::Invalid || is_statement_header(p);
    return p.keyword_id != KeywordId::Invalid && (is_punct(before, PunctuatorId::Semicolon) || is_stmt_kind(before->kind));
}

// The number of children from the ptr-operator at `off` behind `i` up to the one behind the last of them, `* const *&`.
inline long behind_ptr_operators(const Node& p, std::size_t i, long off) {
    for (;; ++off) {
        const Node* const n = peek(p, i, off);
        if (!is_punct(n, PunctuatorId::Star) && !is_punct(n, PunctuatorId::Amp) && !is_punct(n, PunctuatorId::LogicalAnd)
            && !is_kw(n, KeywordId::Const) && !is_kw(n, KeywordId::Volatile)) return off;
    }
}

// `for (B<1 | 2>& e : c)` — does the template-id at `i`, folded only in the
// main fixpoint, start a range-for's declaration? At the start of a group
// only that declaration reaches a `:` without a `?`.
inline bool declares_range_variable(const Node& p, std::size_t i) {
    const Node* name = peek(p, i, 2);
    return names_with_template_id(peek(p, i)) && p.kind == NodeKind::ParenGroup
        && !peek_prev_alive(p, i) && name && name->kind == NodeKind::NameRef
        && is_punct(peek(p, i, 3), PunctuatorId::Colon);
}

// #3254 — is the live slot after raw index `last` the parameter list of a
// function declarator whose declarator-id ends at `last`? Prefold marks
// the group behind `Type Name<args>` in a declaration scope only.
inline bool is_declared_template_id_params(const Node& p, std::size_t last) {
    if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) return false;
    const Node* pg = peek(p, last, 1);
    return pg && pg->kind == NodeKind::ParenGroup && pg->is_pack;
}

// Is the TemplateId `off` live slots after the type at `t` a declarator-id:
// of a function (above), or of a variable, `template <> S* vt<S> = p;`?
inline bool is_declared_template_id(const Node& p, std::size_t t, long off) {
    if (is_declared_template_id_params(p, index_alive_offset(p, t, off))) return true;
    if (!is_decl_scope_kind(p.kind)
        || !left_is_declaration_boundary(t > 0 ? peek(p, t, -1) : nullptr)) return false;
    const Node* after = peek(p, t, off + 1);
    return is_punct(after, PunctuatorId::Assign)
        || is_punct(after, PunctuatorId::Semicolon)
        || (after && (after->kind == NodeKind::Block
                      || after->kind == NodeKind::InitList));
}

// A name, a literal or `this`: what no template-id can be followed by in an
// expression.
inline bool is_bare_operand(const Node* n) {
    if (!n) return false;
    switch (n->kind) {
        case NodeKind::NameRef: case NodeKind::QualifiedName:
        case NodeKind::IntegerLit: case NodeKind::FloatLit:
        case NodeKind::CharLit: case NodeKind::StringLit:
        case NodeKind::BoolLit: case NodeKind::NullPtrLit:
        case NodeKind::ThisExpr:
            return true;
        default:
            return false;
    }
}

// #3215 — `bool r = x < y > z;`, `bool c = ca < int(cb) > 0;`: a
// `<`…`>` span that follows a name in an EXPRESSION-ONLY slot (right
// after an initializer's or an assignment's `=`, or after `return`,
// `case`, `co_return`, `co_yield`) and is closed by a `>` with a bare
// operand after it (a name, a literal, `this`) is no template-argument
// list: a template-id followed by an operand is neither an expression
// nor, in that slot, a declaration. `head` is the raw index of the name
// in front of the `<`, `close` the raw index of the `>`.
//
// A for-header's condition and increment are such a slot too, as long
// as the operand ENDS the segment: `for (…; i < y > z; …)`. A condition
// may declare, but only WITH an initializer (`A<B> x = f()`), and the
// increment never declares. A `;` inside a ParenGroup proves the group
// is a for-header (or an `if` / `switch` with an init-statement, whose
// condition follows the same rule); so does a folded statement.
inline bool comparison_by_operand_after_angle(const Node& p,
                                              std::size_t head,
                                              std::size_t close) {
    if (!is_bare_operand(peek(p, close, 1))) return false;
    // `X<&vt<1>> x;`: a `>>` closes the outer list too.
    if (!is_punct(p.children[close].get(), PunctuatorId::Greater)
        || closes_list(p.children[close].get())) return false;
    if (head == 0 || head == static_cast<std::size_t>(-1)) return false;
    const Node* before = peek(p, head, -1);
    // An operand of a unary or arithmetic operator, `!x < y > z`, `9 - x < y
    // > z`: no declaration has its type there, so nothing declares the name
    // after the `>`.
    if (is_punct(before, PunctuatorId::LogicalNot)
        || is_punct(before, PunctuatorId::Tilde)
        || is_punct(before, PunctuatorId::PlusPlus)
        || is_punct(before, PunctuatorId::MinusMinus)
        || is_punct(before, PunctuatorId::Plus)
        || is_punct(before, PunctuatorId::Minus)
        || is_punct(before, PunctuatorId::Star)
        || is_punct(before, PunctuatorId::Slash)
        || is_punct(before, PunctuatorId::Percent)
        || is_punct(before, PunctuatorId::Amp)) {
        return true;
    }
    if (is_punct(before, PunctuatorId::Assign)) {
        // An alias-declaration's or a type parameter's `=` opens a
        // TYPE-id, where a template-id may be followed by a name:
        // `using P = A<int> C::*;`, `template <class T = A<int> C::*>`.
        const Node* name = peek(p, head, -2);
        const Node* intro = peek(p, head, -3);
        return !(name && name->kind == NodeKind::NameRef
                 && (is_kw(intro, KeywordId::Using)
                     || is_kw(intro, KeywordId::Class)
                     || is_kw(intro, KeywordId::Typename)));
    }
    // An operand of a conditional or a logical operator. In a block only:
    // in a declaration scope `&&` may join a requires-clause that a return
    // type follows, `requires A<T> && B<T> T f();`.
    if (is_punct(before, PunctuatorId::Question)) return true;
    if (p.kind == NodeKind::Block
        && (is_punct(before, PunctuatorId::LogicalAnd)
            || is_punct(before, PunctuatorId::LogicalOr))) {
        return true;
    }
    if (is_punct(before, PunctuatorId::Colon)) {
        // The `:` of a conditional whose `?` is still raw.
        for (std::size_t k = head; k-- > 0;) {
            const Node* n = p.children[k].get();
            if (is_punct(n, PunctuatorId::Question)) return true;
            if (is_punct(n, PunctuatorId::Semicolon)
                || is_punct(n, PunctuatorId::LeftBrace)
                || is_kw(n, KeywordId::Case)) return false;
        }
        return false;
    }
    // The segment opens after a `;`, or after the init-statement that
    // a rule has already folded together with its `;` (a VarDecl, an
    // ExprStmt).
    if (p.kind == NodeKind::ParenGroup && before
        && (is_punct(before, PunctuatorId::Semicolon)
            || is_stmt_kind(before->kind))) {
        const Node* end = peek(p, close, 2);
        return !end || is_punct(end, PunctuatorId::Semicolon);
    }
    return is_kw(before, KeywordId::Return) || is_kw(before, KeywordId::Case)
        || is_kw(before, KeywordId::CoReturn)
        || is_kw(before, KeywordId::CoYield);
}

// Does the type-shaped node at `t` START a statement — past any
// decl-specifier keywords and `typedef` — so that a parenthesised
// declarator after it is a declaration by [stmt.ambig]? A container
// start, a `;` / `{` / `}`, a label's `:` (#2733) or a folded
// statement opens one; an operator, an operand or a type leaves `t`
// inside an expression (`x = int(*p), f(1);` is a functional cast).
// One-sided; the caller restricts the container kind.
inline bool type_starts_statement(const Node& p, std::size_t t) {
    if (t == static_cast<std::size_t>(-1)) return false;
    long back = 1;
    const Node* b = peek(p, t, -back);
    // #2733 — `typedef int (*F1)(), (*F2)();` names a type with every
    // declarator; the keyword opens the statement like `static` does.
    for (;;) {
        if (is_declarator_specifier_kw(b) || is_kw(b, KeywordId::Typedef)) {
            ++back;
        } else if (b && (b->kind == NodeKind::ParenExpr || b->kind == NodeKind::ParenGroup)
                   && is_kw(peek(p, t, -back - 1), KeywordId::Alignas)) {
            back += 2;   // `alignas(8) int(x);`
        } else {
            break;
        }
        b = peek(p, t, -back);
    }
    if (!b || opens_braceless_body(p, t, -back)) return true;   // `if (c) int(x) = 1;`
    const bool raw_token = static_cast<int>(b->kind)
                           <= static_cast<int>(NodeKind::TokenEof);
    if (!raw_token) return !is_expr_kind(b->kind) && !is_type_kind(b->kind);
    return is_punct(b, PunctuatorId::Semicolon)
        || is_punct(b, PunctuatorId::LeftBrace)
        || is_punct(b, PunctuatorId::RightBrace)
        // #2733 — the `:` closing a label (`L:`, `case 4:`, `default:`)
        // ends a statement just as a `;` does.
        || (is_punct(b, PunctuatorId::Colon)
            && colon_closes_label(p, index_alive_offset(p, t, -back)));
}

// #2747 — is the slot after the ptr-operator of the type at `t` a
// parenthesised operator-function-id, `V& (operator+=)(…)`? Its tokens may
// still be unfolded. Only where a declaration starts and no expression can:
// `a & (operator+)(b, c)` is a bitwise AND.
inline bool declares_parenthesised_operator(const Node& p, std::size_t t,
                                            const Node* name) {
    if (!name || name->kind != NodeKind::ParenGroup || name->children.empty()
        || (p.kind != NodeKind::Root && p.kind != NodeKind::NamespaceBody
            && p.kind != NodeKind::ClassBody)) return false;
    const Node* id = name->children[0].get();
    return (is_kw(id, KeywordId::Operator)
            || (id && id->kind == NodeKind::OperatorName))
        && type_starts_statement(p, t);
}

// Does the `,` at raw index `comma` stand between the `?` and the `:` of a
// conditional? It is the operator there ([expr.cond]/1) and no separator:
// `int m = c ? f(1), f(2) : 0, k = 1;`.
inline bool comma_in_conditional_operand(const Node& p, std::size_t comma) {
    int colons = 0;
    for (long off = 1; ; ++off) {
        const Node* n = peek(p, comma, -off);
        if (!n || is_punct(n, PunctuatorId::Semicolon)) return false;
        if (is_punct(n, PunctuatorId::Colon)) ++colons;
        if (is_punct(n, PunctuatorId::Question) && --colons < 0) return true;
    }
}

// Does the `,` at raw index `comma` separate operands of an EXPRESSION
// statement: is every item back to the statement's start a folded
// expression? A declaration has its type in front of the first declarator
// (`W a{1}, b{2};`), so its first item never starts the statement. Behind a
// `return` there are no declarators: `return f(), W{2};`.
inline bool comma_in_expression_statement(const Node& p, std::size_t comma) {
    for (long off = 1; ; off += 2) {
        const std::size_t idx = index_alive_offset(p, comma, -off);
        if (idx == static_cast<std::size_t>(-1)) return false;
        const Node* item = p.children[idx].get();
        if (!item || !is_expr_kind(item->kind)) return false;
        if (type_starts_statement(p, idx)) return true;
        const Node* before = peek(p, comma, -(off + 1));
        if (is_kw(before, KeywordId::Return) || is_kw(before, KeywordId::CoReturn)) return true;
        if (!is_punct(before, PunctuatorId::Comma)) return false;
    }
}

// True when `n` was declared as a VARIABLE by an earlier sibling of
// this statement Block. `Name * Name` is the classic parse ambiguity
// the standard resolves by LOOKUP — a declaration iff the head names a
// type — and the parser has no scope info. It does, however, have the
// one piece of evidence that matters most in practice: a variable
// declared earlier IN THE SAME BLOCK is a sibling we can see.
//
// Two shapes, because the earlier statement may or may not have folded
// yet when we run (rules fire priority-first inside one pass, and
// pointer-type sits at 87, well ahead of var-decl):
//   - folded:   `VarDecl(Type, NameRef(n), …)`
//   - unfolded: a live `NameRef(n)` whose previous live sibling is a
//               type-shaped node, i.e. `n` sits in a declarator slot.
// A name used in TYPE position (`T a;`) never matches either shape, so
// a genuine `T * p, q;` declaration is untouched. #533.
//
// #1860 — a head that elaborated-type-spec folded out of `struct W` /
// `class W` / `union W` (the class-key it leaves in `keyword_id`, #1825)
// is a type whatever the Block declared before it: the lookup of an
// elaborated-type-specifier ignores every non-type name
// ([basic.lookup.elab]/1), so in `int W = 1; struct W* p = nullptr;`
// the variable `W` cannot make `W * p` a multiplication.
inline bool declared_as_variable_earlier(const Node& p, std::size_t i,
                                         const Node& head) {
    // #3072 — `enum E` as well (its NameRef carries no class-key, only
    // the `is_elaborated_type` mark): `int E = 1; enum E* ep = &e;`.
    if (head.kind == NodeKind::NameRef
        && (head.keyword_id == KeywordId::Struct
            || head.keyword_id == KeywordId::Class
            || head.keyword_id == KeywordId::Union
            || head.is_elaborated_type)) {
        return false;
    }
    const std::string_view n = head.text;
    if (n.empty()) return false;
    const Node* prev_live = nullptr;
    bool in_typedef = false;
    for (std::size_t j = 0; j < i; ++j) {
        const Node* c = p.children[j].get();
        if (!c) continue;
        if (is_kw(c, KeywordId::Typedef)) in_typedef = true;
        if (is_punct(c, PunctuatorId::Semicolon)) in_typedef = false;
        if (c->kind == NodeKind::VarDecl
            && c->children.size() >= 2
            && c->children[1]
            && c->children[1]->kind == NodeKind::NameRef
            && c->children[1]->text == n) {
            return true;
        }
        if (!in_typedef && c->kind == NodeKind::NameRef && c->text == n
            && prev_live && is_type_kind(prev_live->kind)) {
            return true;
        }
        prev_live = c;
    }
    return false;
}

// Is the operator `op`, behind a name or behind `name(…)`, one that continues an
// expression and no declarator? `(…) &` and `(…) &&` may be ref-qualifiers.
inline bool continues_expression_item(const Node* op, const Node* after, bool behind_parens) {
    if (!op || op->kind != NodeKind::TokenPunct) return false;
    switch (op->punct_id) {
        case PunctuatorId::Amp: case PunctuatorId::LogicalAnd:
            return !behind_parens || (after && is_expr_kind(after->kind));
        case PunctuatorId::Dot: case PunctuatorId::Arrow:
        case PunctuatorId::Plus: case PunctuatorId::Minus:
        case PunctuatorId::Star: case PunctuatorId::Slash:
        case PunctuatorId::Percent: case PunctuatorId::Pipe:
        case PunctuatorId::Caret: case PunctuatorId::LogicalOr:
        case PunctuatorId::Equal: case PunctuatorId::NotEqual:
        case PunctuatorId::Less: case PunctuatorId::LessEqual:
        case PunctuatorId::Greater: case PunctuatorId::GreaterEqual:
        case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
        case PunctuatorId::LessOperator: case PunctuatorId::GreaterOperator:
        case PunctuatorId::RightShiftOperator:
        case PunctuatorId::PlusPlus: case PunctuatorId::MinusMinus:
        case PunctuatorId::Question:
            return true;
        default:
            return is_assign_punct(op->punct_id) && op->punct_id != PunctuatorId::Assign;
    }
}

// Is the operand `n` none that a declarator folded as an expression can be?
// (`q[3]`, `q(3)`, `*q = y` can.)
inline bool is_no_folded_declarator(const Node* n) {
    while (n && !n->children.empty()
           && (n->kind == NodeKind::SubscriptExpr || n->kind == NodeKind::CallExpr
               || (n->kind == NodeKind::BinaryOp && n->punct_id == PunctuatorId::Assign)))
        n = n->children[0].get();
    if (!n) return false;
    switch (n->kind) {
        case NodeKind::UnaryOp:
            return n->punct_id != PunctuatorId::Star && n->punct_id != PunctuatorId::Amp
                && n->punct_id != PunctuatorId::LogicalAnd;
        case NodeKind::BinaryOp:
            return n->punct_id != PunctuatorId::Less && n->punct_id != PunctuatorId::Greater;
        case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId:
        case NodeKind::ParenExpr: case NodeKind::InitList: case NodeKind::PackExpansion:
        case NodeKind::Ambiguous:
            return false;
        default:
            return is_expr_kind(n->kind);
    }
}

// #3275 — `a * b, mk(3).v;`, `a && f(1), b && g();`: does the comma list of
// the statement at `i` hold an item no init-declarator spells? One that
// begins with a prefix operator, a literal or a `(…)` with an operand behind it,
// and an operator behind `name` or `name(…)`, make the whole statement an
// expression and `a` a value. A `=` of the first declarator or a `<` in front
// leaves the comma undecided (`T *p = q<a, f(1) + 2>;`); behind the `=` of a
// later one (`a * b, n = 2, ++n;`) a declarator may be folded as an expression.
inline bool comma_item_proves_expression(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::Block || !type_starts_statement(p, i)) return false;
    bool item_starts = false;
    bool later_item = false;
    bool behind_assign = false;
    for (long off = 1; ; ++off) {
        const Node* n = peek(p, i, off);
        if (!n || is_punct(n, PunctuatorId::Semicolon)
            || is_punct(n, PunctuatorId::Less)) return false;
        if (is_punct(n, PunctuatorId::Assign)) {
            if (!later_item) return false;
            behind_assign = true;
            continue;
        }
        if (is_punct(n, PunctuatorId::Comma)) {
            item_starts = later_item = true;
            continue;
        }
        if (!item_starts) continue;
        item_starts = false;
        const Node* next = peek(p, i, off + 1);
        if (n->kind == NodeKind::TokenPunct) {
            switch (n->punct_id) {
                case PunctuatorId::LogicalNot: case PunctuatorId::Tilde:
                case PunctuatorId::Plus: case PunctuatorId::Minus:
                case PunctuatorId::PlusPlus: case PunctuatorId::MinusMinus:
                    return true;
                default:
                    continue;
            }
        }
        if (n->kind == NodeKind::ParenGroup || n->kind == NodeKind::ParenExpr) {
            if (next && is_expr_kind(next->kind) && next->kind != NodeKind::ParenExpr   // `(void)0`
                && next->kind != NodeKind::InitList) return true;
            if (continues_expression_item(next, peek(p, i, off + 2), true)) return true;
            continue;
        }
        if (n->kind != NodeKind::NameRef) {
            if (is_expr_kind(n->kind) && (!behind_assign || is_no_folded_declarator(n))) return true;
            continue;
        }
        const bool parens = next && (next->kind == NodeKind::ParenGroup || next->kind == NodeKind::ParenExpr);
        const long op = parens ? off + 2 : off + 1;
        if (!next || (!parens && is_punct(next, PunctuatorId::Less))) continue;   // `v<int>`
        if (continues_expression_item(peek(p, i, op), peek(p, i, op + 1), parens)) return true;
    }
}

// Is `n` in a class body the body of a function that `next`, the next member, follows, or a member that is read already?
inline bool ends_a_member_body(const Node& n, const Node* next) {
    switch (n.kind) {
        case NodeKind::CtorDecl: case NodeKind::CtorDef: case NodeKind::DtorDecl: case NodeKind::DtorDef: case NodeKind::FuncDecl:
        case NodeKind::FuncDef: case NodeKind::FieldDecl: case NodeKind::BitFieldDecl: case NodeKind::TemplateDecl:
        case NodeKind::UsingDecl: case NodeKind::UsingAliasDecl: case NodeKind::TypedefDecl: case NodeKind::StaticAssertDecl:
            return true;
        default: break;
    }
    if ((n.kind != NodeKind::Block && n.kind != NodeKind::TryStmt) || !next || next == &n) return false;
    return is_punct(next, PunctuatorId::Tilde)
        || (next->kind != NodeKind::TokenPunct && next->kind != NodeKind::ParenGroup
            && next->kind != NodeKind::ParenExpr && next->kind != NodeKind::BracketGroup
            && next->kind != NodeKind::InitList);
}

// Is the slot at `i` of a CLASS body inside a member's initializer —
// after the `=` of a default member initializer or a static member's
// initializer, in a bit-field width, or in a template argument list —
// rather than at a member declarator? A ClassBody is not a sequence
// container (`Name(params)` / `Name[N]` there are declarators), so the
// postfix rules that fold a call or a subscript ask this before firing
// in one: `func-call`, and `subscript-expr` since #3046 (`int q =
// arr[1];`). Walks back to the `=`, stopping at `;` / `{` / `}`.
//
// c6f1p r2 — a `,` ends the init slot (`int a = 1, f(int);` declares a
// member function after it) only at template-angle depth 0. A comma
// separating TEMPLATE ARGUMENTS (`using t = R<3, g(1, 2)>;`,
// `static constexpr auto v = W<int, f(2)>::value;`) is still inside the
// init: the walk back counts closed `>` / `>>` and treats an UNCLOSED
// `<` as the argument list the pending comma(s) belong to. Before, the
// call in any NON-first template argument stayed a bare NameRef +
// ParenGroup and the whole template-id never folded (std/chrono's
// `ratio<gcd(…), lcm(…)>` in a class body). The same unclosed `<` also
// admits a call with NO `=` before it — a member declaration's type
// (`W<int, R<h(2)>> m;`): a `Name(…)` inside a template argument list
// is never a declarator.
inline bool in_class_member_initializer(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::ClassBody) return false;
    bool in_class_init = false;
    int angle = 0;
    bool comma_pending = false;
    const Node* next = peek(p, i);
    for (std::size_t k = i; k > 0; --k) {
        const Node* prev = peek(p, k, -1);
        if (!prev) continue;
        if (is_punct(prev, PunctuatorId::Assign)) {
            in_class_init = in_class_init || !comma_pending;
            break;
        }
        // `template <class T, class = E<!B<T>>> A(T t) {} A(A&& o) {}`: the
        // body of a member whose template head is still raw, not the block
        // of a lambda, behind which its expression goes on.
        if (ends_a_member_body(*prev, next)) break;
        next = prev;
        // A bit-field width is an expression too: the first declarator's
        // (`int a : N`, a type before the name) or a later one's (`int
        // a : 3, b : N`, a `,` before it). Past a top-level comma the slot
        // is in a LATER declarator, where `b[2]` of `int a : 3, b[2];` is
        // an array declarator (#3046 review). Access labels have a
        // keyword, not a declarator name, immediately before their colon.
        if (is_punct(prev, PunctuatorId::Colon)) {
            const Node* field = peek(p, k, -2);
            const Node* before = peek(p, k, -3);
            if (field && field->kind == NodeKind::NameRef && before
                && (is_type_kind(before->kind)
                    || is_punct(before, PunctuatorId::Comma))) {
                in_class_init = in_class_init || !comma_pending;
                break;
            }
            if (field && is_type_kind(field->kind) && field->kind != NodeKind::NameRef) {   // `unsigned : f(4);`
                in_class_init = in_class_init || !comma_pending;
                break;
            }
        }
        if (is_punct(prev, PunctuatorId::Semicolon)
            || is_punct(prev, PunctuatorId::LeftBrace)
            || is_punct(prev, PunctuatorId::RightBrace)) {
            break;
        }
        if (is_punct(prev, PunctuatorId::Greater)) {
            ++angle;
        } else if (is_punct(prev, PunctuatorId::RightShift)) {
            angle += 2;
        } else if (is_punct(prev, PunctuatorId::Less)) {
            if (angle > 0) {
                --angle;
            } else {
                comma_pending = false;
                in_class_init = true;  // inside template args
            }
        } else if (is_punct(prev, PunctuatorId::Comma) && angle == 0) {
            comma_pending = true;
        }
    }
    return in_class_init;
}

// Does the condition of a header, or the declaration of a range-based `for`,
// start at `i`? `prefold_groups` puts the keyword of the statement on the group.
inline bool starts_condition(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::ParenGroup) return false;
    const Node* before = i > 0 ? peek(p, i, -1) : nullptr;
    if (is_kw(before, KeywordId::Constexpr)) before = i > 1 ? peek(p, i, -2) : nullptr;
    return before ? ends_header_part(before) : p.keyword_id != KeywordId::Invalid && !is_statement_header(p);
}

// What stands behind the declarator there: an initializer ([stmt.pre]/1) or the
// `:` of the `for`. Not `,` and not `;`, those continue an init-statement.
inline bool continues_condition_declaration(const Node& after) {
    return is_punct(&after, PunctuatorId::Assign) || is_punct(&after, PunctuatorId::Colon)
        || after.kind == NodeKind::InitList || after.kind == NodeKind::Block;
}

// The containers a simple-declaration may sit in: a block, namespace
// or class scope, or the init-statement of an `if` / `switch` / `for`
// (#2733) — `is_statement_header` (a top-level `;` or a folded
// statement) tells that group from an argument or parameter list.
inline bool is_declaration_container(const Node& p) {
    return p.kind == NodeKind::Block || p.kind == NodeKind::Root
        || p.kind == NodeKind::NamespaceBody
        || p.kind == NodeKind::ClassBody
        || is_statement_header(p);
}

// Is the node at `i`, which sits right after a `,`, a DECLARATOR of a
// multi-declarator list rather than an operand of a comma expression?
// Walk left from the comma to the start of the statement and look for
// the declaration silhouette — a type-shaped node whose right-hand
// neighbour is the FIRST declarator. Two forms of that declarator:
//
//   `Type Name`         — a NameRef (#779);
//   `Type (declarator)` — a parenthesised one (#2646:
//                         `int (*p)(), (*q)();`), and only when the
//                         type STARTS the statement, past any
//                         decl-specifier keywords — `x = int(*p), f(1);`
//                         is a functional cast inside an expression,
//                         while at statement start [stmt.ambig] makes
//                         `T(*p), f(1);` a declaration anyway.
//
// The test is on the DECLARATION as a whole, not on the shape of the
// declarator to our immediate left: the preceding initialiser is often
// still a run of RAW tokens when an expression rule asks (func-call
// outranks binary-op, so a `= 1` has not folded yet), which is exactly
// why no shape test on it can be made to work. Stops at `;` / `{` /
// `}` (the previous statement) or at the container start. Restricted
// to declaration-scope parents so a genuine `f(a(1), b(2))` argument
// list (parent ParenGroup / ArgList) is unaffected. Shared by
// `func-call` (a post-comma `b(…)` / `(*q)(…)`) and `subscript-expr`
// (a post-comma `(*q)[3]`).
inline bool comma_continues_declaration(const Node& p, std::size_t i) {
    if (i < 3 || !is_punct(peek(p, i, -1), PunctuatorId::Comma)) return false;
    if (!is_declaration_container(p) || follows_comma_of_open_list(p, i)) return false;
    if (comma_in_conditional_operand(p, index_alive_offset(p, i, -1))) return false;
    // The node we last stepped over, i.e. the one immediately RIGHT of
    // `c`. Seeded with the comma, which is alive by the test above.
    const Node* right = peek(p, i, -1);
    for (long off = 2; ; ++off) {
        const Node* c = peek(p, i, -off);
        if (!c) return false;                       // container start
        if (is_punct(c, PunctuatorId::Semicolon)
            || is_punct(c, PunctuatorId::LeftBrace)
            || is_punct(c, PunctuatorId::RightBrace)) {
            return false;                           // previous statement
        }
        if (is_type_kind(c->kind)) {
            if (is_declarator_name(right)) return true;
            if (is_parenthesised_declarator(right)) {
                if (type_starts_statement(p, index_alive_offset(p, i, -off))) {
                    return true;
                }
                // A functional cast inside an initialiser —
                // `int a = int(*pi), (*q)();` — keep walking: the
                // declaration's own `Type Name` is further left.
            }
        }
        right = c;
    }
}

// Is this colon anchored by a constructor signature? Shared by the
// initializer-list rule and template-id disambiguation of later base entries.
inline bool is_constructor_mem_init_colon(const Node& p, std::size_t i) {
    if (i < 2) return false;
    // Look-back via alive offsets — tombstones from prior firings
    // are skipped transparently.
    int back = 1;
    const Node* one_back = peek(p, i, -1);
    if (is_kw(one_back, KeywordId::Try)) {
        back = 2;
        one_back = peek(p, i, -back);
    }
    // #2010 — skip a trailing requires-clause between the ctor
    // head and the `:` (`template<class U> S(U u) requires C<U>
    // : v(u) {}`); it follows any exception specifier
    // ([dcl.decl]/4), so it is peeled first. ctor-def absorbs it.
    {
        const std::size_t term = index_alive_offset(p, i, -back);
        const std::size_t kw = requires_clause_start(p, term);
        if (kw != static_cast<std::size_t>(-1)) {
            int span = 0;
            for (std::size_t k = kw; k < term; ++k) {
                if (p.children.kind_at(k) < kNodeKindSlots) ++span;
            }
            back += span + 1;
            one_back = peek(p, i, -back);
        }
    }
    // Skip over a noexcept exception specifier sitting between
    // the ctor parens and the `:`. The form is one of:
    //   * `noexcept`                       — bare keyword
    //   * `noexcept ( ParenGroup-or-Expr )` — keyword + a wrap
    //   * `NoexceptExpr(true|0|1)`         — already folded
    // Each step pushes `back` past one or two siblings. Without
    // this peel, `vector() noexcept(noexcept(Allocator())) :
    // _data(nullptr), …` fails to match the [Name, ParenGroup,
    // `:`] shape — leaving the mem-inits as raw tokens which
    // a downstream ctor-def rule eventually misreads as a
    // separate inline CtorDef for `_data` / `_alloc` / etc.
    auto is_paren_wrap = [](const Node* n) {
        return n
            && (n->kind == NodeKind::ParenGroup
                 || n->kind == NodeKind::ParenExpr);
    };
    if (one_back && one_back->kind == NodeKind::NoexceptExpr) {
        ++back;
        one_back = peek(p, i, -back);
    } else if (is_paren_wrap(one_back)) {
        // Could be the params ParenGroup OR a noexcept-spec
        // ParenGroup. Distinguish by what sits before it: if
        // the next-back is `noexcept`, peel both.
        const Node* maybe_noexcept = peek(p, i, -(back + 1));
        if (is_kw(maybe_noexcept, KeywordId::Noexcept)) {
            back += 2;
            one_back = peek(p, i, -back);
        }
    } else if (is_kw(one_back, KeywordId::Noexcept)) {
        ++back;
        one_back = peek(p, i, -back);
    }
    const Node* head_pg = peek(p, i, -back);
    const Node* head_name = peek(p, i, -(back + 1));
    if (!head_name || (head_name->kind != NodeKind::NameRef
                        && head_name->kind != NodeKind::QualifiedName)) return false;
    // CB-183.b — accept ParenExpr too: `Cls(nullptr_t) :
    // p_(nullptr) {}` had its `(nullptr_t)` folded by paren-expr
    // before ctor-def fired, so the ctor-head is now
    // `NameRef + ParenExpr` instead of `NameRef + ParenGroup`.
    // is_func_param_paren / take_param_list_from already accept
    // the same ParenExpr shape downstream.
    if (!head_pg
        || (head_pg->kind != NodeKind::ParenGroup
             && head_pg->kind != NodeKind::ParenExpr)) return false;

    // The `Name ( … ) :` silhouette is also the middle of a conditional
    // whose second operand is a call or functional cast — `S g = c ?
    // S(6) : S(7);`, `int a = c ? f(1) : f(2);` at namespace scope or as
    // a member's default initializer, where the operand has not folded
    // into a CallExpr yet. A constructor head never has an unmatched `?`
    // before it in its own declaration (a `?` in a default argument or a
    // noexcept / explicit condition sits inside parentheses, one in a
    // template-head default is closed by its own `:`), so a `?` left of
    // the head that no `:` between them answers makes this the
    // conditional's colon ([expr.cond]), not a mem-initializer list.
    {
        int colons = 0;
        std::size_t pos = index_alive_offset(p, i, -(back + 1));
        while (pos != static_cast<std::size_t>(-1) && pos > 0) {
            --pos;
            if (p.children.kind_at(pos) >= kNodeKindSlots) continue;  // tombstone
            const Node* c = p.children[pos].get();
            if (!c || is_punct(c, PunctuatorId::Semicolon)
                || is_punct(c, PunctuatorId::LeftBrace)
                || is_punct(c, PunctuatorId::RightBrace)) {
                break;
            }
            if (is_punct(c, PunctuatorId::Colon)) {
                ++colons;
            } else if (is_punct(c, PunctuatorId::Question)) {
                if (colons == 0) return false;
                --colons;
            }
        }
    }

    return true;
}

// Is the brace group at `i` the initializer of a mem-initializer
// ([class.base.init]/1) — `S::S(int x) : a{x}, n::B{2}, C<T>{3} { … }` at
// namespace scope, in a class body, after a function-try-block's `try`
// (#3177)? Walks the list left, one `Name ( … )` / `Name { … }` pair at a
// time, to the colon, and that colon has to be a constructor's. The body
// of the constructor is no initializer: an argument group precedes it,
// not a name. Nor is an enum's or a class's body (`enum class E : T {`,
// `struct D : B {`): no parameter clause stands before their colon.
inline bool is_mem_initializer_brace(const Node& p, std::size_t i) {
    constexpr std::size_t npos = static_cast<std::size_t>(-1);
    if (!is_decl_scope_kind(p.kind) && p.kind != NodeKind::ClassBody) {
        return false;
    }
    std::size_t at = i;  // an initializer's argument group
    while (true) {
        std::size_t name = index_alive_offset(p, at, -1);
        std::size_t sep = npos;
        // The components of a qualified name may still be loose.
        while (true) {
            if (name == npos) return false;
            const NodeKind k = p.children[name]->kind;
            if (k != NodeKind::NameRef && k != NodeKind::QualifiedName
                && k != NodeKind::TemplateId) {
                return false;
            }
            sep = index_alive_offset(p, name, -1);
            if (sep == npos) return false;
            if (!is_punct(p.children[sep].get(),
                          PunctuatorId::ScopeResolution)) {
                break;
            }
            name = index_alive_offset(p, sep, -1);
        }
        if (is_punct(p.children[sep].get(), PunctuatorId::Colon)) {
            return is_constructor_mem_init_colon(p, sep);
        }
        if (!is_punct(p.children[sep].get(), PunctuatorId::Comma)) {
            return false;
        }
        at = index_alive_offset(p, sep, -1);
        // `Bs{bs}..., k{1}` — the expansion of the previous initializer.
        if (at != npos
            && is_punct(p.children[at].get(), PunctuatorId::Ellipsis)) {
            at = index_alive_offset(p, at, -1);
        }
        if (at == npos) return false;
        const NodeKind args = p.children[at]->kind;
        if (args != NodeKind::ParenGroup && args != NodeKind::ParenExpr
            && args != NodeKind::Block && args != NodeKind::InitList) {
            return false;
        }
    }
}

// #2778 — does the slot at `i` sit directly inside a LAMBDA's still-loose
// template-parameter-list, `[caps] < … i … >` ([expr.prim.lambda.general]/1)?
// Walks left (depth-aware) to the `<` that is open at `i` and asks whether
// a lambda introducer — a raw `BracketGroup` that follows no operand (a
// subscript `a[i] < …` follows one), attributes skipped — stands before it.
// The rules that know a `template < … >` head by its keyword use this for
// the lambda's: `class U` / `typename T` there is a template-PARAMETER key,
// also inside a ParenGroup, where a comma otherwise separates parameters.
inline bool in_lambda_template_head(const Node& parent, std::size_t i) {
    int depth = 0;
    int seen = 0;
    for (std::size_t k = i; k-- > 0 && seen < 256;) {
        const Node* b = parent.children[k].get();
        if (!b) continue;
        ++seen;
        if (b->kind != NodeKind::TokenPunct) continue;
        switch (b->punct_id) {
            case PunctuatorId::Semicolon:
            case PunctuatorId::LeftBrace:
            case PunctuatorId::RightBrace:
                return false;
            case PunctuatorId::Greater: ++depth; continue;
            case PunctuatorId::RightShift: depth += 2; continue;
            case PunctuatorId::Less:
                if (depth-- > 0) continue;
                break;
            default:
                continue;
        }
        long j = -1;
        const Node* intro = peek(parent, k, j);
        while (intro && intro->kind == NodeKind::AttributeList) {
            intro = peek(parent, k, --j);
        }
        if (!intro || intro->kind != NodeKind::BracketGroup) return false;
        // `[[attr]]` is a BracketGroup holding one BracketGroup, not an
        // introducer.
        if (intro->children.size() == 1 && intro->children[0]
            && intro->children[0]->kind == NodeKind::BracketGroup) return false;
        const Node* before = peek(parent, k, j - 1);
        return !before
            || (!is_expr_kind(before->kind)
                && before->kind != NodeKind::ParenGroup
                && before->kind != NodeKind::BracketGroup
                && !is_type_kind(before->kind));
    }
    return false;
}

// #2744 / #2779 — is the slot at `i` the DEFAULT of a type
// template-parameter, `class|typename [Name] = <i>` ([temp.param]/1
// `type-parameter-key identifier(opt) = type-id`)? Its operand is a
// TYPE-ID, so `int()` there is the function type `int()` and `int(U)`
// the function type taking a `U` — never a value-init or a cast. Token-
// local on purpose: a template head (or a lambda's) stays loose tokens
// until it folds, and only there does a class-key or `typename` stand
// before a plain name and an `=` (elsewhere `class T` has already become
// an elaborated type). The NameRef must be a plain identifier:
// `typename T::X = …` declares a NON-type parameter, whose default is an
// expression. Not covered: a constrained type parameter (`<C T =
// int()>`), which no token-local test can tell from `<Type N = int()>`.
inline bool is_type_param_default_slot(const Node& p, std::size_t i) {
    if (!is_punct(peek(p, i, -1), PunctuatorId::Assign)) return false;
    const Node* before = peek(p, i, -2);
    auto is_key = [](const Node* n) {
        return is_kw(n, KeywordId::Class) || is_kw(n, KeywordId::Typename);
    };
    if (is_key(before)) return true;  // unnamed: `class = int()`
    return before && before->kind == NodeKind::NameRef
        && before->children.empty()
        && is_key(peek(p, i, -3));
}

}  // namespace rules

