#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"
#include "parser/rules/intrinsic_names.h"

#include <cassert>

using namespace rules;

namespace {

// Wave d08 — the callee of a call written with a QUALIFIED operator-
// function-id: `B::operator=(o)`, `N::operator+(a, b)`,
// `Y::operator delete[](p, n)`, `decltype(l)::operator()(40)`, and the
// member forms `d.B::operator=(4)` / `this->B::operator=(o)`. The
// qualified-name rule keeps the OperatorName leaf (an out-of-line
// definition `B& B::operator=(…)` and `using B::operator=;` need it),
// but in a CALL it is an id-expression, so it gets the NameRef spelling
// the unqualified (#655), `::`-qualified (#2300 T7d-2b) and
// member (#622) forms already get — the string key scope-builder files
// operator functions under, which qualified lookup, the resolver and
// the IR call paths all key on. Without it the QualifiedName reached
// them with a text-less leaf and the call resolved to nothing
// ("call target unresolved: B::<OperatorName>"). A conversion-function-
// id keeps its OperatorName (`conversion-op-decl` reads an out-of-line
// `S::operator int()` head through a CallExpr), as does a literal
// operator.
void spell_qualified_operator_callee(Node& callee) {
    Node* qn = &callee;
    // #2659 — `(N::operator+)(a, b)`: the parentheses change nothing
    // about the id-expression they hold.
    while (qn->kind == NodeKind::ParenExpr && qn->children.size() == 1
           && qn->children[0]) {
        qn = qn->children[0].get();
    }
    bool member = false;
    if (qn->kind == NodeKind::MemberAccess && qn->children.size() == 2
        && qn->children[1]) {
        qn = qn->children[1].get();
        member = true;
    }
    if (qn->kind != NodeKind::QualifiedName || qn->children.size() < 2) return;
    NodePtr& leaf = qn->children.back();
    if (!leaf || leaf->kind != NodeKind::OperatorName) return;
    // `o.A::operator int()` — behind an object expression the name is no
    // definition head, so the conversion-function-id gets the NameRef the
    // unqualified member form has (member_access.cpp): the target tree
    // stays under it and the resolver spells its text.
    if (member && conv_target_of_operator_name(*leaf)) {
        auto name = fresh(NodeKind::NameRef, *leaf, *leaf);
        name->children.push_back(std::move(leaf));
        leaf = std::move(name);
        return;
    }
    const std::string_view text = spell_operator_function_id(*leaf);
    if (text.empty()) return;
    auto name = fresh(NodeKind::NameRef, *leaf, *leaf);
    name->text = text;
    leaf = std::move(name);
}

// #2939 — `x.operator=(y)` and `p->operator=(y)` with one argument
// ARE the assignment expression `x = y` / `*p = y`: `operator=` is
// only ever a non-static member function ([over.ass]/1) and a class
// type has no built-in assignment candidate ([over.built]), so
// [over.match.oper]/2-3 make the two spellings one overload resolution
// over the receiver class's `operator=` set — the implicitly-declared
// copy and move assignment included, which hide every base `operator=`
// ([class.copy.assign]/8). The named form used to walk the bases on
// its own member-call road (`d.operator=(3)` ran a hidden `B::operator=
// (int)` instead of `D(3)`'s move assignment) and found no
// implicitly-declared operator at all ("method not found" for a class
// whose pair is trivial); the operator form answers both (#2935).
// `p->operator=(y)` is `*p = y`. The `*` carries `is_named_assign`: where `p`
// has a class type, its `operator->` gives the pointer and not its `operator*`
// (`resolve_arrow_receiver`, overload.cpp).
NodePtr assignment_of_named_assign_call(NodePtr& callee, NodePtr& args) {
    if (!callee || callee->kind != NodeKind::MemberAccess
        || callee->children.size() != 2 || !callee->children[0]
        || !callee->children[1]) return nullptr;
    const Node& member = *callee->children[1];
    if (member.kind != NodeKind::NameRef || member.text != "operator=")
        return nullptr;
    if (!args || args->kind != NodeKind::ArgList || args->children.size() != 1
        || !args->children[0]
        || args->children[0]->kind == NodeKind::PackExpansion) return nullptr;
    NodePtr lhs;
    if (callee->punct_id == PunctuatorId::Dot) {
        lhs = std::move(callee->children[0]);
    } else if (callee->punct_id == PunctuatorId::Arrow) {
        lhs = fresh(NodeKind::UnaryOp, *callee->children[0], *callee->children[0]);
        lhs->punct_id = PunctuatorId::Star;
        lhs->is_named_assign = true;
        lhs->children.push_back(std::move(callee->children[0]));
    } else {
        return nullptr;
    }
    auto rep = fresh(NodeKind::BinaryOp, *lhs, *args);
    rep->punct_id = PunctuatorId::Assign;
    rep->is_named_assign = true;
    rep->children.push_back(std::move(lhs));
    rep->children.push_back(std::move(args->children[0]));
    return rep;
}

// Kinds that can ONLY be a type — a lone one of these inside `( )` is
// never an expression, so `paren-expr` never lifts it and `arg-list`
// never sees a comma to group on. NameRef / QualifiedName / TemplateId
// / DecltypeExpr are deliberately excluded: those are expression-shaped
// too and already fold through the ordinary paths.
inline bool is_type_only_kind(NodeKind k) {
    return k == NodeKind::BuiltinType
        || k == NodeKind::PointerType
        || k == NodeKind::MemberPointerType
        || k == NodeKind::ReferenceType
        || k == NodeKind::ArrayType
        || k == NodeKind::QualifiedType
        || k == NodeKind::FunctionType;
}

// `ParamList` of unnamed type parameters → the same intrinsic
// type-argument list, but claimed by `param-list` first because every
// slot looked like an unnamed parameter (`__is_same(int, int)`).
// Report the shape so func-call can re-read it as an ArgList.
inline bool is_unnamed_type_param_list(const Node& pl) {
    if (pl.kind != NodeKind::ParamList || pl.children.empty()) return false;
    for (const auto& c : pl.children) {
        if (!c || c->kind != NodeKind::ParamDecl) return false;
        if (c->children.size() != 1) return false;
        if (!c->children[0] || !is_type_kind(c->children[0]->kind)) return false;
    }
    return true;
}

// #3003 — a TYPE TRAIT intrinsic (`__is_*` / `__has_*` /
// `__reference_*`): every argument is a type-id, never an expression
// (the `__builtin_*` family takes expressions, so it is not one).
inline bool is_type_trait_callee_name(std::string_view s) {
    auto has_prefix = [s](std::string_view p) {
        return s.size() > p.size() && s.compare(0, p.size(), p) == 0;
    };
    return has_prefix("__is_") || has_prefix("__has_")
        || has_prefix("__reference_");
}

// One argument of a trait's argument list, as the raw indices of its
// nodes in the group: one node, or a function type-id `T ops… ( params )`
// — the return type's head, its `*` / `&` / `&&` declarator operators,
// the parameter group.
struct TraitArgSlot {
    std::vector<std::size_t> nodes;
};

// #3003 — `__is_same(F, int(int))`, `__is_same(F2, void())`: a
// FUNCTION type-id in a trait's argument list. No rule folds it there —
// `func-type-template-arg` needs a template-argument `<`, and an
// expression `int(int)` does not exist — so the list never became an
// ArgList / ParamList and the call stayed loose tokens. Split the
// group's slots on its top-level commas: a lone node is one argument;
// `T ops… ( params )` with `T` a type no expression can spell as a
// callee (`int`, `const int`, `int*`, `int&`, `int C::*`), `ops` the
// return type's still-loose `*` / `&` / `&&` (`const int*(long)`: the
// pointer declarator only folds before a `,` / `)`), and a parameter
// group (empty, a ParamList, an all-type ArgList, or one type) is a
// function type. True only when at least one function type is there;
// every other shape is left to `arg-list` / `param-list`.
// #3081 — `__is_same(int(N* p), int(N*))`: a function type-id whose
// only parameter is a NAMED pointer / reference to a bare-name class is
// the #713 vexing silhouette, so nothing composes it as a type, and
// `builtin-functional-cast` — which cannot see that its group is a
// trait's argument list — folded it into the cast
// `CallExpr(int, ArgList(BinaryOp(*, N, p)))` before we run. A trait's
// argument is a type-id, never an expression, so that cast is read
// back as the function type it spells ([dcl.fct]/3, /5: the parameter
// name does not change the type).
bool is_trait_vexing_function_cast(const Node& n) {
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2
        || !n.children[0] || !n.children[1]) {
        return false;
    }
    const NodeKind hk = n.children[0]->kind;
    if (hk != NodeKind::BuiltinType && hk != NodeKind::QualifiedType) {
        return false;
    }
    const Node& args = *n.children[1];
    return args.kind == NodeKind::ArgList && args.children.size() == 1
        && is_vexing_param_binop(args.children[0].get());
}

bool split_trait_function_type_args(const Node& group,
                                    std::vector<TraitArgSlot>& out) {
    out.clear();
    bool any_function_type = false;
    std::vector<std::size_t> cur;
    auto param_group = [](const Node& pg) {
        // #3081 — `const int(N* p)`: the lone named class-pointer
        // parameter, lifted to `ParenExpr(BinaryOp(*, N, p))`
        // (`take_param_list_from` decodes it, #2822).
        if (is_vexing_param_paren_expr(&pg)) return true;
        if (pg.kind != NodeKind::ParenGroup || pg.is_pack) return false;
        const Node* sole = nullptr;
        std::size_t alive = 0;
        for (const auto& c : pg.children) {
            if (c) { ++alive; sole = c.get(); }
        }
        if (alive == 0) return true;
        if (alive != 1) return false;
        if (sole->kind == NodeKind::ParamList) return true;
        if (sole->kind == NodeKind::ArgList) {
            for (const auto& a : sole->children) {
                if (!reads_as_type_id(a.get())) return false;
            }
            return !sole->children.empty();
        }
        return is_type_kind(sole->kind);
    };
    auto flush = [&]() -> bool {
        if (cur.size() == 1) {
            const Node& n = *group.children[cur[0]];
            if (!is_type_kind(n.kind) && !is_expr_kind(n.kind)) return false;
        } else if (cur.size() >= 2) {
            const Node& head = *group.children[cur.front()];
            const NodeKind hk = head.kind;
            if (!is_type_kind(hk) || hk == NodeKind::PackExpansion) return false;
            for (std::size_t m = 1; m + 1 < cur.size(); ++m) {
                const Node* op = group.children[cur[m]].get();
                if (!is_punct(op, PunctuatorId::Star)
                    && !is_punct(op, PunctuatorId::Amp)
                    && !is_punct(op, PunctuatorId::LogicalAnd)) return false;
            }
            if (!param_group(*group.children[cur.back()])) return false;
            any_function_type = true;
        } else {
            return false;
        }
        out.push_back({cur});
        cur.clear();
        return true;
    };
    for (std::size_t k = 0; k < group.children.size(); ++k) {
        const Node* c = group.children[k].get();
        if (!c) continue;
        if (is_punct(c, PunctuatorId::Comma)) {
            if (!flush()) return false;
            continue;
        }
        cur.push_back(k);
    }
    if (!flush()) return false;
    return any_function_type;
}

// #2164 — is the declarator at `i` preceded, past any function /
// constructor decl-specifier keywords, by the closing `>` of a
// still-unfolded `template < … >` head (angle::closes_template_head)?
bool follows_unfolded_template_head(const Node& p, std::size_t i) {
    std::size_t k = i;
    for (;;) {
        const std::size_t prev = index_alive_offset(p, k, -1);
        if (prev == static_cast<std::size_t>(-1)) return false;
        const Node* n = p.children[prev].get();
        if (n && n->kind == NodeKind::TokenKw) {
            switch (n->keyword_id) {
                case KeywordId::Explicit:
                case KeywordId::Constexpr:
                case KeywordId::Consteval:
                case KeywordId::Inline:
                case KeywordId::Static:
                case KeywordId::Virtual:
                case KeywordId::Friend:
                case KeywordId::Extern:
                    k = prev;
                    continue;
                default:
                    return false;
            }
        }
        return angle::closes_template_head(p, prev);
    }
}

// Does the group hold an operand that no parameter-declaration spells:
// `(1000)`, `(a + 1)`, `(x, 2)`? `(A)`, `(A* p)`, `(A, B)` and `(As..., ...)` may
// be the parameters of a function type.
bool holds_a_computed_argument(const Node* group) {
    if (!group || (group->kind != NodeKind::ParenExpr
                   && group->kind != NodeKind::ParenGroup)) return false;
    const auto computed = [](const Node* a) {
        return a && is_expr_kind(a->kind) && !is_type_kind(a->kind)
            && a->kind != NodeKind::FoldExpr && a->kind != NodeKind::PackExpansion
            && !is_vexing_param_binop(a) && !is_function_param_call(a);
    };
    for (const auto& c : group->children) {
        if (c && c->kind == NodeKind::ArgList) {
            for (const auto& a : c->children)
                if (computed(a.get())) return true;
        } else if (computed(c.get())) {
            return true;
        }
    }
    return false;
}

// `struct S<R(A)>`: is `R(A)` here surely an expression? No type-id starts with a
// parenthesis or an object, and none goes on with an operator, a `?`, a `.` or a
// further group: `struct S<f(k) - 6>`, `struct S<(P)(k)>`. An `&` or `&&` is one
// only before an operand: `struct S<R(A) &>` has a function type.
bool is_computed_first_argument(const Node& p, std::size_t i) {
    const NodeKind callee = peek(p, i)->kind;
    if (!is_type_kind(callee) && callee != NodeKind::NameRef
        && callee != NodeKind::QualifiedName && callee != NodeKind::TemplateId) return true;
    const Node* next = peek(p, i, 2);
    if (!next) return false;
    if (next->kind == NodeKind::ParenGroup || next->kind == NodeKind::ParenExpr
        || next->kind == NodeKind::BracketGroup) return true;
    if (next->kind != NodeKind::TokenPunct) return false;
    switch (next->punct_id) {
        case PunctuatorId::Question:
        case PunctuatorId::Dot:
        case PunctuatorId::Arrow:
            return true;
        case PunctuatorId::Greater:
        case PunctuatorId::RightShift:
            return false;
        case PunctuatorId::Amp:
        case PunctuatorId::LogicalAnd: {
            const Node* operand = peek(p, i, 3);
            return operand && operand->kind != NodeKind::TokenPunct
                && operand->kind != NodeKind::NoexceptExpr
                && operand->kind != NodeKind::NoexceptSpec
                && !is_kw(operand, KeywordId::Noexcept);
        }
        default:
            return op_precedence(next->punct_id) > 0;
    }
}

// `Expr <tail>` → CallExpr, where `tail` is one of these call shapes:
//   - empty `ParenGroup` (zero args)
//   - `ParenGroup{ArgList}` (≥2 args, already grouped by `arg-list`)
//   - `ParenExpr` (single arg, lifted by `paren-expr`)
//   - intrinsic callee only: `ParenGroup{Type}` /
//     `ParenGroup{ParamList of unnamed types}` (type arguments)
// We normalise to `CallExpr(callee, ArgList)`. Two guards:
//   - parent is ClassBody → defer (declaration context, not call).
//   - preceding sibling is BuiltinType → defer to func-def/func-decl.
class FuncCallRule : public Rule {
public:
    std::string_view name() const override { return "func-call"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // `for (B<1 | 2> v(1), w(3); …)`: declarators of a declaration
        // whose type is still to be folded (angle_roles.h).
        if (operand_waits_for_list(p, i) || follows_comma_after_raw_list(p, i)) return {};
        if (declared_with_late_template_id(p, i)) return {};
        // Only fire in horizontal source-order containers. Without
        // this, after `binary-op` folds `(a) + (b)` into a BinaryOp,
        // func-call sees `[ParenExpr, ParenExpr]` inside the BinaryOp
        // and incorrectly produces a call.
        // Exception: ClassBody is not a sequence kind (declarators
        // there share the `Name(params)` silhouette with calls), but
        // in an in-class-init context — a static / member var-decl
        // init slot following `=` — the call shape is unambiguous.
        // Allow func-call to fire when the immediately-preceding
        // sibling is the `=` punct token. Without this, complex
        // class-body inits like `static constexpr T v = f(N) + 1;`
        // never fold their CallExpr (the bare NameRef survives, and
        // the trailing `(...)` is misclassified as a stray
        // ParenExpr / ParenGroup), blocking `<ratio>`-style gcd-
        // based static normalization.
        if (!is_sequence_kind(p.kind)) {
            // Exception: ClassBody is not a sequence kind (declarators
            // there share the `Name(params)` silhouette with calls), but
            // in an in-class-init context — a static / member var-decl
            // init slot — calls are unambiguous. Detect the context by
            // walking back through prior siblings looking for a `=`
            // punct token (the init separator). Stop on `;`, `{`, `}`,
            // or any AlreadyClaimed declaration kind that would
            // terminate the previous decl. Without this, complex
            // class-body inits like
            // `static constexpr T v = f(N) + 1;` /
            // `static constexpr T v = N + f(N);` never fold their
            // CallExpr (the bare NameRef survives, and the trailing
            // `(...)` is misclassified as a stray ParenExpr / ctor
            // declarator), blocking `<ratio>`-style gcd-based static
            // normalization.
            //
            // The walk is `in_class_member_initializer` (rule_helpers.h),
            // shared with `subscript-expr` (#3046).
            //
            // #2680 — a type-trait INTRINSIC is never a declarator-id
            // (`__is_same` names no member, ctor or type), so in a class
            // body `__is_same(T, int)` is the call: the unparenthesised
            // trailing requires-clause of a member, `int g() requires
            // __is_same(T, int) { … }`, which clang and g++ accept as a
            // primary expression there. Left unfolded, the member was
            // never declared.
            const Node* callee = peek(p, i);
            const bool intrinsic_call = p.kind == NodeKind::ClassBody
                && callee && callee->kind == NodeKind::NameRef
                && is_intrinsic_callee_name(callee->text);
            if (!intrinsic_call && !in_class_member_initializer(p, i)) return {};
        }
        // Never inside an `ArgList`. `arg-list` only fires once the
        // whole `( … )` folds into complete `Expr , Expr` elements, so
        // two adjacent ArgList children are two separate ARGUMENTS,
        // never a callee and its argument list. Without this,
        // `f(a, (b))` reads the second argument as a call `a(b)` and
        // the outer call loses an argument (#274).
        //
        // That refusal is only sound while the invariant holds, and it
        // was asserted in prose and enforced nowhere (#482). Every
        // ArgList producer (arg-list, func-call's own type-argument
        // shapes, builtin-functional-cast, mem-init-list, var-decl's
        // direct-init split, template-id-ambig) pushes complete
        // elements, so a raw token here means a producer regressed and
        // an argument is about to be silently swallowed. Assertions are
        // live in the default build; fail loudly instead.
        if (p.kind == NodeKind::ArgList) {
            assert([&] {
                for (const auto& c : p.children) {
                    if (!c) continue;  // tombstone
                    if (!is_expr_kind(c->kind) && !is_type_kind(c->kind)) {
                        return false;
                    }
                }
                return true;
            }() && "ArgList element is not a complete expression/type");
            return {};
        }
        const Node* callee = peek(p, i);
        const Node* tail = peek(p, i, 1);
        if (!callee || !is_expr_kind(callee->kind)) return {};
        // CB-189(b) — defer when the slot to our left is a `decltype`
        // keyword. `decltype (e) (init)` is a value-init shape: the
        // first ParenExpr belongs to `decltype` (forming
        // `DecltypeExpr(e)`), the second is the init arg for a `new`
        // or functional-cast. Without the defer, func-call eagerly
        // folds `(e)(init)` as a call, leaving `decltype` stranded.
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (is_kw(prev, KeywordId::Decltype)) return {};
            // A callee directly behind `.` / `->` is a MEMBER name —
            // the call folds on top of the MemberAccess, never
            // standalone. Usually member-access (higher priority,
            // earlier position) claims the triple first, but when the
            // receiver only becomes expr-shaped mid-pass
            // (`typeid(int).hash_code()` — TypeidExpr folds at
            // position 0, then the same left-to-right scan reaches
            // `hash_code ( )` before member-access ever sees the new
            // receiver), firing here strands the receiver and the
            // dot. #626.
            if (is_punct(prev, PunctuatorId::Dot)
                || is_punct(prev, PunctuatorId::Arrow)) {
                return {};
            }
            // One slot further out: `decltype ( … ) name ( params )`.
            // The paren to our left still belongs to the unfolded
            // `decltype`, so this is a function declarator with a
            // decltype return type, not a call. Defer until
            // decltype-expr folds the pair into a DecltypeExpr — the
            // is_type_kind look-behind below then keeps us away for
            // good. Without this, func-call (registered ahead of
            // decltype-expr) claims `name(params)` first and the
            // whole definition never folds (#628).
            if (prev && (prev->kind == NodeKind::ParenGroup
                         || prev->kind == NodeKind::ParenExpr)
                && is_kw(peek(p, i, -2), KeywordId::Decltype)) {
                return {};
            }
        }
        // Look-behind: a type-shaped thing immediately to our left
        // means this isn't a call but a function declarator — defer
        // to func-def / func-decl. Covers ordinary `int f(...)`,
        // user-typed return `MyType f(...)`, pointer return
        // `int* f(...)`, reference `int& f(...)`, qualified
        // `const int* C::method(...)`, etc.
        // The 3-arg `peek` returns null when NO alive sibling remains
        // to our left (every slot back to 0 tombstoned), so the result
        // must be null-checked before `->kind` (#314). Today the driver
        // keeps that from happening — a firing always installs its
        // replacement AT the start index and only tombstones slots
        // ABOVE it, so slot 0 is alive whenever `i > 0` — but the
        // invariant lives in the commit path, not here.
        const Node* left_of_call = (i > 0) ? peek(p, i, -1) : nullptr;
        if (left_of_call && is_type_kind(left_of_call->kind)) return {};
        // Guard: `if (a) (b)++;` — the paren at `i` is the CONDITION of
        // a control-flow head, and the paren that follows it opens the
        // braceless BODY. Reading the pair as callee + argument list
        // strands the keyword (the `TokenKw` then lowers to a
        // Placeholder and traps at run time — #1055). This is the same
        // question the other look-behind rules ask about a paren they
        // are about to claim, so it uses the same table and the same
        // walk (`condition_keyword_before`, rule_helpers.h, #1017).
        // One-sided by construction: it only refuses when the callee is
        // itself a ParenExpr AND a condition keyword sits behind it, so
        // `f(a)(b)`, `x(a)++` and `if (a) (f)(1)` — whose callee `(f)`
        // has the CONDITION paren, not the keyword, to its left — all
        // still fold as calls.
        if (callee->kind == NodeKind::ParenExpr && i > 0
            && condition_keyword_before(p, i, -1)) {
            return {};
        }
        // #2164 — `template < … > [decl-specifiers] Name ( … )`: the
        // `>` behind the callee (past any decl-specifier keywords)
        // closes a TEMPLATE-HEAD the template-param-list rule has not
        // folded yet, because a default still needs the expression
        // rules (`template<class T, class X = decltype(1)> V(T&& t)`,
        // `template<class T, int N = sizeof(T)> explicit W(T& t)`). A
        // template-head is followed by a declaration ([temp.pre]/1),
        // so `Name(…)` is a declarator, never a call. In a ClassBody
        // the default's `=` has already read as an in-class init
        // above, so this is the refusal that holds there; claiming the
        // constructor declarator as a call lost the member template.
        if (follows_unfolded_template_head(p, i)) return {};
        // Look-behind: a `>` immediately to our left that's the
        // closing punctuator of a still-unfolded template-arg-list
        // also means this is a declarator, not a call. The
        // template-id-typed rule typically folds `Name<args>` before
        // func-call sees the surrounding shape, but a template-arg
        // list with a function-pointer argument
        // (`Holder<int(*)(int)> h(dbl)`) carries unfolded sub-shapes
        // (PointerType-wrapped FunctionType) that delay the fold —
        // by the time TemplateId can form, func-call may have
        // already claimed `h(dbl)`. Walk back from `>` to its
        // matching `<` and check the slot before for a NameRef /
        // QualifiedName head; if so, the construct is a var-decl
        // direct-init shape `Tmpl<args> name(args)` and func-call
        // should defer. Restricted to declaration-scope parents
        // (Root / NamespaceBody / Block / ClassBody) — inside a
        // ParenGroup (`if (y < 0 && x > foo())`), the surrounding
        // `<` / `>` are comparison operators, not a template head.
        // CB-129.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Greater)
            && (p.kind == NodeKind::Root
                 || p.kind == NodeKind::NamespaceBody
                 || p.kind == NodeKind::Block
                 || p.kind == NodeKind::ClassBody)) {
            // Walk W4 of #318 — the shared angle walk starting from
            // the `>` at our left (start_depth 1: find ITS partner),
            // stopping at `;` / `{` / `}`, counting `>>` as two, and
            // requiring a NameRef / QualifiedName head.
            const angle::Enclosing e = angle::find_enclosing_angle(
                p, i - 1, angle::kBackFuncCallDeclarator);
            if (e.found
                && angle::head_matches(e.head, angle::kHeadNameOrQualified)) {
                return {};
            }
        }
        // CB-169 — partial-spec head `class C<R(A)>` has its
        // template arg `R(A)` parsed as a value call `R(A)`
        // because the surrounding `<` / `>` are bare punctuators.
        // Defer only when the SHAPE is unambiguously a partial-
        // spec head: the slot two-back is a NameRef preceded by
        // `class` / `struct` (the class-decl-head silhouette).
        // Restricted to that exact shape so legitimate trait
        // intrinsic calls inside other template-arg contexts
        // (`bool_constant<__is_trivially_constructible(T, const
        // T&)>`) keep folding as CallExpr.
        // `struct S<h(1000)>` has a call: no parameter is a literal. So does
        // `struct S<h(C::v) - 6>`: no function type goes on with a `-`.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Less)
            && i >= 3) {
            const Node* head = peek(p, i, -2);
            const Node* class_kw = peek(p, i, -3);
            if (head && head->kind == NodeKind::NameRef
                && class_kw && class_kw->kind == NodeKind::TokenKw
                && (class_kw->keyword_id == KeywordId::Class
                     || class_kw->keyword_id == KeywordId::Struct)
                && !holds_a_computed_argument(tail)
                && !is_computed_first_argument(p, i)) {
                return {};
            }
        }
        // `F<T(U) const>`, `class V = T(U) noexcept`: a function type. Not without a `<` in front:
        // `bool b = f(1) & noexcept(c), d;` (#3421).
        if (tail && (is_punct(left_of_call, PunctuatorId::Less)
                     || is_punct(left_of_call, PunctuatorId::Comma)
                     || is_punct(left_of_call, PunctuatorId::Assign))
            && function_qualifiers_end_slot(p, index_alive_offset(p, i, 2))
            && (is_punct(left_of_call, PunctuatorId::Less)
                || angle::find_enclosing_angle(p, i, angle::kBackTypenameArgument).found)) return {};
        // A `~` immediately to our left means we're inside a dtor
        // shape (`~Name(...)` in-class, or `Class::~Name(...)` out-
        // of-line). Defer ONLY in contexts where a dtor declaration is
        // valid — ClassBody, decl scope (Root / NamespaceBody) — or
        // when prev-prev is `::` (out-of-line definition). In a Block
        // body, `~Name(...)` is `~(Name(...))` bitwise-not of a call.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Tilde)) {
            // `s.~decltype(s)()`: the call of a destructor.
            if (i >= 2 && (is_punct(peek(p, i, -2), PunctuatorId::Dot)
                           || is_punct(peek(p, i, -2), PunctuatorId::Arrow))) return {};
            const bool dtor_ctx = (p.kind == NodeKind::ClassBody
                || is_decl_scope_kind(p.kind)
                || (i >= 2
                     && is_punct(peek(p, i, -2),
                                   PunctuatorId::ScopeResolution)));
            if (dtor_ctx && !tilde_is_complement(p, index_alive_offset(p, i, -1))) return {};
        }
        // `Type :: f(...)` — the callee `f` is the member half of a
        // nested-name-specifier whose head hasn't folded into the
        // QualifiedName yet. That happens when the head is a
        // template-id with a dependent arithmetic arg (`G<I-1>::f()`):
        // `G<I-1>` folds LATE, so func-call would claim the bare `f()`
        // first and strand the `::`, dropping the qualification (the
        // call then resolves to an unqualified `f` — the primary's, a
        // Placeholder at runtime). Defer so `qualified-name` combines
        // `Type::f` first; func-call fires on the resulting
        // QualifiedName next pass. (For a concrete head like `G<2>` the
        // QualifiedName usually forms before func-call even looks, so
        // this only kicks in for the late-folding template-id case.)
        if (i >= 2
            && is_punct(peek(p, i, -1), PunctuatorId::ScopeResolution)) {
            const Node* nns_head = peek(p, i, -2);
            // Accept a folded head (NameRef / QualifiedName / TemplateId)
            // OR a still-unfolded template-id closer (`>` / `>>`): when
            // the head's `<…>` carries a dependent arithmetic arg it
            // folds LATE, so at this point `G < I-1 >` is still raw and
            // the slot before `::` is the closing `>`. Either way the
            // `f` belongs to a qualified name, not an unqualified call.
            // (A leading global `::f()` has a keyword / punctuator
            // before the `::`, so it is left to func-call.)
            if (nns_head
                && (nns_head->kind == NodeKind::NameRef
                    || nns_head->kind == NodeKind::QualifiedName
                    || nns_head->kind == NodeKind::TemplateId
                    || is_punct(nns_head, PunctuatorId::Greater)
                    || is_punct(nns_head, PunctuatorId::RightShift))) {
                return {};
            }
        }
        // Multi-declarator list: `Type a<init>, b(…), c(…);` — a
        // post-comma `b(…)` / `c(…)` is a DECLARATOR, not a call.
        // func-call would otherwise fold each into a bare CallExpr,
        // stranding the comma so `multi-decl` (which needs a NameRef
        // after the comma) never splits the declaration, and the whole
        // declaration is then dropped — every name in it undeclared.
        // `int a = 1, b(2);` / `int a, b(2);` lost it until #779; a
        // parenthesised FIRST declarator, `int (*p)(), (*q)();`, until
        // #2646 (the splitter re-emits `int` in front of what it
        // thinks is the next declarator and finds a CallExpr there).
        // The walk and its one-sided rules: rule_helpers.h.
        // #2873 — an intrinsic's name is never a declarator. The walk
        // crosses a still-unfolded `<`, so in `static constexpr int v =
        // sz<int, __underlying_type(S)>::value;` it read the template
        // argument's `,` as the declaration's, the call was left
        // unfolded, and `func-type-template-arg` made it a FunctionType.
        if (comma_continues_declaration(p, i)
            && !(callee->kind == NodeKind::NameRef
                 && is_intrinsic_callee_name(callee->text))) return {};
        // The base type a list splitter put in front of the next
        // declarator is no callee: `T x = 1, (*q)[2] = p;`.
        if (type_continues_declaration(p, i)
            || only_a_declaration_fits(p, i)) return {};
        if (!tail) return {};
        // #2733 — the FIRST declarator of the same list when the
        // declaration's type is a bare name: `T (*p)() = one, x = 2;`
        // in a template body. `grouped-declarator` claims the single
        // `T (*p)() = one;` in the skeleton but leaves a list to the
        // splitter `func-pointer-decl`, which runs after us — so
        // `T(*p)` folded as a call and the declaration dissolved. At
        // statement start, `Name (declarator)(…) =` is the declaration
        // [stmt.ambig] makes it; `f(*p)();` (a `;` after the group) and
        // `f(*p)(), g();` (a comma expression) stay calls.
        if ((callee->kind == NodeKind::NameRef
             || callee->kind == NodeKind::QualifiedName
             || callee->kind == NodeKind::TemplateId)
            && is_parenthesised_declarator(tail)
            // Only where main already read `Name (declarator)(…) = …`
            // as a declaration: a block / namespace / class body, NOT a
            // statement header and NOT right after a label's `:` — there
            // `f(*p)() = 4;` stays the call-and-assign it was.
            && is_declaration_container(p) && !is_statement_header(p)
            && !is_punct(peek(p, i, -1), PunctuatorId::Colon)) {
            const Node* params = peek(p, i, 2);
            const Node* after = peek(p, i, 3);
            // Only `=` decides it: after a `,` the group may as well be
            // a comma expression (`f(*p)(), g();` calls f), so that
            // shape stays a call.
            if (params && params->kind == NodeKind::ParenGroup
                && is_punct(after, PunctuatorId::Assign)
                && type_starts_statement(p, i)) return {};
        }

        // An intrinsic's argument slots hold type-ids, so neither
        // `paren-expr` (single arg) nor `arg-list` (needs a comma, and
        // loses to `param-list` when every slot is an unnamed type)
        // hands us the usual `ArgList` shape. `__is_class(int)` and
        // `__is_same(int, int)` therefore never folded at all: the
        // NameRef and the ParenGroup stayed loose siblings, which
        // silently dropped the enclosing statement (a `static_assert`
        // over them vanished, i.e. always "passed"). Recognise the two
        // type-argument shapes for an intrinsic callee only, and only
        // outside a declarator ParenGroup (`is_pack`, set by
        // `close_frame`).
        const bool intrinsic_callee =
            callee->kind == NodeKind::NameRef
            && is_intrinsic_callee_name(callee->text);
        bool type_arg_tail = false;
        bool type_param_list_tail = false;
        std::vector<TraitArgSlot> fn_type_slots;

        bool is_call_tail = false;
        if (tail->kind == NodeKind::ParenExpr) {
            is_call_tail = true;
        } else if (tail->kind == NodeKind::ParenGroup) {
            if (tail->children.empty()) {
                is_call_tail = true;
            } else if (tail->children.size() == 1
                       && tail->children[0]->kind == NodeKind::ArgList) {
                is_call_tail = true;
            } else if (intrinsic_callee && !tail->is_pack
                       && tail->children.size() == 1
                       && tail->children[0]) {
                // #3003 — a lone `decltype(e)` is a type-id here too:
                // nothing lifts `(decltype(n))` into a ParenExpr.
                if (is_type_only_kind(tail->children[0]->kind)
                    || tail->children[0]->kind == NodeKind::DecltypeExpr) {
                    is_call_tail = true;
                    type_arg_tail = true;
                } else if (is_unnamed_type_param_list(*tail->children[0])) {
                    is_call_tail = true;
                    type_param_list_tail = true;
                }
            } else if (intrinsic_callee && !tail->is_pack
                       && is_type_trait_callee_name(callee->text)
                       && split_trait_function_type_args(*tail,
                                                         fn_type_slots)) {
                is_call_tail = true;
            }
        }
        if (!is_call_tail) return {};

        auto rep = fresh(NodeKind::CallExpr, *callee, *tail);
        rep->children.push_back(std::move(p.children[i]));
        spell_qualified_operator_callee(*rep->children[0]);
        if (!fn_type_slots.empty()) {
            Node& group = *p.children[index_alive_offset(p, i, 1)];
            auto list = fresh(NodeKind::ArgList, *tail, *tail);
            for (const TraitArgSlot& s : fn_type_slots) {
                if (s.nodes.size() == 1) {
                    list->children.push_back(
                        std::move(group.children[s.nodes[0]]));
                    continue;
                }
                NodePtr ret = std::move(group.children[s.nodes.front()]);
                for (std::size_t m = 1; m + 1 < s.nodes.size(); ++m) {
                    const Node& op = *group.children[s.nodes[m]];
                    NodePtr wrap = fresh(is_punct(&op, PunctuatorId::Star)
                                             ? NodeKind::PointerType
                                             : NodeKind::ReferenceType,
                                         *ret, op);
                    if (wrap->kind == NodeKind::ReferenceType) {
                        wrap->punct_id = op.punct_id;   // `&` / `&&`
                    }
                    wrap->children.push_back(std::move(ret));
                    ret = std::move(wrap);
                }
                Node& params = *group.children[s.nodes.back()];
                auto fnt = fresh(NodeKind::FunctionType, *ret, params);
                fnt->children.push_back(std::move(ret));
                fnt->children.push_back(take_param_list_from(params));
                list->children.push_back(std::move(fnt));
            }
            rep->children.push_back(std::move(list));
        } else if (type_arg_tail) {
            auto list = fresh(NodeKind::ArgList, *tail, *tail);
            list->children.push_back(
                std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            rep->children.push_back(std::move(list));
        } else if (type_param_list_tail) {
            auto list = fresh(NodeKind::ArgList, *tail, *tail);
            Node& pl = *p.children[index_alive_offset(p, i, 1)]->children[0];
            for (auto& pd : pl.children) {
                list->children.push_back(std::move(pd->children[0]));
            }
            rep->children.push_back(std::move(list));
        } else if (tail->kind == NodeKind::ParenExpr) {
            auto list = fresh(NodeKind::ArgList, *tail, *tail);
            list->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            rep->children.push_back(std::move(list));
        } else if (tail->children.empty()) {
            rep->children.push_back(fresh(NodeKind::ArgList, *tail, *tail));
        } else {
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        }
        // #3081 — whichever path built the argument list (the split
        // above, `arg-list`, a lone `ParenExpr`), a trait's argument
        // that arrived as the cast `int(N* p)` is the function type.
        if (intrinsic_callee && is_type_trait_callee_name(callee->text)
            && rep->children.size() == 2 && rep->children[1]
            && rep->children[1]->kind == NodeKind::ArgList) {
            for (auto& arg : rep->children[1]->children) {
                // `__is_same(void(int()), D)`: so is one whose parameters
                // read as casts and subscripts.
                if (arg && !is_type_kind(arg->kind) && reads_as_type_id(arg.get()))
                    arg = take_type_id(std::move(arg));
                if (!arg || !is_trait_vexing_function_cast(*arg)) continue;
                auto fnt = fresh(NodeKind::FunctionType, *arg, *arg);
                fnt->children.push_back(std::move(arg->children[0]));
                fnt->children.push_back(
                    make_vexing_param_list(*arg->children[1]->children[0]));
                arg = std::move(fnt);
            }
        }
        if (NodePtr assign = assignment_of_named_assign_call(rep->children[0],
                                                             rep->children[1])) {
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(assign)};
        }
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_func_call_rule() { return std::make_unique<FuncCallRule>(); }
