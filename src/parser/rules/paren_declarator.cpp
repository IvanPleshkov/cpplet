#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// #3132 — a PARENTHESISED declarator after a type that starts a
// statement: `int(x);`, `int(*p) = &y;`, `int(&r) = z;`, `int((y));`,
// `int(arr[2]);`, `int(a)[3] = {…};`, `int(w), v = 1;`.
//
// [stmt.ambig]/1: a statement that can be read either as an expression
// statement whose leftmost subexpression is a functional cast or as a
// declaration whose first declarator starts with `(` IS a declaration.
// `builtin-functional-cast` already declines `T(e)` at statement start
// when `e` can be a declarator (#3122), but nothing then folded the
// declaration: `paren-expr` lifted the group to `ParenExpr(D)`, the
// type keyword stayed a loose statement and the name was never
// declared (`ExprStmt(ParenExpr(x))`, or `binary-op`'s `(y) = 5`).
//
// Parentheses do not alter the type of the embedded declarator-id
// ([dcl.meaning.general]/5 — `T (D1)` declares what `T D1` does), so
// we drop them: `Type ParenExpr(D)` becomes the type `D` builds over
// `Type` followed by the bare name (`rebuild_declarator`, the same
// rebuild `multi-decl` applies to a post-comma `*p` / `b[3]`). What
// follows is then the ordinary `T name …` silhouette that `var-decl`,
// `multi-decl` and `array-type` already own. The parentheses DO alter
// the binding once a suffix follows the group (`int (*p)[3]` is a
// pointer to an array, `int *p[3]` an array of pointers), and those
// forms belong to `array-pointer-decl` / `func-pointer-decl`: with a
// suffix we only unwrap a bare name (`int (a)[3]` ≡ `int a[3]`).
//
// One-sided, like every declaration-vs-expression decision here:
//  * the type is one no expression can spell as a callee — a builtin
//    or cv-qualified type, a composed pointer / reference type or a
//    `decltype(e)` (not `decltype(auto)`) —
//    so `f(x);` / `N::f(x);` / `f<T>(x);` stay calls (a name that
//    denotes a type needs lookup, which the parser has not got: the
//    scope builder's `reread_call_as_declaration` decides) unless an
//    earlier declarator of the same list proves the type (`S a, (b);`,
//    `type_continues_declaration`) or the statement stands at namespace
//    scope; `auto` needs an `=` after the group (`auto(x)` is a C++23
//    decay-copy);
//  * the type starts the statement (`type_starts_statement`), so
//    `x = int(y), z;` / `return int(y);` keep their functional cast;
//  * the group holds a declarator silhouette (`is_folded_declarator`
//    under any number of redundant parentheses);
//  * what follows can only continue a declaration: `;`, `=`, `,`, a
//    braced initializer, or (bare name only) an array bound, a
//    parenthesised initializer (`int (x)(5);`) or a parameter clause
//    (`int (f)(int);`) — `int(x)(5)` is no expression either, a value of
//    such a type cannot be called.
// Splice every `ParenExpr` layer out of a declarator silhouette the
// caller has validated (one child per layer, a NameRef at the bottom).
NodePtr strip_parens(NodePtr d) {
    while (d->kind == NodeKind::ParenExpr) {
        NodePtr inner = std::move(d->children[0]);
        d = std::move(inner);
    }
    for (Node* cur = d.get(); cur->kind != NodeKind::NameRef;) {
        NodePtr& c = cur->children[0];
        while (c->kind == NodeKind::ParenExpr) {
            NodePtr inner = std::move(c->children[0]);
            c = std::move(inner);
        }
        cur = c.get();
    }
    return d;
}

class ParenDeclaratorRule : public Rule {
public:
    std::string_view name() const override { return "paren-declarator"; }
    bool accepts_first_kind(NodeKind k) const override {
        return is_unambiguous_type(k) || k == NodeKind::NameRef
            || k == NodeKind::QualifiedName || k == NodeKind::TemplateId;
    }
    static bool is_auto(const Node* t) {
        return t && t->kind == NodeKind::BuiltinType
            && t->keyword_id == KeywordId::Auto;
    }
    static bool is_unambiguous_type(NodeKind k) {
        return k == NodeKind::BuiltinType || k == NodeKind::QualifiedType
            || k == NodeKind::PointerType || k == NodeKind::ReferenceType
            || k == NodeKind::DecltypeExpr;
    }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup
            || k == NodeKind::UnaryOp;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody || k == NodeKind::Block
            || k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !accepts_first_kind(t->kind)) return {};
        // No requirement is a declaration.
        if (p.kind == NodeKind::Block && p.paren_decl_ambiguous) return {};
        // `auto (x) = e;` declares; `auto(x)` with nothing after it would
        // need an initializer to.
        const bool auto_head = is_auto(t)
            || (t->kind == NodeKind::DecltypeExpr && !t->children.empty()
                && is_auto(t->children[0].get()));
        // `if (int(w) = z)`, `for (int k = 0; int(x) : a)`: the second part
        // of a header declares too, when an initializer follows.
        const bool condition = starts_condition(p, i);
        if (auto_head ? !is_punct(peek(p, i, 2), PunctuatorId::Assign)
                            && !(condition && is_punct(peek(p, i, 2), PunctuatorId::Colon))
                            && !type_continues_declaration(p, i)
                      : !is_unambiguous_type(t->kind)
                            && !type_continues_declaration(p, i)
                            && !only_a_declaration_fits(p, i)) {
            return {};
        }
        const Node* g = peek(p, i, 1);
        if (!g) return {};
        // `int (C::*pm) = &C::m;` — a pointer-to-member declarator never
        // lifts to a ParenExpr (paren-expr wants ONE expression child),
        // so its group stays `( C :: UnaryOp(*, pm) )`, or `( C :: * pm )`
        // when the `*` did not fold. The class-name and the `*` build
        // `MemberPointerType(Type, C)`; the rest is an ordinary
        // declarator.
        const Node* mp_cls = nullptr;
        const Node* mp_decl = nullptr;
        bool mp_raw_star = false;
        if (g->kind == NodeKind::ParenGroup) {
            std::vector<const Node*> in;
            for (const auto& c : g->children) if (c) in.push_back(c.get());
            if (in.size() < 3 || in.size() > 4
                || (in[0]->kind != NodeKind::NameRef
                    && in[0]->kind != NodeKind::QualifiedName
                    && in[0]->kind != NodeKind::TemplateId)
                || !is_punct(in[1], PunctuatorId::ScopeResolution)) {
                return {};
            }
            if (in.size() == 4) {
                if (!is_punct(in[2], PunctuatorId::Star)) return {};
                mp_decl = in[3];
                mp_raw_star = true;
            } else if (in[2]->kind == NodeKind::UnaryOp
                       && in[2]->punct_id == PunctuatorId::Star
                       && in[2]->children.size() == 1 && in[2]->children[0]) {
                mp_decl = in[2]->children[0].get();
            } else {
                return {};
            }
            mp_cls = in[0];
        } else if (g->kind != NodeKind::ParenExpr
                   && g->kind != NodeKind::UnaryOp) {
            return {};
        }
        const bool after_typename = i > 0
            && typename_opens_declaration(p, index_alive_offset(p, i, -1));
        if (!after_typename
            && ((!is_declaration_container(p) && !condition) || !type_starts_statement(p, i))) {
            return {};
        }
        // The declarator silhouette: `*` / `&` and subscript layers
        // over a name, with redundant parentheses anywhere in between
        // (`(x)`, `(*p)`, `*(p)`, `((y))`, `(arr[2])`). The expression
        // tree already nests exactly as the declarator binds, so the
        // parentheses can simply be dropped. A plain `*p` with no group
        // is the composed-type path's business, not ours.
        bool saw_paren = mp_cls != nullptr;
        // With a `[…]` after the group, only a bare name may sit inside
        // the parentheses — `int (a)[3]` is `int a[3]`, but `int (*p)[3]`
        // is a pointer to an array (array-pointer-decl's).
        bool only_name_in_paren = true;
        for (const Node* d = mp_cls ? mp_decl : g;;) {
            if (!d) return {};
            if (d->kind == NodeKind::NameRef) break;
            if (d->kind == NodeKind::ParenExpr) {
                if (d->children.size() != 1) return {};
                saw_paren = true;
            } else if (d->kind == NodeKind::UnaryOp
                       && (d->punct_id == PunctuatorId::Star
                           || d->punct_id == PunctuatorId::Amp)
                       && d->children.size() == 1) {
                if (saw_paren) only_name_in_paren = false;
            } else if (d->kind == NodeKind::SubscriptExpr
                       && d->children.size() == 2) {
                // A bound anywhere in the silhouette rules out unwrapping
                // in front of a further `[…]`: `int (p)[2][3]` with
                // `(p)[2]` already a subscript would rebuild the bounds
                // in the wrong order.
                only_name_in_paren = false;
            } else {
                return {};
            }
            d = d->children[0].get();
        }
        if (!saw_paren) return {};
        const Node* after = peek(p, i, 2);
        if (!after) return {};
        // A raw `Block` after the group is a braced initializer whose
        // `init-list` fold is still pending: `int(x) { … }` is no
        // compound statement (no `;` ends the expression) and no
        // function body (no parameter list).
        const bool continues = condition ? continues_condition_declaration(*after)
            : is_punct(after, PunctuatorId::Semicolon)
            || is_punct(after, PunctuatorId::Assign)
            || is_punct(after, PunctuatorId::Comma)
            || after->kind == NodeKind::InitList
            || after->kind == NodeKind::Block
            || ((after->kind == NodeKind::BracketGroup
                 || after->kind == NodeKind::ParenExpr
                 || after->kind == NodeKind::ParenGroup)
                && only_name_in_paren && !mp_cls);
        if (!continues) return {};

        const std::size_t gi = index_alive_offset(p, i, 1);
        Node& group = *p.children[gi];
        NodePtr type, name;
        if (mp_cls) {
            NodePtr cls, decl;
            for (auto& c : group.children) {
                if (!c) continue;
                if (c.get() == mp_cls) cls = std::move(c);
                else if (c.get() == mp_decl) decl = std::move(c);
                else if (!mp_raw_star && c->kind == NodeKind::UnaryOp) {
                    decl = std::move(c->children[0]);
                }
            }
            auto mpt = fresh(NodeKind::MemberPointerType, *t, *cls);
            mpt->children.push_back(deep_copy(*t));
            mpt->children.push_back(std::move(cls));
            rebuild_declarator(*mpt, strip_parens(std::move(decl)), type,
                               name);
        } else {
            rebuild_declarator(*t, strip_parens(std::move(p.children[gi])),
                               type, name);
        }
        RuleResult r;
        r.consumed = gi + 1 - i;
        r.replacement = std::move(type);
        r.trailing = std::move(name);
        return r;
    }
};

}  // namespace

RulePtr make_paren_declarator_rule() {
    return std::make_unique<ParenDeclaratorRule>();
}
