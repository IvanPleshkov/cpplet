#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// #3122 — an expression no declarator can spell. A declarator is a
// declarator-id under `*` / `&` / `&&` / `C::*`, followed by `[…]` or
// `(params)`, in parentheses ([dcl.decl.general]/4), so a literal, `this`,
// a member access (`.` / `->`), a postfix or non-declarator prefix
// operator, a binary / conditional / comma / cast / sizeof / new
// expression, a lambda or a brace construction `L{}` is never one. A
// name, `*p`, `&r`, `a[2]` and a call `g()` (a function declarator) may
// be, and are refused: one-sided by construction.
bool never_a_declarator(const Node* e) {
    if (!e) return false;
    switch (e->kind) {
        case NodeKind::IntegerLit:
        case NodeKind::FloatLit:
        case NodeKind::StringLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
        case NodeKind::NullPtrLit:
        case NodeKind::ThisExpr:
        case NodeKind::MemberAccess:
        case NodeKind::PostfixUnaryOp:
        case NodeKind::BinaryOp:
        case NodeKind::TernaryExpr:
        case NodeKind::CommaExpr:
        case NodeKind::CastExpr:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::NewExpr:
        case NodeKind::LambdaExpr:
        // #3133 — `void(static_cast<const L&>(l));`: a named cast, and
        // the other keyword-led expressions, start with no declarator-id.
        case NodeKind::NamedCast:
        case NodeKind::TypeidExpr:
        case NodeKind::NoexceptExpr:
        case NodeKind::SizeofPack:
        case NodeKind::FoldExpr:
        case NodeKind::CoAwaitExpr:
        case NodeKind::DeleteExpr:
            return true;
        case NodeKind::UnaryOp:
            return e->punct_id != PunctuatorId::Star
                && e->punct_id != PunctuatorId::Amp
                && e->punct_id != PunctuatorId::LogicalAnd;
        case NodeKind::CallExpr:
            if (e->children.size() >= 2 && e->children[1]
                && e->children[1]->kind == NodeKind::InitList) {
                return true;
            }
            [[fallthrough]];
        // `D(params)`, `D[n]` and `(D)` are declarators only when `D` is
        // one: `L{}.get()`, `p->a[1]` and `(p->v)` are not.
        case NodeKind::SubscriptExpr:
        case NodeKind::ParenExpr:
            return !e->children.empty()
                && never_a_declarator(e->children[0].get());
        default:
            return false;
    }
}

// #3256 — `Val<int(X::v) + 1>`: a type-id is never followed by one of
// these, so the `T(e)` in front of it is an operand.
bool continues_an_expression(const Node* after) {
    return is_punct(after, PunctuatorId::Plus)
        || is_punct(after, PunctuatorId::Minus)
        || is_punct(after, PunctuatorId::Slash)
        || is_punct(after, PunctuatorId::Percent)
        || is_punct(after, PunctuatorId::Pipe)
        || is_punct(after, PunctuatorId::Caret)
        || is_punct(after, PunctuatorId::LogicalOr)
        || is_punct(after, PunctuatorId::Equal)
        || is_punct(after, PunctuatorId::NotEqual)
        || is_punct(after, PunctuatorId::Question);
}

// `(void)int(x), 1`, `(T)int(x)`: is what precedes the type at `i` the
// parenthesised type of a C-style cast? No declaration goes on behind one, so
// `T(e)` is its operand ([expr.cast]/1). The parentheses of `if (c)` and
// `alignas(T)` belong to their keyword.
bool follows_a_cast(const Node& p, std::size_t i) {
    const Node* group = peek_prev_alive(p, i);
    if (!group || (group->kind != NodeKind::ParenGroup && group->kind != NodeKind::ParenExpr)
        || group->children.size() != 1 || !group->children[0]) return false;
    switch (group->children[0]->kind) {
        case NodeKind::BuiltinType:
        case NodeKind::QualifiedType:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::MemberPointerType:
        case NodeKind::DecltypeExpr:
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
            return paren_group_may_start_cast(p, index_alive_offset(p, i, -1));
        default:
            return false;
    }
}

// #1564 — an operand no parameter-declaration can spell, so `T(e)` has no
// function-type reading ([dcl.fct]/1: a parameter is a decl-specifier-seq
// and a declarator). `never_a_declarator`'s set, minus the binary `*` /
// `&` / `&&` (`A * b` is the parameter `b` of type `A*`), plus a nested
// functional cast over such an operand (`int(bool(7))`: `bool (7)` is no
// parameter, `bool (x)` is one).
bool never_a_parameter(const Node* e) {
    if (!e) return false;
    // `T(a, b)`: the comma separates PARAMETERS in the function-type
    // reading (#1565), so the list is none only when no element is one.
    if (e->kind == NodeKind::CommaExpr) {
        return e->children.size() == 2
            && never_a_parameter(e->children[0].get())
            && never_a_parameter(e->children[1].get());
    }
    if (e->kind == NodeKind::BinaryOp) {
        // `h<int(k * 4)>()`, `h<int(ff() * k)>()`: no type is left of the operator, or no declarator right of it.
        return (e->punct_id != PunctuatorId::Star
                && e->punct_id != PunctuatorId::Amp
                && e->punct_id != PunctuatorId::LogicalAnd)
            || (e->children.size() == 2 && e->children[0] && e->children[1]
                && (!is_type_kind(e->children[0]->kind) || never_a_declarator(e->children[1].get())));
    }
    if (e->kind == NodeKind::CallExpr && e->children.size() == 2
        && e->children[0] && e->children[1]
        && (e->children[0]->kind == NodeKind::BuiltinType
            || e->children[0]->kind == NodeKind::DecltypeExpr)
        && e->children[1]->kind == NodeKind::ArgList) {
        const auto& args = e->children[1]->children;
        return args.size() == 1 && never_a_declarator(args[0].get());
    }
    return never_a_declarator(e);
}

// #3133 — a token no declarator is ever followed by. After the
// parenthesised `(D)` of `T (D)` a declaration continues only with `;`,
// `,`, `=`, a braced initializer, `[` or `(`; an operator here
// (`int(e) + 1;`, `int(e).x`, `int(e)++;`) leaves the statement no
// declaration reading at all ([stmt.ambig]/1 applies only when it can
// be one).
bool never_follows_declarator(const Node* n) {
    if (!n || n->kind != NodeKind::TokenPunct) return false;
    switch (n->punct_id) {
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::Amp:
        case PunctuatorId::Pipe:
        case PunctuatorId::Caret:
        case PunctuatorId::LeftShift:
        case PunctuatorId::RightShift:
        case PunctuatorId::LessOperator:
        case PunctuatorId::GreaterOperator:
        case PunctuatorId::RightShiftOperator:
        case PunctuatorId::Less:
        case PunctuatorId::Greater:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual:
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
        case PunctuatorId::Spaceship:
        case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr:
        case PunctuatorId::Question:
        case PunctuatorId::Dot:
        case PunctuatorId::Arrow:
        case PunctuatorId::DotStar:
        case PunctuatorId::ArrowStar:
        case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus:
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

// `BuiltinType (args)` in expression position → `CallExpr(BuiltinType,
// ArgList)`. The C++ functional-cast / value-init shape: `int(7)`,
// `unsigned long()`, `bool(x)`, … all parse as the type followed by
// a parenthesised arg list. `func-call` won't fire here because it
// only accepts an expression-kind callee (NameRef / CallExpr / …),
// and `is_type_kind(prev)` would defer in any case to avoid eating
// declarators. `brace-construct-expr` covers the `Type{args}` form
// but not the parenthesised one.
//
// Disambiguation against `int x(7);` declarator shape: the previous
// sibling must be an expression-introducer punct (`=`, `(`, `,`,
// `?`, `:`, `return`, `,`, `{` for brace-init, …). At declaration
// scope a BuiltinType at start-of-statement is a var/func decl;
// we never fire there.
//
// CB-92 — `int x = int(7);` left loose `BuiltinType / ParenExpr`
// siblings before this rule existed; both the direct and the
// pack-expanded form `int(static_cast<int&&>(args)...)` ship in
// std headers' `construct_at` / `emplace_back` bodies.
// `(void(), 42)`, `(f(), void(), x)`: does the `void()` at `i` stand in a list with a value? Then it is no
// parameter `void (*)()` of a function; the arguments of a template stand behind an open `<`.
bool void_between_values(const Node& p, std::size_t i) {
    const Node* const front = peek_prev_alive(p, i);
    const Node* const behind = peek(p, i, 2);
    const auto ends = [](const Node* n) {
        return !n || is_punct(n, PunctuatorId::Comma) || is_punct(n, PunctuatorId::Semicolon);
    };
    if (p.kind != NodeKind::ParenGroup || p.is_pack || (!front && !behind) || !ends(front) || !ends(behind)
        || angle::find_enclosing_angle(p, i, angle::kBackFuncCallDeclarator).found) return false;
    const auto value = [](const Node& n) {
        switch (n.kind) {
            case NodeKind::IntegerLit: case NodeKind::FloatLit: case NodeKind::StringLit: case NodeKind::CharLit:
            case NodeKind::BoolLit: case NodeKind::NullPtrLit: case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp:
            case NodeKind::MemberAccess: case NodeKind::ParenExpr: return true;
            case NodeKind::CallExpr: return !n.children.empty() && n.children[0]
                && n.children[0]->kind != NodeKind::BuiltinType;   // `int(x)` may be a parameter
            case NodeKind::BinaryOp: return n.punct_id != PunctuatorId::Star && n.punct_id != PunctuatorId::Amp
                && n.punct_id != PunctuatorId::LogicalAnd && n.punct_id != PunctuatorId::Assign;
            default: return false;
        }
    };
    bool at_begin = true;
    for (const auto& c : p.children) {
        if (!c) continue;
        if (at_begin && value(*c)) return true;
        at_begin = is_punct(c.get(), PunctuatorId::Comma) || is_punct(c.get(), PunctuatorId::Semicolon)
            || c->kind == NodeKind::ExprStmt;   // of `for (…; i < 2; ++i, void())`
    }
    return false;
}

class BuiltinFunctionalCastRule : public Rule {
public:
    std::string_view name() const override { return "builtin-functional-cast"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::BuiltinType || k == NodeKind::DecltypeExpr;
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup;
    }
    // 3, not 2: the `auto(x)` leg below also inspects the sibling
    // AFTER the paren tail to rule out a declarator suffix.
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* type_node = peek(p, i);
        const Node* tail = peek(p, i, 1);
        if (!type_node) return {};
        // `s.~decltype(s)()`: the call of a destructor.
        if (i >= 2 && is_punct(peek(p, i, -1), PunctuatorId::Tilde)
            && (is_punct(peek(p, i, -2), PunctuatorId::Dot) || is_punct(peek(p, i, -2), PunctuatorId::Arrow))) return {};
        // `decltype(e)` is a Type-shape node, so the same
        // functional-cast shape can be spelled with it as the
        // destination: `decltype(a)(a)`, and — the shape #697 was
        // filed for — nested inside another decltype,
        // `decltype(decltype(a)(a) + a) b`. func-call refuses the
        // fold (the callee isn't expression-shaped) and nothing else
        // claims the pair, so the whole declaration used to be
        // dropped. The context gate below is what keeps us off the
        // declarator readings (`decltype(a) f(x);`,
        // `decltype(a) (*fp)(int);`, `new decltype(a)(x)`), which is
        // why this leg needs no extra look-behind of its own.
        // Composed argument lists have already discarded their commas:
        // adjacent children are separate arguments, never a cast pair.
        if (p.kind == NodeKind::TemplateArgList || p.kind == NodeKind::ArgList)
            return {};
        const bool is_decltype = type_node->kind == NodeKind::DecltypeExpr;
        if (!is_decltype && type_node->kind != NodeKind::BuiltinType) return {};
        if (!tail) return {};
        // A concrete builtin scalar prvalue cannot be called. A second parenthesized
        // suffix belongs to a function-pointer declarator, including
        // the init-statement of a for/if header (#2403).
        const Node* suffix = peek(p, i, 2);
        if (!is_decltype && type_node->keyword_id != KeywordId::Auto && suffix
            && (suffix->kind == NodeKind::ParenGroup
                || suffix->kind == NodeKind::ParenExpr
                || suffix->kind == NodeKind::ParamList)) return {};
        // C++23 P0849 `auto(x)` / `auto{x}` — the decay-copy spelling.
        // `auto` is a valid functional-cast destination ONLY in the
        // one-operand form: `auto()` and `auto(a, b)` are ill-formed,
        // and every other `auto (` shape in the grammar is a
        // parenthesised declarator (`auto (*fp)(int) = f;`), so we
        // fire only on a single-expression ParenExpr tail that is not
        // followed by a declarator suffix. The brace spelling
        // `auto{x}` folds through `brace-construct-expr` instead.
        const bool is_auto =
            !is_decltype && type_node->keyword_id == KeywordId::Auto;
        if (is_auto) {
            if (tail->kind != NodeKind::ParenExpr
                || tail->children.size() != 1
                || !tail->children[0]) {
                return {};
            }
            // A following paren is the function-declarator suffix of
            // `auto (*fp)(int)`; a following bracket is NOT excluded —
            // `auto(arr)[1]` (subscript the decayed copy) is P0849's
            // own motivating shape.
            const Node* after = peek(p, i, 2);
            if (after
                && (after->kind == NodeKind::ParenExpr
                    || after->kind == NodeKind::ParenGroup)) {
                return {};
            }
        }
        // `void(x)` — the value-discard functional cast. The comment
        // this replaces claimed `cast-unary-ambig` / "the existing
        // void-cast handling path" covered it; nothing did (#746).
        // `KeywordId::Void` appears in exactly one place in
        // src/parser/rules — the line below — so `void(&T::go)` left a
        // loose `BuiltinType void` beside its ParenExpr, which in turn
        // kept `decltype(void(&T::go))` from folding (decltype-expr
        // wants a ONE-child operand group) and, in a partial-spec head,
        // kept the whole `struct H<…> {…}` run unfolded.
        //
        // `void` is the one destination type that is ALSO the most
        // common declaration head, so this leg is the narrowest of the
        // three: exactly one parenthesised expression operand, and no
        // paren immediately after it. That second guard is what keeps
        // the function-pointer declarator `void (*fp)(int)` out — its
        // `(*fp)` looks like a parenthesised unary-`*` expression and
        // is only told apart by the parameter list that follows.
        // `void()` (a valid prvalue of type void) is left alone: the
        // empty-ParenGroup form is indistinguishable here from the
        // `void ()` of a function declarator.
        //
        // #3133 — except as a whole expression statement or a return
        // operand: `void();` right at the start of a statement in a
        // block is no function declarator (a declaration needs a
        // declarator-id), and neither is `return void();` — both are
        // the prvalue ([expr.type.conv]/2).
        bool void_statement = false;
        if (!is_decltype && type_node->keyword_id == KeywordId::Void
            && p.kind == NodeKind::Block && tail->kind == NodeKind::ParenGroup
            && (is_punct(peek(p, i, 2), PunctuatorId::Semicolon)
                || is_punct(peek(p, i, 2), PunctuatorId::Comma))) {
            void_statement = true;
            for (const auto& c : tail->children) {
                if (c) { void_statement = false; break; }
            }
            const Node* before = peek_prev_alive(p, i);
            if (before && !is_punct(before, PunctuatorId::Semicolon)
                && before->kind != NodeKind::Block
                && !is_substatement(before)
                && !is_kw(before, KeywordId::Return)) {
                void_statement = false;
            }
        }
        // Nor is an arm of a conditional operator, `c ? f() : void()`, or an
        // operand of the comma operator, `f(), void(), g();`; `F<int, void()>`
        // has the type.
        const Node* const in_front = peek_prev_alive(p, i);
        if (tail->kind == NodeKind::ParenGroup && tail->children.empty()
            && (is_punct(in_front, PunctuatorId::Question)
                || is_punct(in_front, PunctuatorId::Colon)
                || (is_punct(in_front, PunctuatorId::Comma) && p.kind == NodeKind::Block
                    && !angle::find_enclosing_angle(p, i, angle::kBackFuncCallDeclarator).found)
                || (type_node->keyword_id == KeywordId::Void && void_between_values(p, i)))) {
            void_statement = true;
        }
        if (!is_decltype && type_node->keyword_id == KeywordId::Void
            && !void_statement) {
            if (tail->kind != NodeKind::ParenExpr
                || tail->children.size() != 1
                || !tail->children[0]
                || !is_expr_kind(tail->children[0]->kind)) {
                return {};
            }
            const Node* after = peek(p, i, 2);
            if (after
                && (after->kind == NodeKind::ParenExpr
                    || after->kind == NodeKind::ParenGroup
                    || after->kind == NodeKind::ParamList)) {
                return {};
            }
        }

        // Tail must be ParenExpr (single arg) or ParenGroup{ArgList}
        // (multi-arg) or empty ParenGroup (value-init).
        bool is_call_tail = false;
        const Node* args_holder = nullptr;
        bool tail_is_paren_expr = false;
        if (tail->kind == NodeKind::ParenExpr) {
            is_call_tail = true;
            tail_is_paren_expr = true;
        } else if (tail->kind == NodeKind::ParenGroup) {
            if (tail->children.empty()) {
                // Empty `()` — value-init shape.
                is_call_tail = true;
            } else if (tail->children.size() == 1
                       && tail->children[0]
                       && tail->children[0]->kind == NodeKind::ArgList) {
                is_call_tail = true;
                args_holder = tail->children[0].get();
            }
        }
        if (!is_call_tail) return {};

        // Gate by context. Only fire in expression position. We
        // identify expression position by what precedes us: in
        // an ArgList / ParenGroup / BracketGroup / InitList /
        // TemplateArgList we're definitionally in an expression
        // context (the parent shape is one). For Block / ClassBody
        // / Root / NamespaceBody we need a concrete expression-
        // introducer to our left.
        const NodeKind pk = p.kind;
        bool ok_context = false;
        // Unary prefix operators are unambiguous expression introducers
        // (`!T(x)`, `-T(x)`, `~T(x)`, `+T(x)`): the result of the cast
        // is what gets fed to the unary op, so `T(x)` here MUST be a
        // functional cast / value-init, never a function-type signature.
        // Crucial in template-arg context (`bc<!bool(B::value)>`) where
        // the otherwise-ambiguous `T(QualifiedName)` shape would get
        // grabbed by `func-type-template-arg` as `FunctionType(T, ...)`.
        // CB-154 — this holds regardless of the parent kind: a
        // template-arg list that hasn't folded yet still has its
        // args sitting as loose siblings of the enclosing Root /
        // Block / ClassBody, so the unary-prefix escape hatch has
        // to be checked there too (`template<class B> struct neg :
        // bc<!bool(B::value)> {};` at namespace scope). No
        // declaration can start with a unary prefix punct, so the
        // "is this a declarator?" worry never applies.
        auto is_unary_prefix_punct = [](const Node* n) {
            if (!n) return false;
            if (n->kind != NodeKind::TokenPunct) return false;
            switch (n->punct_id) {
                case PunctuatorId::LogicalNot:
                case PunctuatorId::Tilde:
                case PunctuatorId::Minus:
                case PunctuatorId::Plus:
                    return true;
                default:
                    return false;
            }
        };
        // #701 — a BINARY operator to our left is just as unambiguous
        // an expression introducer: no declaration can continue after
        // one, so `o << int(d)` / `n % unsigned(m)` must fold here too.
        // Deliberately NOT in the set:
        //   * `*` and `&`, the two that also spell a pointer/reference
        //     declarator (`T * p(x);` is a real declaration shape);
        //   * `<` and `>`, which would race `func-type-template-arg`
        //     over the `T(name)` reading inside a template-arg list
        //     that has not folded yet (the CB-154 note above).
        auto is_binary_infix_punct = [](const Node* n) {
            if (!n) return false;
            if (n->kind != NodeKind::TokenPunct) return false;
            switch (n->punct_id) {
                case PunctuatorId::Slash:
                case PunctuatorId::Percent:
                case PunctuatorId::Pipe:
                case PunctuatorId::Caret:
                case PunctuatorId::LeftShift:
                case PunctuatorId::RightShift:
                case PunctuatorId::LessOperator:
                case PunctuatorId::GreaterOperator:
                case PunctuatorId::RightShiftOperator:
                case PunctuatorId::Equal:
                case PunctuatorId::NotEqual:
                case PunctuatorId::LessEqual:
                case PunctuatorId::GreaterEqual:
                case PunctuatorId::Spaceship:
                case PunctuatorId::LogicalAnd:
                case PunctuatorId::LogicalOr:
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
        };
        // #763 — `*` and `&` are held out of the set above because they
        // also spell a pointer/reference declarator, but that reading
        // needs a declarator NAME after the punct and our head slot is a
        // builtin type KEYWORD (or a `decltype`), which can never be
        // one: `100.0 * double(ap)` has no declaration reading at all.
        // Require an expression-shaped node before the punct, so the
        // genuine `T * p(x);` silhouette — a TYPE, not an Expr, two
        // slots back — keeps deferring exactly as before. Without this,
        // paren-expr lifted the `(ap)` first and the whole enclosing
        // declaration was stranded as loose tokens (parser.cpp's
        // `fail_pct`).
        auto is_star_amp_operator = [&](const Node* op) {
            if (!is_punct(op, PunctuatorId::Star)
                && !is_punct(op, PunctuatorId::Amp)) return false;
            const Node* before = peek(p, i, -2);
            if (before && is_expr_kind(before->kind)) return true;
            // `*decltype(p)(q)`, `return *decltype(p)(q);`: a prefix operator.
            return paren_group_may_start_cast(p, index_alive_offset(p, i, -1));
        };
        // #2744 — the one `=` that does NOT introduce an expression: the
        // default of a type template-parameter, whose operand is a
        // TYPE-ID (rule_helpers.h `is_type_param_default_slot`). A
        // lambda's template head stays loose tokens in the enclosing
        // Block or ParenGroup until the lambda folds (`[]<class T =
        // int()>() {…}`), so both gates below ask it.
        auto is_type_param_default_assign = [&]() {
            return is_type_param_default_slot(p, i);
        };
        const Node* left = peek_prev_alive(p, i);
        const bool unmatched_less = is_punct(left, PunctuatorId::Less)
            && !angle::match_forward(p, index_alive_offset(p, i, -1),
                   angle::kFwdExpressionAngle).matched;
        // #2865 — the `>` twin of `unmatched_less`. `>` is held out of
        // the binary set above because it may CLOSE a template-argument
        // list or a template-head still loose in this statement
        // (`X<T> int(b)`, `template<class T> int (f)(T);` — the CB-154
        // race). A `>` with no `<` partner to its left in the
        // statement (W4, the walk func-call asks about `Tmpl<args>
        // name(args)`) closes nothing, so it is the relational operator
        // and `int(b)` in `a > int(b)` / `int(a) > int(b)` its operand.
        const bool unmatched_greater = is_punct(left, PunctuatorId::Greater)
            && !angle::find_enclosing_angle(
                   p, index_alive_offset(p, i, -1),
                   angle::kBackFuncCallDeclarator).found;
        // #1564 — after a `<` that opens a template-argument list the
        // slot is a type-id when it can be one ([temp.arg]/2), and that
        // is why `<` stays out of the binary set above. An operand no
        // parameter can spell (`nt<int(42L)>`, `tn<char(300) + 0>`,
        // `tn<int(bool(7))>`, `V<decltype(1)(9)>`) leaves `T(e)` no
        // type-id reading, and as the operand of a less-than it is an
        // expression too: the functional cast is its only reading.
        const bool less_value_operand = is_punct(left, PunctuatorId::Less)
            && tail_is_paren_expr && tail->children.size() == 1
            && (never_a_parameter(tail->children[0].get())
                || continues_an_expression(peek(p, i, 2)));
        // #3215 — `bool c = ca < int(cb) > 0;`: the `<` is a less-than
        // (`comparison_by_operand_after_angle`), so `int(cb)` is its
        // operand, a functional cast.
        bool less_comparison = false;
        if (is_punct(left, PunctuatorId::Less)) {
            const std::size_t lt = index_alive_offset(p, i, -1);
            const angle::Match m = angle::match_forward(
                p, lt, angle::kFwdExpressionAngle);
            less_comparison = m.matched && !m.split_close
                && comparison_by_operand_after_angle(
                       p, index_alive_offset(p, lt, -1), m.close_idx);
        }
        if (i > 0
            && (is_unary_prefix_punct(peek(p, i, -1))
                || is_binary_infix_punct(peek(p, i, -1))
                || is_star_amp_operator(peek(p, i, -1))
                || unmatched_less
                || unmatched_greater
                || less_value_operand
                || less_comparison
                || follows_a_cast(p, i)
                // `throw int(x)`, `sizeof int(x)`, `co_yield int(x)`: no
                // declaration goes on behind these either.
                || is_kw(left, KeywordId::Throw)
                || is_kw(left, KeywordId::Sizeof)
                || is_kw(left, KeywordId::CoReturn)
                || is_kw(left, KeywordId::CoYield)
                || is_kw(left, KeywordId::CoAwait))) {
            ok_context = true;
        } else if (pk == NodeKind::ParenGroup
            || pk == NodeKind::BracketGroup
            || pk == NodeKind::ArgList
            || pk == NodeKind::InitList
            || pk == NodeKind::TemplateArgList) {
            // `if (int v = 5; int(z) > 1)`, `for (; int(z) > i; ++i)`: the
            // condition or the third expression of a header.
            const bool condition = starts_condition(p, i);
            if (i == 0 || condition) {
                // #3132 — the init-statement of a `for` / `if` /
                // `switch` header starts a statement, so [stmt.ambig]/1
                // reads `T(D)` followed by what only a declaration can
                // continue with as a declaration: `for (int(i) = 0; …)`
                // declares `i` (`paren-declarator` drops the group).
                const Node* after = peek(p, i, 2);
                const bool declares =
                    (condition || is_statement_header(p))
                    && tail_is_paren_expr
                    && tail->children.size() == 1
                    && !never_a_declarator(tail->children[0].get())
                    && after
                    // `auto(x)` is a copy, `auto(x) = e` declares.
                    && (type_node->keyword_id != KeywordId::Auto || is_punct(after, PunctuatorId::Assign)
                        || is_punct(after, PunctuatorId::Colon))
                    && (condition ? continues_condition_declaration(*after)
                        : is_punct(after, PunctuatorId::Assign)
                          || is_punct(after, PunctuatorId::Semicolon)
                          || is_punct(after, PunctuatorId::Comma)
                          || after->kind == NodeKind::InitList
                          || after->kind == NodeKind::Block);
                ok_context = !declares;
            } else {
                const Node* prev = peek(p, i, -1);
                // #2744 — `=`, `?` and `:` introduce an expression
                // here exactly as they do at Block scope below: the
                // initializer of a declaration in a for / if / switch /
                // while header (`for (int i = int(n) - 1; …)`,
                // `if (int a = int(n); …)`), a default argument, a
                // lambda init-capture (`[x = int(n)]`), and either arm
                // of a parenthesised conditional (`(c ? int(n) : 1)`).
                // No declarator can continue after any of the three,
                // and a ParenGroup never holds a raw `(` or a
                // `return`, which is why only these three of the
                // Block set below are mirrored. The function-type
                // readings (`int (*p)(int)`, `int(int)`) are refused
                // above or never reach a call-shaped tail. A TYPE-ID
                // can follow `=` too — a type template-parameter's
                // default (`([]<class T = int()>() {…})()`) — and
                // `is_type_param_default_assign` excludes it here and
                // in the Block branch alike.
                if (prev && is_punct(prev, PunctuatorId::Comma)) {
                    ok_context = true;
                } else if (is_unary_prefix_punct(prev)) {
                    ok_context = true;
                } else if ((is_punct(prev, PunctuatorId::Assign)
                            && !is_type_param_default_assign())
                           || is_punct(prev, PunctuatorId::Question)
                           || is_punct(prev, PunctuatorId::Colon)) {
                    ok_context = true;
                }
            }
        } else if (pk == NodeKind::Block
                   || pk == NodeKind::ClassBody
                   || pk == NodeKind::Root
                   || pk == NodeKind::NamespaceBody) {
            if (i > 0) {
                const Node* prev = peek(p, i, -1);
                if (prev) {
                    if ((is_punct(prev, PunctuatorId::Assign)
                         && !is_type_param_default_assign())
                        || is_punct(prev, PunctuatorId::LeftParen)
                        || is_punct(prev, PunctuatorId::Comma)
                        || is_punct(prev, PunctuatorId::Question)
                        || is_punct(prev, PunctuatorId::Colon)
                        || is_kw(prev, KeywordId::Return)
                        // `case bool(3):` — a constant-expression
                        // ([stmt.label]/1), never a declaration.
                        || is_kw(prev, KeywordId::Case)
                        // `requires bool(E);`, a nested requirement
                        // ([expr.prim.req.nested]/1), is one as well.
                        || is_kw(prev, KeywordId::Requires)) {
                        ok_context = true;
                    }
                }
            }
            // A requirement `int(x);` ([expr.prim.req.simple]) is no declaration.
            if (pk == NodeKind::Block && p.paren_decl_ambiguous) {
                const Node* before = peek_prev_alive(p, i);
                if (!before || is_punct(before, PunctuatorId::Semicolon) || before->kind == NodeKind::Block
                    || is_substatement(before)) ok_context = true;
            }
            // #2732 — a raw Block is either a compound statement or a
            // braced-init-list whose `init-list` fold is still pending
            // (`int x{int(v)};`, `P p = {int(v), 3};`, `f({int(v)})`).
            // The [stmt.ambig] declaration reading of `T(e)` exists only
            // in the first: a declaration statement starting here needs
            // its `;` somewhere to our right inside this Block, and so
            // does every other statement that could follow it. With no
            // `;` and no folded statement after us, the Block cannot be
            // a statement sequence, so `T(e)` is an initializer-clause
            // ([dcl.init.general]/1) — an explicit type conversion in
            // functional notation ([expr.type.conv]/1). A raw nested
            // Block is a later element (`{int(v), {1}}`), not evidence
            // either way. The function-declarator suffix `T (f)(int)`
            // was already refused above.
            if (!ok_context && pk == NodeKind::Block
                && (i == 0 || !peek_prev_alive(p, i))) {
                bool statement_after = false;
                for (std::size_t k = i + 1; k < p.children.size(); ++k) {
                    const Node* c = p.children[k].get();
                    if (!c) continue;
                    if (is_punct(c, PunctuatorId::Semicolon)
                        || (c->kind != NodeKind::Block
                            && is_substatement(c))) {
                        statement_after = true;
                        break;
                    }
                }
                if (!statement_after) ok_context = true;
            }
            // #3122 — the START of a statement: [stmt.ambig]/1 makes
            // `T(e);` a declaration only when it CAN be one, i.e. when
            // `e` can be read as a declarator. `void(0);`,
            // `void(L{});`, `int(p->v);` cannot, so each is an
            // expression statement whose expression is the functional
            // cast ([expr.type.conv]/2). Left unfolded, the type keyword
            // stayed a loose statement (`unsupported statement kind:
            // BuiltinType`). The operand must be PROVEN no declarator
            // (`never_a_declarator`): `int(x);`, `void(*p);`,
            // `void(g());` stay the declarations they are.
            // The substatement of a still-loose `if (c)` / `while (c)` /
            // `for (…)` / `switch (c)` starts one too.
            auto after_control_header = [&]() {
                if (!left || (left->kind != NodeKind::ParenExpr
                              && left->kind != NodeKind::ParenGroup)) {
                    return false;
                }
                const Node* kw = peek(p, i, -2);
                if (is_kw(kw, KeywordId::Constexpr)) kw = peek(p, i, -3);
                return is_kw(kw, KeywordId::If) || is_kw(kw, KeywordId::While)
                    || is_kw(kw, KeywordId::For)
                    || is_kw(kw, KeywordId::Switch);
            };
            // #3133 — two more statements with no declaration reading:
            // an EMPTY group (`void();`, `int();` — a value-initialised
            // prvalue, [expr.type.conv]/2; `T ()` names no declarator)
            // and an operand followed by an operator no declarator can
            // precede (`int(e) + 1;`).
            bool empty_tail = tail->kind == NodeKind::ParenGroup;
            for (const auto& c : tail->children) {
                if (c) { empty_tail = false; break; }
            }
            const bool no_declaration =
                empty_tail
                || (tail_is_paren_expr && tail->children.size() == 1
                    && (never_a_declarator(tail->children[0].get())
                        || never_follows_declarator(peek(p, i, 2))));
            if (!ok_context && pk == NodeKind::Block && !is_decltype
                && no_declaration
                && (!left || is_punct(left, PunctuatorId::Semicolon)
                    || left->kind == NodeKind::Block
                    || is_substatement(left)
                    || is_kw(left, KeywordId::Else)
                    || is_kw(left, KeywordId::Do)
                    || after_control_header())) {
                ok_context = true;
            }
        }
        if (!ok_context) return {};

        auto rep = fresh(NodeKind::CallExpr, *type_node, *tail);
        rep->children.push_back(std::move(p.children[i]));
        auto arg_list = std::make_unique<Node>();
        arg_list->kind = NodeKind::ArgList;
        arg_list->start_loc = tail->start_loc;
        arg_list->end_loc = tail->end_loc;
        if (tail_is_paren_expr) {
            if (!tail->children.empty() && tail->children[0]) {
                arg_list->children.push_back(
                    std::move(p.children[index_alive_offset(p, i, 1)]
                              ->children[0]));
            }
        } else if (args_holder) {
            arg_list->children = std::move(
                p.children[index_alive_offset(p, i, 1)]
                    ->children[0]->children);
        }
        rep->children.push_back(std::move(arg_list));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_builtin_functional_cast_rule() {
    return std::make_unique<BuiltinFunctionalCastRule>();
}
