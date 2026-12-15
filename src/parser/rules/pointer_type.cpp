#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// A ParenGroup whose contents can only be the head of a C-style cast
// to a built-in type: every live child is a folded builtin type spec,
// a cv-qualifier / type keyword still awaiting the type-keyword fold,
// or a `*`. The unfolded spellings matter: `(long long)`,
// `(unsigned int)` and `(const int)` only collapse to a single child
// on a LATER pass, and until then pointer-type would grab the `a * b`
// that follows the cast as a declarator (#461).
bool is_builtin_cast_head(const Node* pg) {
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
bool declared_as_variable_earlier(const Node& p, std::size_t i,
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

// #1215 — the DECLARATOR proof for a reference-to-pointer `T*&` /
// `T*&&` outside a parameter list.
//
// `pointer-type` must fold `[Type, *]` into a `PointerType` BEFORE
// `reference-type` runs, or reference-type sees a bare `TokenPunct *`
// in its type slot, declines, and the whole declarator is left as
// loose siblings — a SILENT no-parse, not a diagnostic. `Box*&
// operator[](int)` then never becomes a member function at all, so
// `w[0]->v` resolves to nothing and lowers to an untyped Placeholder
// (#1215). CB-195 covered only the parameter-list case (`T*& expected`
// inside an `is_pack` ParenGroup); every other position — a function
// return type, a variable, a trailing return type, a template
// argument — was left behind.
//
// The `&` is TRANSPARENT to the decision: what proves a declarator is
// the slot AFTER it, exactly as for a plain `T*`. Two proof strengths,
// mirroring the branches of the plain-pointer path:
//   Loose  — the `&` cannot be address-of / bitwise-and here at all
//            (an OperatorName, a trailing-return body, a bare
//            terminator). Only the Expr-left / `::`-left guards apply.
//   Strict — a NameRef declarator, which collides with the expression
//            `a * &b`. The full named-branch left guard applies.
enum class RefPtrProof { None, Loose, Strict };

RefPtrProof ref_to_pointer_proof(const Node& p, std::size_t i) {
    const Node* d = peek(p, i, 3);      // declared name, or a terminator
    const Node* after = peek(p, i, 4);  // what follows that name
    // `(T*&)` as the LAST slot of a paren group: an unnamed parameter
    // or a C-style cast head. `(a * &)` is not an expression.
    if (!d) {
        return p.kind == NodeKind::ParenGroup ? RefPtrProof::Loose
                                              : RefPtrProof::None;
    }
    // `Box*& operator[](int)`, `S*& operator*()` — an OperatorName can
    // only ever open a declarator.
    if (d->kind == NodeKind::OperatorName) return RefPtrProof::Loose;
    // `-> T*& { body }` / `-> T*& try {…}` — a trailing return type on
    // a definition or a lambda (the twin of #720).
    if ((d->kind == NodeKind::Block || d->kind == NodeKind::TryStmt)
        && left_is_trailing_return_arrow(p, i)) {
        return RefPtrProof::Loose;
    }
    // Name-less: `using R = int*&;`, `vector<int*&>`, `-> T*&;`,
    // `f(int*&)`.
    if (d->kind == NodeKind::TokenPunct) {
        switch (d->punct_id) {
            case PunctuatorId::Semicolon:
            case PunctuatorId::Assign:
            case PunctuatorId::Comma:
            case PunctuatorId::RightParen:
            case PunctuatorId::Greater:
            case PunctuatorId::RightShift:
                return RefPtrProof::Loose;
            default:
                return RefPtrProof::None;
        }
    }
    // `int*& f(…)`, `int*& A::f(…)` — a function declarator: the name
    // is followed by the parameter paren.
    if ((d->kind == NodeKind::NameRef
         || d->kind == NodeKind::QualifiedName
         || d->kind == NodeKind::TemplateId)
        && after && (after->kind == NodeKind::ParenGroup
                     || after->kind == NodeKind::ParenExpr)) {
        return RefPtrProof::Strict;
    }
    // `int*& r = p;` / `int*& r{p};` / `for (int*& r : v)` — a
    // variable declarator.
    if (d->kind == NodeKind::NameRef && after) {
        if (after->kind == NodeKind::Block
            || after->kind == NodeKind::InitList) {
            return RefPtrProof::Strict;
        }
        if (after->kind == NodeKind::TokenPunct) {
            switch (after->punct_id) {
                // `T*& r ;` — a declarator with NO initializer, which
                // only exists where a MEMBER / block / namespace
                // declaration is legal (`struct A { Box*& r; };`).
                // The parent has to prove that, because inside a
                // ParenGroup a `;` sibling is a for-header SEPARATOR,
                // not a declarator terminator: `for (init; a * &b;
                // step)` is the multiplication, and every declarator
                // a for-header can legally hold carries an
                // initializer instead — `= ` (init or condition),
                // `{`, or `:` (range-for), i.e. the arms around this
                // one, which is why only this arm needs the check.
                // Without it the condition folded to
                // `VarDecl(Reference(Pointer(m)), y)` and the loop
                // trapped on a Placeholder (round-1 regression,
                // reviewer probe rv/c_for.in). Parent set = var-decl's
                // own `accepts_parent_kind`: `is_decl_scope_kind`
                // (Root / NamespaceBody) plus the two containers it
                // adds for locals and fields.
                case PunctuatorId::Semicolon:
                    if (!is_decl_scope_kind(p.kind)
                        && p.kind != NodeKind::Block
                        && p.kind != NodeKind::ClassBody) {
                        return RefPtrProof::None;
                    }
                    return RefPtrProof::Strict;
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                case PunctuatorId::Colon:
                    return RefPtrProof::Strict;
                default:
                    break;
            }
        }
    }
    return RefPtrProof::None;
}

// `[Type, *, Name, term]` → consume `[Type, *]` into a `PointerType`,
// leaving the Name (and trailing terminator) for `var-decl` /
// `param-list` to pick up. Two context checks keep this from firing
// where it shouldn't:
//
//   - Right: the token following Name must be a declarator terminator
//     (`;`, `=`, `,`, `)`).
//   - Left: nothing to the left, OR the left sibling is not an Expr
//     and not a binary punctuator. This blocks the rule from grabbing
//     the `b * c` inside `a + b * c;` and mis-parsing it as a pointer
//     declaration.
class PointerTypeRule : public Rule {
public:
    std::string_view name() const override { return "pointer-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Star; }
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* star = peek(p, i, 1);
        const Node* name = peek(p, i, 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (!is_punct(star, PunctuatorId::Star)) return {};
        // New declarators have no name; `*` precedes an initializer or
        // an array bound, and cannot be multiplication here.
        if (left_is_new_type(p, i) || angle::starts_template_parameter(p, i)) {
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // A comma tail in a statement cannot introduce a new type
        // specifier. Parameter lists and template arguments have their
        // own grammar and keep the declarator reading.
        if (is_expr_kind(t->kind) && p.kind == NodeKind::Block
            && is_punct(peek_prev_alive(p, i), PunctuatorId::Comma)
            && !angle::find_enclosing_angle(p, i,
                    angle::kBackPointerTypeInTemplate).found) return {};
        // Multi-star: `[Type, *, *, ...]` — fold `[Type, *]` into a
        // PointerType so the next iteration can re-apply with the
        // PointerType as the new head. Left-context guards still
        // apply.
        if (is_punct(name, PunctuatorId::Star)) {
            if (is_expr_kind(t->kind)) {
                // An initializer's `=` does not introduce a type, except
                // in a using-alias or an enclosing template argument.
                if (is_punct(peek_prev_alive(p, i), PunctuatorId::Assign)
                    && !is_kw(peek(p, i, -3), KeywordId::Using)
                    && !angle::find_enclosing_angle(p, i,
                        angle::kBackPointerTypeInTemplate).found) return {};
                // Unmarked expression parens cannot contain a named
                // pointer declaration. Abstract cast types `(T**)` have
                // no operand after their stars and keep folding.
                if (angle::in_expression_paren(p)) {
                    int end = 2;
                    while (is_punct(peek(p, i, end), PunctuatorId::Star)) ++end;
                    const Node* operand = peek(p, i, end);
                    if (operand && is_expr_kind(operand->kind)) return {};
                }
            }
            if (t->kind == NodeKind::NameRef && p.kind == NodeKind::Block
                && declared_as_variable_earlier(p, i, *t)) return {};
            if (i > 0) {
                const Node* prev = peek(p, i, -1);
                if (prev) {
                    // Only reject Expr-to-the-left: `a * * b` is
                    // ambiguous-with-expression. Don't apply the
                    // op-precedence guard from the named branch —
                    // the next-slot star already pins us in
                    // declarator territory and we MUST be able to
                    // fire inside template-arg `<T**>` brackets where
                    // the immediate left is `<` (op_precedence > 0).
                    // A requires-clause's last term is not one (#2010).
                    if (left_is_expr_operand(p, i, prev)) return {};
                    // ...but a `*` to the LEFT is never declarator
                    // context: a multi-star declarator consumes its
                    // stars left-to-right from the type at the head,
                    // so the type slot never has a star before it.
                    // `n = *p * *q` does — the deref's star sits left
                    // of `p` and the two stars right of it are the
                    // multiply and the second deref. Firing here
                    // folded `p *` into `PointerType(p)` and stranded
                    // the whole statement as unfolded tokens (#230).
                    if (is_punct(prev, PunctuatorId::Star)) return {};
                    if (is_kw(prev, KeywordId::Return)
                        || is_kw(prev, KeywordId::CoReturn)
                        || is_kw(prev, KeywordId::Case)
                        || is_punct(prev, PunctuatorId::Dot)
                        || (is_punct(prev, PunctuatorId::Arrow)
                            && peek(p, i, -2)
                            && is_expr_kind(peek(p, i, -2)->kind))) return {};
                }
            }
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // CB-195 — reference-to-pointer: `[Type, *, &, …]` or
        // `[Type, *, &&, …]` (`T*&`, `T*&&`). Fold `[Type, *]` into
        // a PointerType so reference-type's next pass can wrap it.
        // Only fires inside a `ParenGroup` marked `is_pack` (CB-178
        // / CB-194 declarator silhouette) so the binary-op `T * &…`
        // reading at expression scope stays intact. Surfaced on
        // `atomic<T*>::compare_exchange_*` whose first param is
        // `T*& expected`.
        if (is_punct(name, PunctuatorId::Amp)
            || is_punct(name, PunctuatorId::LogicalAnd)) {
            const Node* prev = (i > 0) ? peek(p, i, -1) : nullptr;
            if (p.kind == NodeKind::ParenGroup && p.is_pack) {
                if (prev && is_expr_kind(prev->kind)) return {};
                auto rep = fresh(NodeKind::PointerType, *t, *star);
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
            // #1215 — the same fold everywhere else a `T*&` declarator
            // can stand: a function return type (`Box*& operator[](int)`,
            // `S*& pick(A&, int)`, `int*& A::f()`), a variable, a
            // trailing return type, a template argument. See
            // `ref_to_pointer_proof` for why the `&` is transparent and
            // what each proof strength costs.
            const RefPtrProof proof = ref_to_pointer_proof(p, i);
            bool ok = false;
            if (proof == RefPtrProof::Loose) {
                ok = !(prev && (is_expr_kind(prev->kind)
                                || is_punct(prev,
                                            PunctuatorId::ScopeResolution)));
            } else if (proof == RefPtrProof::Strict) {
                ok = !block_proves_no_declaration(p);
                // #813 — inside a paren group that shows itself to be
                // a call ARGUMENT list, `f(y * &z, w)` is a
                // multiplication, not a `y*& z` declarator. Same proof
                // the plain-pointer named branch uses.
                if (ok && p.kind == NodeKind::ParenGroup
                    && t->kind == NodeKind::NameRef
                    && paren_group_shows_call_argument_proof(p)) ok = false;
                if (ok && t->kind == NodeKind::NameRef && prev) {
                    if (prev->kind == NodeKind::TokenKw
                        && (prev->keyword_id == KeywordId::Return
                            || prev->keyword_id == KeywordId::Case)) ok = false;
                    if (is_punct(prev, PunctuatorId::Dot)
                        || is_punct(prev, PunctuatorId::Arrow)) ok = false;
                }
                if (ok && t->kind == NodeKind::NameRef
                    && p.kind == NodeKind::Block
                    && declared_as_variable_earlier(p, i, *t)) ok = false;
                if (ok && prev) {
                    if (is_expr_kind(prev->kind)) ok = false;
                    else if (prev->kind == NodeKind::TokenPunct
                             && op_precedence(prev->punct_id) > 0
                             // #2164 — the `>` closing a still-unfolded
                             // template-head is not an operator
                             // ([temp.param]/15): `template<class T,
                             // int N = sizeof(T)> T* f(T* t)`.
                             && !angle::closes_template_head(
                                    p, index_alive_offset(p, i, -1)))
                        ok = false;
                    else if (is_punct(prev, PunctuatorId::ScopeResolution))
                        ok = false;
                    else if (left_punct_pins_expression_operand(prev)
                             && !left_colon_closes_switch_label(p, i))
                        ok = false;
                    else if (is_builtin_cast_head(prev)) ok = false;
                }
            }
            if (ok) {
                auto rep = fresh(NodeKind::PointerType, *t, *star);
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
        }
        // Name-less pointer type: `[Type, *, terminator]` where the
        // slot following `*` is a punctuator that can't be a name
        // (`;`, `=`, `,`, `)`, `>`). This covers `typedef int* IP;`
        // shapes after the name has been peeled off, `using A = int*;`,
        // template-arg `vector<int*>`, and trailing-return contexts.
        if (name && name->kind == NodeKind::TokenPunct) {
            bool ok = false;
            switch (name->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                case PunctuatorId::Greater:
                // Treat `>>` (which template-id-typed splits into two
                // `>`s) the same as `>` for the name-less pointer-
                // type case — `vector<const Node*>>` and friends.
                case PunctuatorId::RightShift:
                    ok = true;
                    break;
                default:
                    break;
            }
            if (ok) {
                // Name-less branch: the Type slot is already a Type
                // (BuiltinType / PointerType / NameRef-as-type). An
                // expression interpretation would require an Expr-
                // shaped left operand, which Type isn't — so we don't
                // need the binary-op left-context guard here. Still
                // refuse if the immediately preceding sibling is an
                // Expr (rare and ambiguous shapes).
                if (i > 0) {
                    const Node* prev = peek(p, i, -1);
                    if (prev && is_expr_kind(prev->kind)) return {};
                    // #748 — the same still-unfolded-qualified-name
                    // defer the NAMED branch below already makes:
                    // `E<…> :: type *` must let `qualified-name` join
                    // the head and the member first, or we fold
                    // `PointerType(type)` and the `E<…>::` prefix is
                    // stranded as loose siblings — the parameter, and
                    // with it the whole function template, never
                    // folds. Unreachable from the skeleton composer
                    // (`qualified-name` is ordered ahead of us there
                    // and always wins the restart), but the main
                    // fixpoint reaches this branch with the `::`
                    // still live: the head only becomes a
                    // `TemplateId` at priority 221, i.e. AFTER
                    // qualified-name's 146 has had its turn.
                    if (is_punct(prev, PunctuatorId::ScopeResolution)) {
                        return {};
                    }
                }
                auto rep = fresh(NodeKind::PointerType, *t, *star);
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
        }
        // Trailing return type of a DEFINITION: `-> T * { body }` (or a
        // function-try-block). The name-less branch above only accepts a
        // punctuator terminator, which covers `-> T *;` but not the body
        // that follows a definition or a lambda — see
        // `left_is_trailing_return_arrow` for why the `->` alone isn't
        // evidence enough. #720.
        if (name && (name->kind == NodeKind::Block
                     || name->kind == NodeKind::TryStmt)
            && left_is_trailing_return_arrow(p, i)) {
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if (name && name->kind == NodeKind::OperatorName) {
            // `Vec* operator+` — accept OperatorName in the name slot.
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // Anonymous array-of-pointer in a param list: `const char*[]`,
        // `int*[]`. The slot following `*` is a `BracketGroup` with no
        // intervening name. Also admitted in a proven template argument
        // slot; a bare `<` alone is not enough to distinguish a comparison.
        const auto array_angle = name && name->kind == NodeKind::BracketGroup
            ? angle::find_enclosing_angle(p, i, angle::kBackPointerTypeInTemplate)
            : angle::Enclosing{};
        const bool array_template_arg = array_angle.found
            && anonymous_array_template_argument(p, i, array_angle.lt_idx, 2);
        if (name && name->kind == NodeKind::BracketGroup
            && (p.kind == NodeKind::ParenGroup || array_template_arg
                || p.kind == NodeKind::TemplateArgList)) {
            if (i > 0) {
                const Node* prev = peek(p, i, -1);
                if (prev && is_expr_kind(prev->kind)) return {};
            }
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // Name-less pointer type inside a ParenGroup with NO trailing
        // slot — the `*` is the last child of `(T*)`. Used by C-style
        // casts on pointer-to-builtin (`(void*)`, `(const char*)`,
        // `(int*)`) and by unnamed pointer parameters (`void f(int*)`).
        // Without this branch the ParenGroup keeps `[Type, *]` as
        // siblings and downstream rules can't recognise the cast shape.
        if (!name && p.kind == NodeKind::ParenGroup) {
            if (i > 0) {
                const Node* prev = peek(p, i, -1);
                if (prev && is_expr_kind(prev->kind)) return {};
                // #748 — the same `E<…> :: type *` defer as the two
                // branches below: an unnamed, undefaulted parameter
                // (`q(typename E<…>::type*)`) lands here, and folding
                // `PointerType(type)` now strands the `E<…>::` prefix.
                if (is_punct(prev, PunctuatorId::ScopeResolution)) {
                    return {};
                }
            }
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // `T* const Name` / `T* volatile Name` — trailing cv-qualifier
        // on the pointer itself. Fold `[Type, *, cv]` into
        // `QualifiedType(cv, PointerType(T))`, leaving the trailing
        // Name + initializer for var-decl to claim on the next pass.
        // Without the `volatile` half the `*` never folds at all and an
        // expr-stmt rule claims `q = &z;` as an assignment to an
        // undeclared name (#520).
        if (is_kw(name, KeywordId::Const) || is_kw(name, KeywordId::Volatile)) {
            // #748 — see above: `E<…> :: type * const p` must wait for
            // `qualified-name` too.
            if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::ScopeResolution)) {
                return {};
            }
            auto ptr = fresh(NodeKind::PointerType, *t, *star);
            ptr->children.push_back(std::move(p.children[i]));
            auto qt = fresh(NodeKind::QualifiedType, *t, *name);
            qt->keyword_id = name->keyword_id;
            qt->children.push_back(std::move(ptr));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(qt)};
        }
        // Pack-expansion pattern in a template-arg list: `Ts*...`
        // (partial-spec pattern `S<Ts*...>`, #355). Fold `[Type, *]`
        // → PointerType and leave the `...` for the pack-expansion
        // rule. Gated on the token AFTER the ellipsis being a
        // template-arg continuation (`,` / `>` / `>>`): a fold
        // expression's `(x * ...)` ends with `)` and must keep its
        // ellipsis as an operator operand.
        if (name && is_punct(name, PunctuatorId::Ellipsis)) {
            const Node* after = peek(p, i, 3);
            if (after && after->kind == NodeKind::TokenPunct
                && (after->punct_id == PunctuatorId::Comma
                    || after->punct_id == PunctuatorId::Greater
                    || after->punct_id == PunctuatorId::RightShift)) {
                auto rep = fresh(NodeKind::PointerType, *t, *star);
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
            return {};
        }
        // `int* C::f() { … }` — an out-of-line member definition whose
        // declarator already folded into a QualifiedName (the skeleton
        // composer runs qualified-name ahead of the type-suffix rules),
        // so the `Type * Name :: Name` terminator branch below never
        // sees it and the `*` binds as a deref over the `C::f()`
        // CallExpr instead. Same reference-type sibling shape and the
        // same guard: declaration scope with a function-declarator
        // paren following, where `a * B::c(d)` is not a statement.
        // #552.
        if (name && name->kind == NodeKind::QualifiedName
            && (p.kind == NodeKind::Root
                || p.kind == NodeKind::NamespaceBody
                || p.kind == NodeKind::ClassBody)) {
            // #552-review: same left-context guard as the reference
            // twin — `int u = mask & Cfg::bits(1);` at namespace scope
            // must stay an initializer, not become a declarator (the
            // silent leg even skipped Cfg::bits' side effect).
            const Node* prev = (i > 0) ? peek(p, i, -1) : nullptr;
            const bool expr_left =
                prev
                && (left_is_expr_operand(p, i, prev)
                    || (prev->kind == NodeKind::TokenPunct
                        && prev->punct_id != PunctuatorId::Semicolon));
            const Node* pg = peek(p, i, 3);
            // #2239 — the VARIABLE twin: `int* C::p = …;`, `int* C::p;`,
            // `int* C::p{…};`, `int* C::a[2] = …;` — an out-of-line static
            // data member definition. Namespace scope only: there is no
            // expression statement there for `a * B::c = d` to be.
            const bool var_declarator =
                is_decl_scope_kind(p.kind) && pg
                && (left_is_declaration_boundary(prev)
                    // `alignas(8) int* C::p = …;` — the specifier's paren.
                    || (prev && prev->kind == NodeKind::ParenGroup && i > 1
                        && is_kw(peek(p, i, -2), KeywordId::Alignas)))
                && (is_punct(pg, PunctuatorId::Assign)
                    || is_punct(pg, PunctuatorId::Semicolon)
                    || pg->kind == NodeKind::InitList
                    || pg->kind == NodeKind::Block
                    || pg->kind == NodeKind::BracketGroup);
            if (!expr_left
                && pg && (pg->kind == NodeKind::ParenGroup
                          || pg->kind == NodeKind::ParenExpr
                          || var_declarator)) {
                auto rep = fresh(NodeKind::PointerType, *t, *star);
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i,
                        std::move(rep)};
            }
        }
        if (!name || name->kind != NodeKind::NameRef) return {};
        // #918 — the container itself proves there is no declaration
        // here: a `Block` with no top-level `;` is a braced
        // initializer-list, and `Type * Name` is not a shape it can
        // hold. Without this the Comma terminator arm below reads
        // `return {1, a * b, false}` as the head of a multi-declarator
        // declaration (`a *b` = "declare b of type a*"); the braces
        // then never reclassify to an InitList and the whole statement
        // survives as unfolded tokens — a Placeholder at run time, not
        // a diagnostic. The Bracket / ParenGroup / brace-init
        // terminator arms are equally wrong there, so the guard sits
        // above all of them rather than inside the Comma arm.
        if (block_proves_no_declaration(p)) return {};
        // NameRef-as-Type inside a function-body Block after a
        // keyword that always opens an expression context (`return`,
        // `case`) is the multiplication `a * b`, not a pointer decl.
        // Without scope info we can't tell `MyType * p` from `a * b` —
        // bias toward expression in these unambiguously-expression
        // positions.
        if (t->kind == NodeKind::NameRef && i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && prev->kind == NodeKind::TokenKw
                && (prev->keyword_id == KeywordId::Return
                    || prev->keyword_id == KeywordId::Case)) {
                return {};
            }
            // Member-access continuation: `o.v_ * helper()` —
            // the NameRef is the RHS slot of an in-flight `.` /
            // `->`, not a pointer declarator. Defer so member-
            // access (priority 153) can claim it before pointer-
            // type (priority 87) does.
            if (prev && (is_punct(prev, PunctuatorId::Dot)
                          || is_punct(prev, PunctuatorId::Arrow))) {
                return {};
            }
        }
        // #533 — `x * y;` / `x * y, q;` at statement scope, where `x`
        // is a variable declared earlier in this same Block. Firing
        // here turns a comma expression into a declaration, and
        // multi-decl then mints a second declarator (`x q;`) that
        // SHADOWS an outer `q` — silently wrong code, not just a
        // failed parse. The sibling evidence is one-sided: it never
        // fires for a name that only ever appeared in type position.
        if (t->kind == NodeKind::NameRef && p.kind == NodeKind::Block
            && declared_as_variable_earlier(p, i, *t)) {
            return {};
        }

        // #813 — the `(a, x * y)` family. Inside a paren group a
        // bare-NameRef type head is ambiguous with a multiplication;
        // every arm below that resolves that ambiguity from a COMMA
        // (left or right) is wrong when the commas separate call
        // ARGUMENTS. See `paren_group_shows_call_argument_proof` for
        // the proof and for why the wrong fold is lossy, not late.
        const bool paren_arg_ambiguity =
            p.kind == NodeKind::ParenGroup
            && t->kind == NodeKind::NameRef
            && paren_group_shows_call_argument_proof(p);

        const Node* term = peek(p, i, 3);
        bool right_ok = false;
        if (term && term->kind == NodeKind::TokenPunct) {
            switch (term->punct_id) {
                // `Name * Name ,` — a declarator followed by the next
                // declarator/parameter, OR the first argument of a
                // multi-argument call (`f(x * y, a)`). #813.
                case PunctuatorId::Comma:
                    if (paren_arg_ambiguity) break;
                    right_ok = true;
                    break;
                case PunctuatorId::Semicolon:
                    right_ok = is_decl_scope_kind(p.kind)
                        || p.kind == NodeKind::Block || p.kind == NodeKind::ClassBody
                        || (p.kind == NodeKind::ParenGroup && !peek_prev_alive(p, i));
                    break;
                case PunctuatorId::Assign:
                case PunctuatorId::RightParen:
                // `:` after the name covers two cases:
                //   - range-based for `for (T* x : range)`
                //   - bit-field declarator `T* p : Width` (rare)
                // Both are unambiguous declarator contexts.
                case PunctuatorId::Colon:
                    right_ok = true;
                    break;
                // `::` after the name means we're in a qualified
                // declarator: `int* Class::method(...)` and friends.
                // The pointer-type fold leaves the bare NameRef
                // behind for qualified-name to combine into a
                // QualifiedName. Only valid at decl-scope — inside a
                // ParenGroup, `Type * Name :: Name` is overwhelmingly
                // an expression (`a * b::c`), not a qualified
                // declarator, so defer there. Same goes for an
                // unfolded template-arg list — `Cls<A::x * B::y>`
                // is `A::x` multiplied by `B::y`, never an out-of-
                // line declarator. CB-44.
                case PunctuatorId::ScopeResolution:
                    if (p.kind == NodeKind::ParenGroup) break;
                    // Walk W5 of #318 — the shared angle walk with
                    // this site's policy: no head check at all (any
                    // unmatched `<` to our left counts as "inside a
                    // template-arg list"), `;` / `{` stop the scan,
                    // `>>` is not counted.
                    if (!angle::find_enclosing_angle(
                             p, i, angle::kBackPointerTypeInTemplate)
                             .found) {
                        right_ok = true;
                    }
                    break;
                default:
                    break;
            }
        } else if (term && term->kind == NodeKind::AttributeList) {
            right_ok = true;
        } else if (term && (term->kind == NodeKind::Block
                             || term->kind == NodeKind::InitList)) {
            // Brace-init declarator: `char* p{};` / `T* p{q};` (#600).
            // The `{}` is a raw Block until init-list reclassifies it
            // (or an InitList already, if init-list won the race).
            // Without this terminator the named branch declines, and
            // unary-prefix then claims `* p` as a deref while
            // brace-construct-expr eats `p{}` — the declaration
            // drops. The expression reading (`a * b{}` — multiply by
            // a brace-construct temporary) loses to the ubiquitous
            // pointer declarator, the same [stmt.ambig]-style
            // preference as brace-construct-expr's star guard.
            right_ok = true;
        } else if (term && term->kind == NodeKind::ParenGroup) {
            // `int* f(…)` — pointer return type of a function
            // declarator. Pointer-type folds the return type so the
            // later func-decl / func-def rule sees `[PointerType,
            // Name, ParenGroup, …]`. Inside an enclosing ParenGroup
            // with a NameRef-typed `t` the pattern collides with the
            // expression form `a * fn(args)` (mul of a NameRef value
            // and a CallExpr) — overwhelmingly an expression in
            // practice, very rarely a function-typed parameter with a
            // class-typed return. Defer unless a later comma confirms
            // a multi-param shape.
            if (t->kind == NodeKind::NameRef
                && p.kind == NodeKind::ParenGroup) {
                bool has_later_comma = false;
                for (std::size_t k = i + 4; k < p.children.size(); ++k) {
                    if (is_punct(p.children[k].get(),
                                 PunctuatorId::Comma)) {
                        has_later_comma = true; break;
                    }
                }
                // #813 — a later comma alone says nothing: it is just
                // as likely the next call ARGUMENT (`f(a * fn(y), b)`).
                right_ok = has_later_comma && !paren_arg_ambiguity;
            } else {
                right_ok = true;
            }
        } else if (term && term->kind == NodeKind::BracketGroup) {
            // `int* aop[N];` — array of pointers. Fold pointer-type
            // first so the trailing brackets pair with the resulting
            // PointerType element via array-type next pass.
            right_ok = true;
        } else if (!term && p.kind == NodeKind::ParenGroup) {
            // Inside a ParenGroup with no following terminator we
            // could be at the end of a single-param declarator (e.g.
            // `(int *p)`, `(const int *p)`) OR inside a parenthesised
            // expression `(a * b)`. The unambiguous shapes all have a
            // non-NameRef Type — for a bare-NameRef Type we look at
            // the left context: a leading `,` (or position 0) marks a
            // fresh param slot, so user-typed pointer params like
            // `IntArray* p` are legitimate.
            if (t->kind != NodeKind::NameRef) {
                right_ok = true;
            } else if (paren_arg_ambiguity) {
                // #813 — neither comma below is evidence: this group
                // shows no sign of declaring anything, so `x * y` after
                // (or before) a comma is a call argument.
            } else if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Comma)) {
                // After a comma the slot is a fresh param — the group
                // having already proven itself a parameter list.
                right_ok = true;
            } else if (i == 0) {
                // At the head: NameRef-type is ambiguous with `(a * b)`.
                // Resolve only when a later Comma confirms a multi-param
                // shape; otherwise defer to the binary-op interpretation.
                for (std::size_t k = i + 3; k < p.children.size(); ++k) {
                    if (is_punct(p.children[k].get(), PunctuatorId::Comma)) {
                        right_ok = true;
                        break;
                    }
                }
            }
        }
        if (!right_ok) return {};

        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev) {
                if (left_is_expr_operand(p, i, prev)) return {};
                if (prev->kind == NodeKind::TokenPunct
                    && op_precedence(prev->punct_id) > 0
                    // #2164 — not the `>` closing a template-head.
                    && !angle::closes_template_head(
                           p, index_alive_offset(p, i, -1))) return {};
                // `::` to the left means we're inside a still-unfolded
                // qualified-name (`ns :: Foo * p`). Defer so
                // `qualified-name` can fold first; otherwise we'd
                // grab `Foo *` and drop the `ns::` prefix.
                if (is_punct(prev, PunctuatorId::ScopeResolution)) return {};
                // Ternary `cond ? a : <here>` — the slot after `:`
                // (and the one after `?`) is unambiguously an
                // expression operand of the surrounding ternary,
                // never a declarator. `op_precedence` gives `?`/`:`
                // precedence 0 so the generic op-precedence guard
                // doesn't catch them; spell them out instead.
                // Without this, `n * factorial(n-1)` after `:`
                // would mis-fold as `n* factorial = (n-1)` (a
                // pointer-to-`n` declaration).
                //
                // #763 folded that pair together with the prefix-only
                // unary operators `!` `~` `++` `--`, which score 0 for
                // the same reason and pin their right neighbour as an
                // expression operand just as firmly. Here the #533
                // sibling check above already covered the common
                // `!t * u` spelling; the shared predicate closes the
                // cases where `t` is a parameter or an outer-scope
                // name (reference-type had neither guard — see the
                // twin site there).
                //
                // #819 — except for the ONE colon that is not a
                // ternary separator: the one closing a `case` /
                // `default` label, after which a declaration is
                // exactly what is expected.
                if (left_punct_pins_expression_operand(prev)
                    && !left_colon_closes_switch_label(p, i)) return {};
                // Pending C-style cast left of `Name * Name` — the
                // ParenGroup carries a pure-builtin type spec
                // (`(double) q * y`), so the `*` is multiplication
                // following the cast's operand, never a pointer
                // declarator. Defer for cast-builtin to land first.
                // Multi-token spellings (`(long long)`, `(const int)`)
                // are still unfolded at this point, hence the
                // token-level test rather than a single-child one.
                if (is_builtin_cast_head(prev)) return {};
            }
        }

        auto rep = fresh(NodeKind::PointerType, *t, *star);
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

// #747 / #748 — the SAME rule, re-registered in the MAIN fixpoint but
// fenced to a declarator-silhouette `ParenGroup` (the `is_pack` marker
// prefold stamps on a function-declarator's parameter list, CB-178 /
// CB-194 / #484).
//
// Reuse the skeleton composer for types discovered in the fixpoint.
// A marked parameter list or a definite type (such as decltype, or its
// cv/ptr/ref wrappers) has no multiplication alternative. The delegate
// retains all of the ordinary composer's left/right-context guards.
class LatePointerTypeRule : public PointerTypeRule {
public:
    std::string_view name() const override { return "late-pointer-type"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!can_compose_late_type(p, peek(p, i))
            && !left_is_new_type(p, i)
            && !late_template_id_starts_declaration(p, i)) return {};
        return PointerTypeRule::apply(p, i);
    }

private:
    // #2975 — `Fn<S()>* p = &f;`. A template-id whose argument is a
    // niladic function type spelled with a NAME head (`S()`) only
    // becomes a TemplateId in the fixpoint (the skeleton's `func-type-
    // template-arg` declines a name head: `Tmpl<f()>` may be a call), so
    // the skeleton composer, which folds `Fn<S>* p;` / `Fn<int()>* p;`,
    // never saw it, and this late twin refuses every expression-capable
    // head — a TemplateId may be a VARIABLE template (`vt<f()> * k;` is
    // a product, and lookup alone tells `f()` from `S()`). So the late
    // twin takes the head only where no expression can stand:
    //  * at the start of a declaration at namespace or class scope,
    //    where no expression statement exists at all;
    //  * at the start of a block statement or of a header's init-
    //    statement, only when the declarator name is followed by `=`:
    //    `vt<f()> * k = 5` would assign to the prvalue product, which is
    //    ill-formed, while `vt<f()> * k;` and `vt<f()> * k, x = 5;` are
    //    valid expression statements and stay products (the block-scope
    //    `Fn<S()>* p;` without an initializer is left unfolded).
    // The composer's own declarator guards still run in
    // `PointerTypeRule::apply`.
    static bool late_template_id_starts_declaration(const Node& p,
                                                    std::size_t i) {
        const Node* t = peek(p, i);
        if (!t || t->kind != NodeKind::TemplateId) return false;
        if (!type_starts_statement(p, i)) return false;
        if (p.kind == NodeKind::Root || p.kind == NodeKind::NamespaceBody
            || p.kind == NodeKind::ClassBody) {
            return true;
        }
        // In a `for` / `if` / `switch` header only the init-statement
        // declares; the condition and the increment follow a `;` too.
        if (p.kind == NodeKind::ParenGroup
            && (!is_statement_header(p) || peek_prev_alive(p, i))) {
            return false;
        }
        if (p.kind != NodeKind::Block && p.kind != NodeKind::ParenGroup) {
            return false;
        }
        const Node* name = peek(p, i, 2);
        return is_punct(peek(p, i, 1), PunctuatorId::Star)
            && name && name->kind == NodeKind::NameRef
            && is_punct(peek(p, i, 3), PunctuatorId::Assign);
    }
};

}  // namespace

RulePtr make_pointer_type_rule() { return std::make_unique<PointerTypeRule>(); }

RulePtr make_late_pointer_type_rule() {
    return std::make_unique<LatePointerTypeRule>();
}
