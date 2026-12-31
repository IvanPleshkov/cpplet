#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// The head of a PARENTHESISED declarator — the `(*fp)` of
// `(*fp)(void)`, the `(*ap)` / `(&ra)` of `(*ap)[3]` — always reaches
// us lifted to `ParenExpr(UnaryOp(*|&, NameRef))`. #567.
bool is_paren_declarator_head(const Node* d) {
    if (!d || d->kind != NodeKind::ParenExpr || d->children.size() != 1) {
        return false;
    }
    // #2733 — a CHAIN of ptr-operators, as `func-pointer-decl` takes
    // it: `(**pp)`, `(&&r)`, `(*&rp)`.
    const Node* inner = d->children[0].get();
    if (!inner || inner->kind != NodeKind::UnaryOp) return false;
    while (inner && inner->kind == NodeKind::UnaryOp
           && (inner->punct_id == PunctuatorId::Star
               || inner->punct_id == PunctuatorId::Amp
               || inner->punct_id == PunctuatorId::LogicalAnd)
           && inner->children.size() == 1) {
        inner = inner->children[0].get();
    }
    return inner && inner->kind == NodeKind::NameRef;
}

// A definition of a member of a class or namespace, `int S::a, S::b;`,
// stands in a namespace. The header of a template that has not folded yet
// lies there flat (`template < int L , N::T A >`), and it is no declaration.
bool may_define_members(const Node& p, std::size_t i) {
    if (p.kind != NodeKind::Root && p.kind != NodeKind::NamespaceBody) return false;
    for (long off = -1;; --off) {
        const Node* const n = peek(p, i, off);
        if (!n || is_punct(n, PunctuatorId::Semicolon) || n->kind == NodeKind::FuncDef) return true;
        if (is_punct(n, PunctuatorId::Less)) return false;
    }
}

// `Type Name1 [= Init1] , Name2 [= Init2] , ... ;` — multi-declarator
// declaration. We split off the LEADING `Type Name [= Init]` into a
// VarDecl and re-emit `Type, Name2, ...` for the next iteration to
// pick up (either by this rule again, or by ordinary var-decl when
// only one declarator remains).
//
// The re-emitted type is the declaration's BASE type — the layers the
// leading declarator contributed (`*`, `&`, `[N]`) are peeled back off
// — so `q` in `int *p, q;` is a plain `int`, per the standard.
class MultiDeclRule : public Rule {
public:
    std::string_view name() const override { return "multi-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef || k == NodeKind::QualifiedName; }
    // #809 — the third slot this rule really matches is `,` / `=` /
    // an InitList / a direct-init paren. The Expr kinds below are NOT
    // shapes `apply()` accepts; they are here to put this rule into the
    // driver's dirty-window "caring set" for expression kinds.
    //
    // The driver derives that set from positions 0..2 only
    // (`rule_accepts_anywhere_`, driver.cpp), but in the shape
    // `Type Name = Init , …` the initialiser sits at position +3 —
    // outside the window. So when `binary-op` folded the initialiser of
    // the FIRST declarator (`int a = x + y, b = …;`), no dirty window
    // was ever pushed for us, our forward-only scan cursor had already
    // passed the declaration head, and binary-op — which reaches the
    // `=` as soon as the higher-precedence operand collapses — claimed
    // it as an assignment. The declaration then dissolved: `int` was
    // stranded and every name it declared went missing. Widening a
    // dispatcher filter is the only lever a rule has over that set, and
    // it is the safe direction (extra `apply()` calls that decline;
    // the driver only checks the opposite mistake).
    bool accepts_third_kind(NodeKind k) const override { return k == NodeKind::TokenPunct || k == NodeKind::InitList || k == NodeKind::ParenGroup || k == NodeKind::ParenExpr || is_expr_kind(k); }
    bool accepts_third_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Comma || pid == PunctuatorId::Assign; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody || k == NodeKind::Block || k == NodeKind::ParenGroup || k == NodeKind::Root || k == NodeKind::NamespaceBody; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        // Restrict to simple base types, plus the three compound kinds
        // a LEADING declarator can already have produced before we run
        // (`int *p, q` / `int a[2], b` / `int &r = x, y`). Those get
        // peeled back to the declaration's base type below. Inside a
        // ParenGroup the compound-sibling guard further down bails on
        // exactly these kinds, so the widening is inert in param
        // lists. #489.
        switch (t->kind) {
            case NodeKind::BuiltinType:
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::QualifiedType:
            case NodeKind::DecltypeExpr:
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::ArrayType:
            case NodeKind::MemberPointerType:  // #3093
                break;
            default:
                return {};
        }
        const Node* name = peek(p, i, 1);
        // `int S::a = 1, S::b = 2;`: members defined outside their class.
        if (!name || !(name->kind == NodeKind::NameRef
                       || (name->kind == NodeKind::QualifiedName && may_define_members(p, i)))) return {};

        // Locate the comma that ends the first declarator. Two shapes:
        //   `Type Name , …`
        //   `Type Name = Init , …`
        //   `Type Name { … } , …`  (InitList)
        // All raw positions are computed alive-aware so tombstones
        // between the relevant siblings don't confuse the math.
        std::size_t comma_idx;
        std::size_t init_idx = SIZE_MAX;
        const bool copy_init = is_punct(peek(p, i, 2), PunctuatorId::Assign);
        const Node* third = peek(p, i, 2);
        if (!third) return {};
        if (is_punct(third, PunctuatorId::Comma)) {
            comma_idx = index_alive_offset(p, i, 2);
        } else if (is_punct(third, PunctuatorId::Assign)) {
            const Node* e = peek(p, i, 3);
            if (!e || !is_expr_kind(e->kind)) return {};
            const Node* c = peek(p, i, 4);
            if (!is_punct(c, PunctuatorId::Comma)) return {};
            init_idx = index_alive_offset(p, i, 3);
            comma_idx = index_alive_offset(p, i, 4);
        } else if (third->kind == NodeKind::InitList) {
            const Node* c = peek(p, i, 3);
            if (!is_punct(c, PunctuatorId::Comma)) return {};
            init_idx = index_alive_offset(p, i, 2);
            comma_idx = index_alive_offset(p, i, 3);
        } else if ((third->kind == NodeKind::ParenGroup
                    && third->children.size() == 1
                    && third->children[0]
                    && third->children[0]->kind == NodeKind::ArgList)
                   || third->kind == NodeKind::ParenExpr) {
            // Direct-init `Type Name(a, b) , …` (multi-arg ParenGroup
            // {ArgList}) or `Type Name(a) , …` (single-arg ParenExpr).
            // Same shapes `var-decl` treats as direct-init; the
            // `ArgList` / `ParenExpr` payload is unambiguously a value
            // list (a func declarator would carry a ParamList instead),
            // so this is `Type a(…), b(…)`, not `Type f(…), g(…)`.
            // Splitting here also wins the race against `func-call`,
            // which would otherwise fold the post-comma `b(…)` into a
            // bare CallExpr and strand the declaration.
            const Node* c = peek(p, i, 3);
            if (!is_punct(c, PunctuatorId::Comma)) return {};
            init_idx = index_alive_offset(p, i, 2);
            comma_idx = index_alive_offset(p, i, 3);
        } else {
            return {};
        }

        // Confirm the wider shape is a multi-declarator by requiring a
        // declarator immediately after the comma. Without this, a
        // stray `,` (e.g. a comma expression in init position) could
        // trip the rule. A bare NameRef is the plain case; the
        // folded-expression silhouettes (`*p`, `b[3]`) are the #489
        // case and get rebuilt into `Type NameRef` in this same
        // firing, because nothing downstream would recognise them.
        //
        // Both extensions stay out of ParenGroup: a param list never
        // contains a bare post-comma declarator (`f(int *p, q)` is not
        // C++), and inside a call's argument group the silhouettes are
        // ordinary expressions.
        // A semicolon (possibly already consumed by expr-stmt) proves
        // this is a statement header, not a function parameter list.
        // Its init-statement admits the same declarators as a block.
        const bool decl_scope = p.kind != NodeKind::ParenGroup
            || is_statement_header(p);
        const Node* next_name = peek(p, comma_idx, 1);
        if (!next_name) return {};

        // A declarator past the first comma that the expression rules
        // reached first — `*p`, `b[3]`, `c(2)`, `*p(&q)`, `&r{q}`,
        // `(b) = 2` — and, for the last one, `expr-stmt` after them
        // (#489: `int n, **pp, *np;` takes two `unary-prefix` firings to
        // build `**pp`, and in that gap `*np ;` becomes an ExprStmt).
        // `match_later_declarator` (rule_helpers.h) owns the silhouette.
        LaterDeclarator later =
            decl_scope ? match_later_declarator(next_name) : LaterDeclarator{};
        if (later.qualified && !may_define_members(p, i)) later = {};
        // `(b) [2]`, `(d) (5)`, `(e) {1}` with the suffix still raw: once
        // the base type stands in front, `paren-declarator` unwraps the
        // name ([dcl.meaning.general]/5). A `(*p)` head stays with the
        // paren-declarator arms below.
        const Node* after_next = peek(p, comma_idx, 2);
        const bool next_is_paren_name =
            later.matched && next_name->kind == NodeKind::ParenExpr
            && next_name->children[0]->kind == NodeKind::NameRef
            && after_next
            && (after_next->kind == NodeKind::BracketGroup
                || after_next->kind == NodeKind::ParenGroup
                || after_next->kind == NodeKind::ParenExpr
                || after_next->kind == NodeKind::InitList
                || after_next->kind == NodeKind::Block);
        // A PARENTHESISED declarator — `(*fp)(void)`, `(*ap)[3]`,
        // `(&ra)[3]`. The rules that own these shapes,
        // `func-pointer-decl` (261) and `array-pointer-decl` (270),
        // both run AHEAD of this one and will claim the declarator
        // whole on the next pass — all they need is the declaration's
        // base type sitting in front of it, which our split re-emits.
        // So unlike the `*p` / `b[3]` silhouettes above we do not
        // rebuild the type here.
        //
        // It arrives intact — `ParenExpr` followed by its `(params)` /
        // `[N]` — because `func-call` and `subscript-expr` recognise the
        // declaration to its left and defer (`comma_continues_declaration`,
        // rule_helpers.h). An `(*ap)[3]` that did fold to
        // `SubscriptExpr(ParenExpr, 3)` is a `later` declarator. #567.
        // The trailing group is the witness that tells `(*fp)(void)`
        // from a parenthesised `(*q)`, which needs no other rule.
        bool next_is_paren_declarator = false;
        // The pointer-to-member-function spelling, `(A::*p)(…)`, never
        // lifts to a ParenExpr (paren-expr wants ONE expression child),
        // so its head stays the raw `(Class::*Name)` group;
        // `member-func-pointer-decl` (ahead of us) claims the
        // declarator once the base type sits in front of it. Same
        // witness as the intact fn-ptr form: its `(params)` group. #2646.
        bool member_form = false;
        if (decl_scope
            && match_member_ptr_declarator(*next_name, &member_form)) {
            const Node* trailer = peek(p, comma_idx, 2);
            next_is_paren_declarator =
                trailer && trailer->kind == NodeKind::ParenGroup;
        } else if (decl_scope && is_paren_declarator_head(next_name)) {
            const Node* trailer = peek(p, comma_idx, 2);
            next_is_paren_declarator =
                trailer && (trailer->kind == NodeKind::ParenGroup
                            || trailer->kind == NodeKind::BracketGroup);
        }
        // #2781 — a post-comma declarator whose ptr-operator carries a
        // cv-qualifier: `int q = 42, *const p = &q;`. `unary-prefix`
        // cannot fold `*const p` (the `const` sits between the `*` and
        // its would-be operand), so the run arrives as raw `*` / cv
        // tokens, and nothing to its left is a type for `pointer-type`
        // or `qualified-type-const` to grow from. Collect the run here
        // and build the pointer layers in this same firing, as the
        // folded silhouettes above are rebuilt. What FOLLOWS the run
        // may meanwhile have folded as an expression — there is no
        // type to its left either — so the tail is a NameRef, a
        // #489 folded declarator (`*const *p`), an `=` BinaryOp over
        // one of those (`*const p = &q, …`), a call for a parenthesised
        // initializer (`*const p(&q)`, #2807), or any of these swallowed
        // by `expr-stmt` when it is the last declarator. `&&` never folds
        // as a prefix operator either (`int a = 1, &&r = 2;`).
        std::vector<std::size_t> cv_run;  // raw indices, source order
        std::size_t cv_tail_idx = SIZE_MAX;
        if (decl_scope && (is_punct(next_name, PunctuatorId::Star)
                           || is_punct(next_name, PunctuatorId::LogicalAnd))) {
            bool saw_raw_op = false;
            for (long off = 1;; ++off) {
                const std::size_t at = index_alive_offset(p, comma_idx, off);
                if (at == static_cast<std::size_t>(-1)) {
                    cv_run.clear();
                    break;
                }
                const Node* n = p.children[at].get();
                if (is_punct(n, PunctuatorId::Star)) {
                    cv_run.push_back(at);
                    continue;
                }
                if (is_kw(n, KeywordId::Const) || is_kw(n, KeywordId::Volatile)
                    || is_punct(n, PunctuatorId::LogicalAnd)) {
                    saw_raw_op = true;
                    cv_run.push_back(at);
                    continue;
                }
                if (saw_raw_op && match_later_declarator(n).matched) {
                    cv_tail_idx = at;
                } else {
                    cv_run.clear();
                }
                break;
            }
        }

        // #3093 — a post-comma POINTER-TO-MEMBER declarator:
        // `int S::*dx = &S::x, S::*dy = &S::y;`. `member-pointer-type`
        // only folds `S::*` with a type to its left, so after the comma
        // the run stays `S :: * dy` — or arrives with the expression
        // rules' work already done on it (`S :: UnaryOp(*, dy)`, its
        // `= init` folded on top as an assignment, the last declarator
        // swallowed by `expr-stmt`). The `*` right after `::` is the
        // member ptr-operator; what it applies to is an ordinary
        // declarator (`*p`, `p[2]`, a name), rebuilt over
        // `MemberPointerType(base, S)` in this same firing.
        std::size_t mp_cls_idx = SIZE_MAX;   // the class-name
        std::size_t mp_star_idx = SIZE_MAX;  // a raw member `*`, if any
        std::size_t mp_tail_idx = SIZE_MAX;  // declarator [= init] [;]
        if (decl_scope
            && (next_name->kind == NodeKind::NameRef
                || next_name->kind == NodeKind::QualifiedName
                || next_name->kind == NodeKind::TemplateId)
            && is_punct(peek(p, comma_idx, 2), PunctuatorId::ScopeResolution)) {
            const Node* after_sep = peek(p, comma_idx, 3);
            if (is_punct(after_sep, PunctuatorId::Star)) {
                if (match_later_declarator(peek(p, comma_idx, 4)).matched) {
                    mp_star_idx = index_alive_offset(p, comma_idx, 3);
                    mp_tail_idx = index_alive_offset(p, comma_idx, 4);
                }
            } else if (match_later_declarator(after_sep).matched) {
                // The member `*` folded as a unary: it must be the
                // outermost operator of the declarator.
                const Node* core = after_sep;
                if (core->kind == NodeKind::ExprStmt) core = core->children[0].get();
                if (core->kind == NodeKind::BinaryOp) core = core->children[0].get();
                if (core->kind == NodeKind::UnaryOp
                    && core->punct_id == PunctuatorId::Star) {
                    mp_tail_idx = index_alive_offset(p, comma_idx, 3);
                }
            }
            if (mp_tail_idx != SIZE_MAX) {
                mp_cls_idx = index_alive_offset(p, comma_idx, 1);
            }
        }

        if (next_name->kind != NodeKind::NameRef
            && mp_tail_idx == SIZE_MAX
            && cv_tail_idx == SIZE_MAX
            && !later.matched
            && !next_is_paren_declarator
            && !(p.kind == NodeKind::ClassBody
                 && is_punct(next_name, PunctuatorId::Colon))) return {};

        // A post-comma ARRAY declarator can also arrive fully unfolded:
        // `struct S { int a, b[2]; };` at class / namespace scope,
        // where nothing turned `b[2]` into a SubscriptExpr.
        // `array-type` cannot rescue the `Type Name [N]` residue we
        // would otherwise leave behind — by the time we fire it has
        // already scanned past this position — so collect the
        // dimensions here and fold them in the same firing. #489.
        std::vector<std::size_t> next_dims;
        if (decl_scope && is_declarator_name(next_name)) {
            for (long off = 2;; ++off) {
                const std::size_t at = index_alive_offset(p, comma_idx, off);
                if (at == static_cast<std::size_t>(-1)) break;
                const Node& bg = *p.children[at];
                if (bg.kind != NodeKind::BracketGroup) {
                    // Same terminators `array-type` accepts after the
                    // last dimension. Anything else means this is not
                    // a declarator; fall back to the plain split.
                    if (!next_dims.empty()
                        && !(is_punct(&bg, PunctuatorId::Semicolon)
                             || is_punct(&bg, PunctuatorId::Comma)
                             || is_punct(&bg, PunctuatorId::Assign))) {
                        next_dims.clear();
                    }
                    break;
                }
                // Dimension shape `array-type` accepts: empty
                // (incomplete array) or a single expression. Anything
                // else — an attribute, a lambda capture — is not a
                // declarator.
                if (bg.children.size() > 1
                    || (bg.children.size() == 1
                        && !is_expr_kind(bg.children[0]->kind))) {
                    next_dims.clear();
                    break;
                }
                next_dims.push_back(at);
            }
        }

        // Param-list disambiguation. Inside a ParenGroup the shape
        // `Type Name1, Name2 …` reads ambiguously as either:
        //   - `int a, b;`         — multi-declarator (split needed)
        //   - `T1 a, T2 b`        — param list (`T2` IS a type-name
        //                            that the parser hasn't recognised
        //                            yet, so it shows as a bare
        //                            NameRef here)
        // Two-NameRefs-after-the-comma is the smoking gun for the
        // second case — multi-declarators only put a Name (and
        // optional initialiser) between commas. Look one further:
        // `Name TypeNamePeek` after the comma means
        // `Name1, Type Name2 …` — bail.  This guard would over-
        // restrict outside a ParenGroup (e.g. `int a, b *c;` at
        // namespace scope is ill-formed but we still want to leave
        // it alone), so we only consult it inside ParenGroup.
        //
        // CB-141: a `...` after the next declarator name
        // (`T t, Rest... rest`) is a parameter PACK — that shape only
        // occurs in a function parameter list, never a multi-
        // declaration. Bail so `param-list` folds the whole ParenGroup
        // once the (possibly compound) leading param type has formed.
        // Without this, when the first param is a pointer/cv type that
        // takes extra skeleton passes to assemble, `multi-decl` wins
        // the race on the interior `T t, Rest...` and mis-splits the
        // param list, leaving the function unregistered.
        // #2452 — the same smoking gun OUTSIDE a ParenGroup: a template
        // parameter list whose header has not folded yet sits flat in its
        // parent (`template < int L , T A = f ( 1 ) >` at namespace scope),
        // and `int L , T A` read as the multi-declarator `int L, T;` broke
        // the header for good (the class template vanished, every use of
        // it named an uninstantiated primary). A post-comma declarator
        // NAME followed by another name is no multi-declarator anywhere
        // (`int a, b c;` is ill-formed), so this never refuses a split a
        // valid declaration needs.
        if (p.kind != NodeKind::ParenGroup && next_name->kind == NodeKind::NameRef) {
            const Node* after_name = peek(p, comma_idx, 2);
            if (after_name && after_name->kind == NodeKind::NameRef) return {};
        }
        if (p.kind == NodeKind::ParenGroup && !is_statement_header(p)) {
            // #809 — `is_pack` on a ParenGroup is the prefold
            // declarator silhouette (CB-104 operator head, CB-194
            // `Type Name (`, #484 ctor head, #763 lambda): the group
            // is PROVEN a parameter list, and a parameter list is
            // never a multi-declarator. The heuristics below only
            // exist because that proof is usually absent; when it is
            // present, take it.
            if (p.is_pack) return {};
            const Node* after_name = peek(p, comma_idx, 2);
            if (after_name
                && (after_name->kind == NodeKind::NameRef
                    || is_punct(after_name, PunctuatorId::Ellipsis))) {
                return {};
            }
            // #809 — the same smoking gun one fold later. A DEFAULT
            // ARGUMENT (`, size_type pos = 0`) reaches us as
            // `NameRef` + `BinaryOp(=)` once binary-op has claimed the
            // `pos = 0`, so the two-NameRefs test above misses it and
            // we would split `Type sv, size_type` off as a second
            // declarator — dissolving the whole function. A genuine
            // multi-declarator cannot look like this: its post-comma
            // `b = 2` folds to ONE `BinaryOp`, which lands in
            // `next_name` and is rejected above.
            if (after_name && after_name->kind == NodeKind::BinaryOp
                && after_name->punct_id == PunctuatorId::Assign) {
                return {};
            }
            // CB-178 — broader param-list signal: any sibling in the
            // ParenGroup that's a compound type node (`T&`, `T*`,
            // `T[N]`, function-pointer-typed param, qualified type,
            // …) can only appear in type position, which means this
            // ParenGroup is a function parameter list, not a multi-
            // declarator. Bail so `param-list` folds the whole list
            // once. Without this guard, `bool f(T& e, T d, O, O)`
            // had `multi-decl` claim the `T d, O` slice and drop the
            // method entirely from the substituted class instance.
            for (const auto& c : p.children) {
                if (!c) continue;
                switch (c->kind) {
                    case NodeKind::ReferenceType:
                    case NodeKind::PointerType:
                    case NodeKind::ArrayType:
                    case NodeKind::MemberPointerType:
                    case NodeKind::FunctionType:
                    case NodeKind::ParamDecl:
                        return {};
                    default:
                        break;
                }
            }
        }

        // Build VarDecl for the first declarator.
        auto vd = fresh(NodeKind::VarDecl, *t, *p.children[comma_idx]);
        vd->declaration_continues = true;
        vd->children.push_back(std::move(p.children[i]));
        vd->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        if (init_idx != SIZE_MAX) {
            NodePtr init = std::move(p.children[init_idx]);
            // `int a[2](1, 2), b;`: an array from a list in parentheses.
            if (!copy_init && vd->children[0]->kind == NodeKind::ArrayType && is_parenthesized_initializer(init.get()))
                init = list_from_parentheses(std::move(init));
            if (copy_init) init = take_copy_initializer(*vd->children[0], std::move(init));
            vd->children.push_back(std::move(init));
        }
        // Clone the DECLARATION's base type for the remaining
        // declarators — not the leading declarator's decorated one.
        const Node* base_type = peel_declarator_layers(vd->children[0].get());
        NodePtr cloned;
        NodePtr rebuilt_name;
        std::vector<NodePtr> unfolded;
        std::size_t last_idx = comma_idx;
        if (mp_tail_idx != SIZE_MAX) {
            // #3093 — `S::*` over the base, then the declarator it
            // applies to.
            auto mpt = fresh(NodeKind::MemberPointerType, *base_type,
                             *p.children[mp_cls_idx]);
            mpt->children.push_back(deep_copy(*base_type));
            mpt->children.push_back(std::move(p.children[mp_cls_idx]));
            rebuild_later_declarator(*mpt, std::move(p.children[mp_tail_idx]),
                                     cloned, rebuilt_name, unfolded,
                                     /*skip_outer_star=*/mp_star_idx == SIZE_MAX);
            last_idx = mp_tail_idx;
        } else if (cv_tail_idx != SIZE_MAX) {
            // #2781 — wrap the base left to right, the nesting
            // `pointer-type` + `qualified-type-const` give the leading
            // declarator: `* const * volatile` is
            // `QualifiedType(volatile, PointerType(QualifiedType(const,
            // PointerType(base))))`.
            NodePtr ty = deep_copy(*base_type);
            for (std::size_t at : cv_run) {
                const Node& tok = *p.children[at];
                const bool star = is_punct(&tok, PunctuatorId::Star);
                const bool rref = is_punct(&tok, PunctuatorId::LogicalAnd);
                auto wrap = fresh(star   ? NodeKind::PointerType
                                  : rref ? NodeKind::ReferenceType
                                         : NodeKind::QualifiedType,
                                  *ty, tok);
                if (rref) wrap->punct_id = PunctuatorId::LogicalAnd;
                else if (!star) wrap->keyword_id = tok.keyword_id;
                wrap->children.push_back(std::move(ty));
                ty = std::move(wrap);
            }
            rebuild_later_declarator(*ty, std::move(p.children[cv_tail_idx]),
                                     cloned, rebuilt_name, unfolded);
            last_idx = cv_tail_idx;
        } else if (later.matched && !later.plain && !next_is_paren_declarator
                   && !next_is_paren_name) {
            const std::size_t decl_idx = index_alive_offset(p, comma_idx, 1);
            rebuild_later_declarator(*base_type,
                                     std::move(p.children[decl_idx]), cloned,
                                     rebuilt_name, unfolded);
            last_idx = decl_idx;
        } else if (!next_dims.empty()) {
            // Wrap the base from the RIGHTMOST dimension inward — the
            // same nesting `array-type` produces for `int m[3][4]`.
            NodePtr arr = deep_copy(*base_type);
            for (auto it = next_dims.rbegin(); it != next_dims.rend(); ++it) {
                Node& bg = *p.children[*it];
                auto wrap = fresh(NodeKind::ArrayType, *arr, bg);
                wrap->children.push_back(std::move(arr));
                if (!bg.children.empty()) {
                    wrap->children.push_back(std::move(bg.children[0]));
                }
                arr = std::move(wrap);
            }
            cloned = std::move(arr);
            rebuilt_name =
                std::move(p.children[index_alive_offset(p, comma_idx, 1)]);
            last_idx = next_dims.back();
        } else {
            cloned = deep_copy(*base_type);
        }

        // Modifier propagation across declarators: in
        //   `constexpr int a = 1, b = 2;`
        // the `constexpr` is a sibling of the leading `Type Name`,
        // not yet wrapped in a DeclModifierList (decl-modifier runs
        // after us in priority order). After we split off the first
        // declarator, the remaining `Type Name2 = …` chunk would
        // otherwise lose the modifier — decl-modifier wraps only the
        // first VarDecl, leaving the second bare. So we replay clones
        // of every contiguous leading modifier-keyword as trailing-
        // extras immediately before the cloned Type. The duplicates
        // re-enter the parent at the same logical position, so
        // decl-modifier wraps the next VarDecl identically on the
        // following pass. The fn-ptr / array-pointer splitters share
        // this helper — one keyword set for all three (#567).
        std::vector<NodePtr> mod_clones = clone_leading_decl_modifiers(p, i);

        RuleResult r;
        r.consumed = last_idx + 1 - i;
        r.replacement = std::move(vd);
        if (mod_clones.empty()) {
            r.trailing = std::move(cloned);
        } else {
            // `trailing` is inserted first, `trailing_extra` splays
            // after it — so the leading modifier goes into `trailing`,
            // the rest into `trailing_extra` ending with the Type.
            r.trailing = std::move(mod_clones.front());
            for (std::size_t k = 1; k < mod_clones.size(); ++k) {
                r.trailing_extra.push_back(std::move(mod_clones[k]));
            }
            r.trailing_extra.push_back(std::move(cloned));
        }
        // A rebuilt declarator's name follows its type, so `var-decl`
        // and this rule see the usual `Type Name …` stream again.
        if (rebuilt_name) r.trailing_extra.push_back(std::move(rebuilt_name));
        // Same for an unfolded parenthesised declarator: `Type
        // ParenExpr [3] …`, the shape `array-pointer-decl` matches.
        for (auto& n : unfolded) r.trailing_extra.push_back(std::move(n));
        return r;
    }
};

}  // namespace

RulePtr make_multi_decl_rule() { return std::make_unique<MultiDeclRule>(); }
