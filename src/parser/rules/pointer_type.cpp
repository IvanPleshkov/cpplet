#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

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

// Slot `i` opens a header or an argument list, and `=` or `:` stands behind the
// name at offset `name`: `if (T** p = f())`, `for (T** p = &q; p;)`,
// `for (T**& p : c)`. A product is not assigned to, and a `:` without a `?`
// belongs to a range ([stmt.pre], [stmt.ranged]).
bool declares_in_header(const Node& p, std::size_t i, int name) {
    if (p.kind != NodeKind::ParenGroup || peek_prev_alive(p, i)) return false;
    const Node* after = peek(p, i, name + 1);
    return is_punct(after, PunctuatorId::Assign) || is_punct(after, PunctuatorId::Colon);
}

// Does the type of `using A = T…;` begin at slot `i`? (`using A [[deprecated]] = typename C<T>::type*[3];`)
bool is_type_of_an_alias(const Node& p, std::size_t i) {
    int at = is_kw(peek(p, i, -1), KeywordId::Typename) ? -2 : -1;
    if (!is_punct(peek(p, i, at--), PunctuatorId::Assign)) return false;
    if (const Node* const a = peek(p, i, at); a && a->kind == NodeKind::AttributeList) --at;
    const Node* const name = peek(p, i, at);
    return name && name->kind == NodeKind::NameRef && is_kw(peek(p, i, at - 1), KeywordId::Using);
}

// Does an element of the group declare a parameter: `int h(T**& p, int k);` in a
// block, where only a look at the elements tells it from `int x(a * *&b, 1);`?
// (`for (int i = 0; i < a * *&b;)` declares, but no parameter.)
bool declares_a_parameter(const Node& p) {
    for (const auto& c : p.children)
        if (is_punct(c.get(), PunctuatorId::Semicolon)) return false;
    for (std::size_t k = 0; k < p.children.size(); ++k) {
        const Node* t = p.children[k].get();
        if (!t || !is_type_kind(t->kind) || is_expr_kind(t->kind)) continue;
        const Node* before = peek_prev_alive(p, k);
        const Node* after = peek(p, k, 1);
        if ((!before || is_punct(before, PunctuatorId::Comma))
            && (!after || after->kind == NodeKind::NameRef || is_punct(after, PunctuatorId::Comma)))
            return true;
    }
    return false;
}

// `a * *(T*)b`, `a * *&b`, `a * **static_cast<T**>(b)`, `a * *++b` — is what
// stands behind the stars at `i + 1`, `i + 2`, … the operand of the last one?
// The first multiplies then, and `a` is no type.
bool operand_follows_stars(const Node& p, std::size_t i) {
    int at = 2;
    while (is_punct(peek(p, i, at), PunctuatorId::Star)) ++at;
    const Node* n = peek(p, i, at);
    if (!n) return false;
    const Node* after = peek(p, i, at + 1);
    const bool group_follows = after && (after->kind == NodeKind::ParenGroup
                                         || after->kind == NodeKind::ParenExpr);
    // No declaration stands in these, only a type-id: `(T**)`, `[sizeof(T**)]`.
    const bool expression = (angle::in_expression_paren(p) && !declares_a_parameter(p))
        || p.kind == NodeKind::BracketGroup || block_proves_no_declaration(p);
    if (n->kind == NodeKind::TokenKw)
        return n->keyword_id == KeywordId::StaticCast || n->keyword_id == KeywordId::DynamicCast
            || n->keyword_id == KeywordId::ConstCast
            || n->keyword_id == KeywordId::ReinterpretCast || n->keyword_id == KeywordId::New;
    if (n->kind == NodeKind::TokenPunct) {
        switch (n->punct_id) {
            case PunctuatorId::Plus:
            case PunctuatorId::Minus:
            case PunctuatorId::PlusPlus:
            case PunctuatorId::MinusMinus:
            case PunctuatorId::Tilde:
            case PunctuatorId::LogicalNot:
                return true;
            case PunctuatorId::Amp:
                return expression && after && (group_follows || is_expr_kind(after->kind))
                    && !declares_in_header(p, i, at + 1);
            default:
                return false;
        }
    }
    if (n->kind == NodeKind::ParenGroup) {
        const bool type = is_builtin_cast_head(n);
        if (group_follows) return type;   // `*(T*)(b)`, but `T** (*f)(int)`
        if (after && is_expr_kind(after->kind)) return true;   // `*(T*)b`
        if (type && expression) {   // `*(T*)&b`, `*(T*)*&b`
            int behind = at + 1;
            while (is_punct(peek(p, i, behind), PunctuatorId::Star)
                   || is_punct(peek(p, i, behind), PunctuatorId::Amp)) ++behind;
            const Node* operand = peek(p, i, behind);
            return behind > at + 1 && operand
                && (is_expr_kind(operand->kind) || operand->kind == NodeKind::ParenGroup);
        }
        // `*(b + 1)`, but `T**(int)`, and `F<T**(T)>` in an argument.
        return expression && !type && !n->children.empty()
            && n->children[0]->kind != NodeKind::ParamList
            && !angle::find_enclosing_angle(p, i, angle::kBackPointerTypeInTemplate).found;
    }
    return expression && is_expr_kind(n->kind) && !declares_in_header(p, i, at);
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
        if (is_variable_template_id(t)) return {};
        // `f(a * V{1, 2})`: the product of brace-construct-expr.
        if (const Node* const list = name && is_type_kind(name->kind) && is_expr_kind(t->kind) ? peek(p, i, 3) : nullptr;
            list && list->kind == NodeKind::Block && multiplies_after_an_operand(p, i)) return {};
        // New declarators have no name; `*` precedes an initializer or
        // an array bound, and cannot be multiplication here. Nor can it in
        // `T* C::*`: no expression has a `C::*`.
        const bool pointee_of_member_pointer = name
            && (name->kind == NodeKind::NameRef || name->kind == NodeKind::QualifiedName
                || name->kind == NodeKind::TemplateId)
            && is_punct(peek(p, i, 3), PunctuatorId::ScopeResolution)
            && is_punct(peek(p, i, 4), PunctuatorId::Star);
        if (pointee_of_member_pointer || follows_explicit_object_this(p, i)
            || left_is_new_type(p, i) || angle::starts_template_parameter(p, i)
            || ptr_operator_in_function_type(p, i) || is_type_param_default_slot(p, i)
            || angle::ptr_operator_in_template_argument(p, i)) {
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
                if (operand_follows_stars(p, i)) return {};
            }
            if (t->kind == NodeKind::NameRef && p.kind == NodeKind::Block
                && (declared_as_variable_earlier(p, i, *t)
                    || comma_item_proves_expression(p, i))) return {};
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
                    // `c += a * *p;`, `(T)a * *p`: `a` is an operand.
                    if (is_expr_kind(t->kind)
                        && (is_operator_before(p, i, *prev) || cast_precedes(p, i))) return {};
                    if (keyword_takes_expression_operand(prev)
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
                    if (keyword_takes_expression_operand(prev)) ok = false;
                    if (is_punct(prev, PunctuatorId::Dot)
                        || is_punct(prev, PunctuatorId::Arrow)) ok = false;
                }
                if (ok && t->kind == NodeKind::NameRef
                    && p.kind == NodeKind::Block
                    && (declared_as_variable_earlier(p, i, *t)
                    || comma_item_proves_expression(p, i))) ok = false;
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
                             && !colon_closes_label(p, index_alive_offset(p, i, -1)))
                        ok = false;
                    else if (cast_precedes(p, i)) ok = false;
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
                     || name->kind == NodeKind::TryStmt || is_kw(name, KeywordId::Requires)
                     || (p.kind == NodeKind::ClassBody && name->kind == NodeKind::NameRef
                         && (name->text == "override" || name->text == "final")))
            && left_is_trailing_return_arrow(p, i)) {
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if ((name && name->kind == NodeKind::OperatorName)
            || declares_parenthesised_operator(p, i, name)
            // #3254 — `S* pk<S>(S*)`: a template-id declarator-id.
            || (name && name->kind == NodeKind::TemplateId
                && is_declared_template_id(p, i, 2))) {
            // `Vec* operator+` — accept OperatorName in the name slot.
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // Anonymous array-of-pointer in a param list: `const char*[]`,
        // `int*[]`. The slot following `*` is a `BracketGroup` with no
        // intervening name. Also admitted in a proven template argument
        // slot; a bare `<` alone is not enough to distinguish a comparison.
        // `using A = int*[3];`: nothing but a type stands behind that `=`.
        const auto array_angle = name && name->kind == NodeKind::BracketGroup
            ? angle::find_enclosing_angle(p, i, angle::kBackPointerTypeInTemplate)
            : angle::Enclosing{};
        const bool array_template_arg = array_angle.found
            && anonymous_array_template_argument(p, i, array_angle.lt_idx, 2);
        if (name && name->kind == NodeKind::BracketGroup
            && (p.kind == NodeKind::ParenGroup || array_template_arg || is_type_of_an_alias(p, i)
                || p.kind == NodeKind::TemplateArgList)) {
            // `f(c * [&] { … }())`: a lambda-introducer, no bound.
            const Node* const behind = peek(p, i, 3);
            if (behind && (behind->kind == NodeKind::Block || behind->kind == NodeKind::ParenGroup
                           || behind->kind == NodeKind::ParenExpr || is_punct(behind, PunctuatorId::Less)
                           || is_punct(behind, PunctuatorId::Arrow) || is_kw(behind, KeywordId::Mutable)))
                return {};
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
            // In the parentheses of a function declarator it is a parameter
            // pack: `f(U*...)`, `f(const U*... u)`.
            // So it is behind a comma, `S<R(H, U*...)>`: a fold has none.
            const bool parameter = p.kind == NodeKind::ParenGroup
                && ((p.is_pack && (!after || after->kind == NodeKind::NameRef))
                    || (!after && is_punct(peek_prev_alive(p, i), PunctuatorId::Comma)));
            if (parameter
                || (after && after->kind == NodeKind::TokenPunct
                    && (after->punct_id == PunctuatorId::Comma
                        || after->punct_id == PunctuatorId::Greater
                        || after->punct_id == PunctuatorId::RightShift))) {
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
        if (grouped_function_name_follows(p, i)
            || (is_grouped_declarator(p, i, 2) && late_template_id_starts_declaration(p, i, PunctuatorId::Star))) {
            auto rep = fresh(NodeKind::PointerType, *t, *star);
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if (!name || name->kind != NodeKind::NameRef) return {};
        // `(n * ::K{2})`: no declarator in a block or in parentheses is qualified.
        if (name->is_global_qualified && !is_decl_scope_kind(p.kind)) return {};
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
        // `return vt<21> * x;` and `return B<T>::v * x;` are no less so.
        if (keyword_takes_expression_operand(i > 0 ? peek(p, i, -1) : nullptr)) return {};
        if (t->kind == NodeKind::NameRef && i > 0) {
            const Node* prev = peek(p, i, -1);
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
            && (declared_as_variable_earlier(p, i, *t)
                    || comma_item_proves_expression(p, i))) {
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
            && may_name_a_value(p, i, *t)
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
            if (may_name_a_value(p, i, *t)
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
                right_ok = !operand_follows_declarator_shape(p, i);
            }
        } else if (term && term->kind == NodeKind::ParenExpr) {
            // `typename B<N - 1>::T* f(T& t);`: `func-param-rescue` makes the list of `(T & t)`.
            right_ok = t->kind == NodeKind::QualifiedType || late_template_id_starts_declaration(p, i, PunctuatorId::Star);
        } else if (term && term->kind == NodeKind::BracketGroup) {
            // `int* aop[N];` — array of pointers. Fold pointer-type
            // first so the trailing brackets pair with the resulting
            // PointerType element via array-type next pass.
            // `f(n * a[1])`, `f(S::n * a[1])`: with a bound, and in a group that nothing
            // proves a parameter list (`is_pack`), the name before the
            // `*` is a factor, unless an initializer or the `;` of a
            // header's first part follows.
            const Node* tail = peek(p, i, 4);
            const bool factor = may_name_a_value(p, i, *t) && p.kind == NodeKind::ParenGroup && !p.is_pack
                && !term->children.empty()
                && !is_punct(tail, PunctuatorId::Assign)
                && !(is_punct(tail, PunctuatorId::Semicolon) && !peek_prev_alive(p, i));
            right_ok = !factor && !operand_follows_declarator_shape(p, i);
        } else if (!term && p.kind == NodeKind::ParenGroup) {
            // Inside a ParenGroup with no following terminator we
            // could be at the end of a single-param declarator (e.g.
            // `(int *p)`, `(const int *p)`) OR inside a parenthesised
            // expression `(a * b)`. The unambiguous shapes all have a
            // non-NameRef Type — for a bare-NameRef Type we look at
            // the left context: a leading `,` (or position 0) marks a
            // fresh param slot, so user-typed pointer params like
            // `IntArray* p` are legitimate.
            if (!may_name_a_value(p, i, *t)) {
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
                    && !colon_closes_label(p, index_alive_offset(p, i, -1))) return {};
                // `(double)q * y`: a multiplication, for the cast rules to
                // start.
                if (cast_precedes(p, i)) return {};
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
            && !abstract_ptr_operator_follows(p, i)
            && !angle::starts_template_parameter(p, i)
            && !late_template_id_starts_declaration(p, i, PunctuatorId::Star)) return {};
        return PointerTypeRule::apply(p, i);
    }
};

}  // namespace

RulePtr make_pointer_type_rule() { return std::make_unique<PointerTypeRule>(); }

RulePtr make_late_pointer_type_rule() {
    return std::make_unique<LatePointerTypeRule>();
}
