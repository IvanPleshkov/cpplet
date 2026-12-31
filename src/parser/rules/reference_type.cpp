#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[Type, &, Name, term]` → `ReferenceType` wrapping Type, leaving Name
// (and trailing terminator) for `var-decl` / `param-list`. Same shape
// and left/right-context discipline as `rule_pointer_type` — `&` here
// must not be address-of in an expression, so we refuse if the
// preceding sibling is an Expr or a binary operator punctuator.
class ReferenceTypeRule : public Rule {
public:
    std::string_view name() const override { return "reference-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Amp || pid == PunctuatorId::LogicalAnd; }
    std::size_t lookforward() const override { return 5; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* amp = peek(p, i, 1);
        const Node* name = peek(p, i, 2);
        if (!t || !is_type_kind(t->kind)) return {};
        if (is_variable_template_id(t)) return {};
        // `&` (lvalue ref) and `&&` (rvalue ref / forwarding ref) share
        // ONE node kind, `ReferenceType`; WHICH one is recorded in
        // `punct_id` (`Amp` vs the single `LogicalAnd` token the lexer
        // produces for the `&&` digraph). That stamp is load-bearing,
        // not decoration — deduction's forwarding-reference case,
        // `decltype`'s value category, overload ranking and the IR
        // type's rvalue bit all read it back, and an UNSTAMPED
        // ReferenceType silently means `&`. Every site that builds a
        // ReferenceType must set it.
        if (!is_punct(amp, PunctuatorId::Amp)
            && !is_punct(amp, PunctuatorId::LogicalAnd)) return {};
        // `Vec& operator=` — accept OperatorName in the name slot
        // before falling through to the regular NameRef matching.
        if ((name && name->kind == NodeKind::OperatorName)
            || declares_parenthesised_operator(p, i, name)
            // #3254 — `S* pk<S>(S*)`: a template-id declarator-id.
            || (name && name->kind == NodeKind::TemplateId
                && is_declared_template_id(p, i, 2))) {
            auto rep = fresh(NodeKind::ReferenceType, *t, *amp); rep->punct_id = amp->punct_id;
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if (follows_explicit_object_this(p, i)
            || angle::starts_template_parameter(p, i) || ptr_operator_in_function_type(p, i)
            || is_type_param_default_slot(p, i) || angle::ptr_operator_in_template_argument(p, i)) {
            auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
            rep->punct_id = amp->punct_id;
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // As in the pointer-type rule: a comma tail in a statement introduces
        // no new type specifier.
        if (is_expr_kind(t->kind) && p.kind == NodeKind::Block
            && is_punct(peek_prev_alive(p, i), PunctuatorId::Comma)
            && !angle::find_enclosing_angle(p, i,
                    angle::kBackPointerTypeInTemplate).found) return {};
        // Forwarding-reference parameter pack: `[Type, &&, ..., Name]`
        // in a ParenGroup (function param list). The standard
        // ParamList rule can't recognise the shape because the `&&`
        // sits between the type and the pack-`...` — its loop
        // expects an immediate `...` after the type. Fold the
        // `[Type, &&]` prefix into a ReferenceType here so the
        // remaining `[..., Name]` matches the existing
        // `Type ... Name` pack-param shape. Also accept the UNNAMED
        // pack form `[Type, &&, ...]` (no Name) — the canonical
        // ranges-CPO `operator()(A&&...)` shape. CB-104.
        if (name && is_punct(name, PunctuatorId::Ellipsis)
            && p.kind == NodeKind::ParenGroup) {
            const Node* after_ellipsis = peek(p, i, 3);
            const bool named_pack = after_ellipsis
                && after_ellipsis->kind == NodeKind::NameRef;
            // Unnamed pack `(T&&...)` is unambiguous only when the
            // enclosing ParenGroup was tagged as a function-
            // declarator context by the prefold left-context check
            // (`close_frame` sets `is_pack` on the ParenGroup).
            // Without the tag, `(args && ...)` in expression
            // position is a logical-AND fold and reference-type
            // must NOT claim it. CB-104.
            // Nor is there a fold behind a comma, `S<R(H, T&&...)>`.
            const bool unnamed_pack = !after_ellipsis
                && (p.is_pack || is_punct(peek_prev_alive(p, i), PunctuatorId::Comma));
            if (named_pack || unnamed_pack) {
                auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
                rep->punct_id = amp->punct_id;
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i,
                        std::move(rep)};
            }
        }
        // `tuple<T&...>`: the pattern of a pack expansion in a template
        // argument list, as in the pointer-type rule. (A fold `(x && ...)`
        // ends with `)`.)
        if (name && is_punct(name, PunctuatorId::Ellipsis)) {
            const Node* after = peek(p, i, 3);
            if (after && after->kind == NodeKind::TokenPunct
                && (after->punct_id == PunctuatorId::Comma
                    || after->punct_id == PunctuatorId::Greater
                    || after->punct_id == PunctuatorId::RightShift)) {
                auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
                rep->punct_id = amp->punct_id;
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
        }
        // Name-less reference type: `[Type, &, terminator]` covers
        // `using A = int&;`, template-arg `vector<int&>`, and
        // similar bare-type contexts.
        if (name && name->kind == NodeKind::TokenPunct) {
            bool ok = false;
            switch (name->punct_id) {
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::Comma:
                case PunctuatorId::RightParen:
                case PunctuatorId::Greater:
                // `>>` as a template-id close (split into two `>`s).
                case PunctuatorId::RightShift:
                    ok = true;
                    break;
                default:
                    break;
            }
            if (ok) {
                if (i > 0) {
                    const Node* prev = peek(p, i, -1);
                    // ThisExpr appears just left of a reference type
                    // when the source has an explicit object parameter
                    // `this auto& self` — let the reference fold.
                    if (prev && is_expr_kind(prev->kind)
                        && prev->kind != NodeKind::ThisExpr) return {};
                }
                auto rep = fresh(NodeKind::ReferenceType, *t, *amp); rep->punct_id = amp->punct_id;
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
            }
        }
        // Trailing-`&` reference type as the last child of a ParenGroup
        // — `(const T&)`, `(int&)` — there's no following slot at all
        // because `(` / `)` were stripped. This is the unnamed-reference-
        // parameter shape (common in copy/spaceship signatures).
        if (!name && p.kind == NodeKind::ParenGroup) {
            if (i > 0) {
                const Node* prev = peek(p, i, -1);
                if (prev && is_expr_kind(prev->kind)) return {};
            }
            auto rep = fresh(NodeKind::ReferenceType, *t, *amp); rep->punct_id = amp->punct_id;
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // Trailing return type of a DEFINITION: `-> T & { body }` (or a
        // function-try-block) — the pointer-type twin of #720. The
        // name-less branch above only accepts a punctuator terminator,
        // which covers `-> T &;` but not the body of a definition or a
        // lambda.
        if (name && (name->kind == NodeKind::Block
                     || name->kind == NodeKind::TryStmt || is_kw(name, KeywordId::Requires)
                     || (p.kind == NodeKind::ClassBody && name->kind == NodeKind::NameRef
                         && (name->text == "override" || name->text == "final")))
            && left_is_trailing_return_arrow(p, i)) {
            auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
            rep->punct_id = amp->punct_id;
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        // `int& C::f() { … }` — an out-of-line member definition whose
        // declarator already folded into a QualifiedName (the skeleton
        // composer runs qualified-name ahead of the type-suffix rules).
        // The `::` terminator branch below only ever sees the unfolded
        // `[Type, &, NameRef, ::]` form, so without this the `&` is left
        // to bind as address-of over the `C::f()` CallExpr and the whole
        // definition is lost. Restricted to declaration scope with a
        // function-declarator paren following: at namespace/class scope
        // `a & B::c(d)` is not a statement, so there is nothing to
        // collide with. #552.
        if (name && name->kind == NodeKind::QualifiedName
            && (p.kind == NodeKind::Root
                || p.kind == NodeKind::NamespaceBody
                || p.kind == NodeKind::ClassBody)) {
            // #552-review: a namespace/class-scope INITIALIZER can put
            // the same silhouette after an `=` — `int y = a & B::c(1);`
            // — where the `&` is bitwise-and over a qualified call.
            // A genuine out-of-line definition's return type sits at a
            // fresh decl position, so any expression node or non-`;`
            // punctuator immediately to the left disqualifies.
            const Node* prev = (i > 0) ? peek(p, i, -1) : nullptr;
            const bool expr_left =
                prev
                && (left_is_expr_operand(p, i, prev)
                    || (prev->kind == NodeKind::TokenPunct
                        && prev->punct_id != PunctuatorId::Semicolon));
            const Node* pg = peek(p, i, 3);
            // #2239 — the VARIABLE twin: `int& C::p = …;`, `int& C::p;`,
            // `int& C::p{…};`, `int& C::a[2] = …;` — an out-of-line static
            // data member definition. Namespace scope only: there is no
            // expression statement there for `a & B::c = d` to be.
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
                auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
                rep->punct_id = amp->punct_id;
                rep->children.push_back(std::move(p.children[i]));
                return {index_alive_offset(p, i, 1) + 1 - i,
                        std::move(rep)};
            }
        }
        if (grouped_function_name_follows(p, i)
            || (is_grouped_declarator(p, i, 2) && late_template_id_starts_declaration(p, i, amp->punct_id))) {
            auto rep = fresh(NodeKind::ReferenceType, *t, *amp);
            rep->punct_id = amp->punct_id;
            rep->children.push_back(std::move(p.children[i]));
            return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
        }
        if (!name || name->kind != NodeKind::NameRef) return {};
        // `(n * ::K{2})`: no declarator in a block or in parentheses is qualified.
        if (name->is_global_qualified && !is_decl_scope_kind(p.kind)) return {};
        // #918 — same container proof as the pointer-type twin, which
        // carries the rationale: a `Block` with no top-level `;` is a
        // braced initializer-list and cannot hold a `Type & Name`
        // declarator, so `return {a & b, 2}` is a bitwise AND.
        if (block_proves_no_declaration(p)) return {};
        // Same expression-context guard as pointer-type: `NameRef &
        // NameRef ;` after `return` / `case` is bitwise-AND, not a
        // reference declarator. Also defer when the previous sibling
        // is a member-access / arrow punctuator (`.` / `->`) — the
        // NameRef is the right-hand side of an in-flight member
        // access (`o.v_ && helper()`), which member-access will
        // claim on its priority turn; firing here would steal the
        // NameRef before member-access has a chance, leaving the
        // surrounding expression in an unparseable shape.
        // `return vt<21> & x;` and `return B<T>::v && f(x);` are no less so.
        if (keyword_takes_expression_operand(i > 0 ? peek(p, i, -1) : nullptr)) return {};
        if (t->kind == NodeKind::NameRef && i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && (is_punct(prev, PunctuatorId::Dot)
                          || is_punct(prev, PunctuatorId::Arrow))) {
                return {};
            }
        }

        // And #533 / #3275, `a && f(1), b && g();`.
        if (t->kind == NodeKind::NameRef && p.kind == NodeKind::Block
            && (declared_as_variable_earlier(p, i, *t) || comma_item_proves_expression(p, i)))
            return {};

        // #813 — the `(a, x & y)` family; the pointer-type twin
        // carries the full rationale. A comma on either side of the
        // slot is not evidence of a parameter list on its own.
        const bool paren_arg_ambiguity =
            p.kind == NodeKind::ParenGroup
            && may_name_a_value(p, i, *t)
            && paren_group_shows_call_argument_proof(p);

        const Node* term = peek(p, i, 3);
        bool right_ok = false;
        if (term && term->kind == NodeKind::TokenPunct) {
            switch (term->punct_id) {
                // `Name & Name ,` — next declarator/parameter, or the
                // first argument of a multi-argument call. #813.
                case PunctuatorId::Comma:
                    if (paren_arg_ambiguity) break;
                    right_ok = true;
                    break;
                case PunctuatorId::Semicolon:
                case PunctuatorId::Assign:
                case PunctuatorId::RightParen:
                // `:` — range-based for declarator (`for (auto& x : v)`).
                case PunctuatorId::Colon:
                // `::` — qualified declarator (`int& Class::method()`).
                case PunctuatorId::ScopeResolution:
                    right_ok = true;
                    break;
                default:
                    break;
            }
        } else if (term && term->kind == NodeKind::AttributeList) {
            right_ok = true;
        } else if (term && (term->kind == NodeKind::Block
                            || term->kind == NodeKind::InitList)) {
            // #2460 — a braced initializer: `int& r{x};`, `T&& r{T{}};`
            // ([dcl.init.list]/3.10), the pointer-type twin's #600 arm.
            // A definite type cannot be the left operand of `&`, so the
            // brace is enough. A name can (`flags & Mask{3}`,
            // `ok && Run{1}.go();`), so it is a declarator only at
            // namespace or class scope, where no expression statement
            // exists, or behind a decl-specifier keyword, and only where
            // the braces end the declarator. Everywhere else the
            // statement `ar & W{42};` needs lookup: it stays an
            // expression here, and scope_builder's
            // `reread_call_as_declaration` makes it a declaration when
            // `ar` names a type.
            if (!is_expr_kind(t->kind)) {
                right_ok = true;
            } else if (is_declaration_container(p)
                       && type_starts_statement(p, i)
                       && ((p.kind != NodeKind::Block
                            && p.kind != NodeKind::ParenGroup)
                           || is_declarator_specifier_kw(peek(p, i, -1)))) {
                const Node* after = peek(p, i, 4);
                right_ok = is_punct(after, PunctuatorId::Semicolon)
                    || is_punct(after, PunctuatorId::Comma);
            } else {
                right_ok = late_template_id_starts_declaration(p, i, amp->punct_id);   // `B<N - 1>& r{b};`
            }
        } else if (term && term->kind == NodeKind::ParenExpr) {
            // `typename B<N - 1>::T& f(T& t);`: `func-param-rescue` makes the list of `(T & t)`.
            right_ok = t->kind == NodeKind::QualifiedType || late_template_id_starts_declaration(p, i, amp->punct_id);
        } else if (term && term->kind == NodeKind::ParenGroup) {
            // `int& f(…)` — reference return type of a function
            // declarator. Mirror pointer-type's treatment. Inside an
            // enclosing ParenGroup with a NameRef-typed `t`, the
            // pattern collides with the expression form
            // `a & fn(args)` (bitwise-and of a NameRef value and a
            // CallExpr) — overwhelmingly an expression in practice,
            // very rarely a function-typed parameter with a class-
            // typed return. Defer unless a later comma confirms a
            // multi-param shape.
            if (may_name_a_value(p, i, *t)
                && p.kind == NodeKind::ParenGroup) {
                bool has_later_comma = false;
                for (std::size_t k = i + 4; k < p.children.size(); ++k) {
                    if (is_punct(p.children[k].get(),
                                 PunctuatorId::Comma)) {
                        has_later_comma = true; break;
                    }
                }
                // #813 — a later comma is just as likely the next call
                // ARGUMENT (`f(a & fn(y), b)`).
                right_ok = has_later_comma && !paren_arg_ambiguity;
            } else {
                right_ok = !operand_follows_declarator_shape(p, i);
            }
        } else if (!term && p.kind == NodeKind::ParenGroup) {
            // Inside a ParenGroup with no following terminator: see
            // pointer-type for the same caveat. `(int & Name)` and
            // `(const int & Name)` are reference params; `(a & b)`
            // (a is NameRef) stays ambiguous and we let the binary-op
            // rule claim it. We resolve the NameRef-type case via the
            // left context: a leading `,` (or position 0 inside a
            // multi-param list whose head is already a Type) marks a
            // new param slot, so user-typed names like `IntArray& out`
            // are legitimate references.
            if (!may_name_a_value(p, i, *t)) {
                right_ok = true;
            } else if (paren_arg_ambiguity) {
                // #813 — the group shows no sign of declaring
                // anything, so `x & y` next to a comma is a call
                // argument, not a reference parameter.
            } else if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::Comma)) {
                // After a comma we're in a fresh param slot —
                // `, IntArray & out)` — the group having already
                // proven itself a parameter list.
                right_ok = true;
            } else if (i == 0) {
                // At the head of the ParenGroup the NameRef-type case is
                // ambiguous with `(a & b)`. Disambiguate by looking for
                // any later Comma sibling — if present, this is a
                // multi-param list and the leading slot is a param.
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
                // ThisExpr-as-prev means we're inside the explicit
                // object parameter shape `(this T& self)` — allow.
                if (left_is_expr_operand(p, i, prev)
                    && prev->kind != NodeKind::ThisExpr) return {};
                // CB-74 follow-on / structured_binding_tuple_like —
                // `template<int I>` parses left-to-right; at the
                // moment ref-type runs on `int & get(...)`, the
                // closing `>` is still a raw `TokenPunct` because
                // `template-param-list` hasn't folded yet. The
                // `op_precedence(prev->punct_id) > 0` check below
                // misreads that `>` as a comparison and bails,
                // leaving `int & get(...)` as separate tokens. Skip
                // the precedence bail-out for an unambiguously typed
                // BuiltinType slot — `int &`, `char &`, etc. can
                // never be a binary-and operand.
                if (prev->kind == NodeKind::TokenPunct
                    && op_precedence(prev->punct_id) > 0
                    && t->kind != NodeKind::BuiltinType
                    // CB-187 — `<` Less just left of a TemplateId
                    // marks a named-cast / template-arg-list open,
                    // not a comparison. `static_cast<Tmpl<X>&&>(arg)`
                    // must fold `Tmpl<X>&&` into a ReferenceType so
                    // the enclosing named-cast can claim it.
                    && !(prev->punct_id == PunctuatorId::Less
                         && t->kind == NodeKind::TemplateId)
                    // #2164 — the CB-74 case for EVERY type slot: a `>`
                    // that closes a still-unfolded template-head is not
                    // a comparison ([temp.param]/15) — `template<class
                    // T, int N = sizeof(T)> T& f(T& t)`.
                    && !angle::closes_template_head(
                           p, index_alive_offset(p, i, -1))) return {};
                // Mirror pointer-type: defer when an unfolded qualified-
                // name's `::` is sitting just left of the type slot.
                if (is_punct(prev, PunctuatorId::ScopeResolution)) return {};
                // #763 — the prefix-only unary operators (`!` `~` `++`
                // `--`) and the ternary separators (`?` `:`) all score
                // 0 in `op_precedence`, so the guard above waves them
                // through. But each one pins its right-hand neighbour
                // as an EXPRESSION operand: `bool b = !t && u;` is a
                // logical-and, not the rvalue-reference declaration
                // `t&& u` — and folding it as the latter swallowed
                // `b`'s VarDecl outright, making every later use of
                // `b` an undeclared name. pointer-type carries the
                // `?` / `:` half of this already.
                //
                // #819 — same exception as the twin site: the colon
                // closing a `case` / `default` label ends a statement,
                // so `default: T& r = n;` really is a declaration.
                if (left_punct_pins_expression_operand(prev)
                    && !colon_closes_label(p, index_alive_offset(p, i, -1))) return {};
                if (is_expr_kind(t->kind) && cast_precedes(p, i)) return {};
            }
        }

        auto rep = fresh(NodeKind::ReferenceType, *t, *amp); rep->punct_id = amp->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

class LateReferenceTypeRule : public ReferenceTypeRule {
public:
    std::string_view name() const override { return "late-reference-type"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (!can_compose_late_type(p, peek(p, i))
            && !abstract_ptr_operator_follows(p, i)
            && !declares_range_variable(p, i)
            && !angle::starts_template_parameter(p, i)
            && !late_template_id_starts_declaration(p, i, PunctuatorId::Amp)
            && !late_template_id_starts_declaration(p, i, PunctuatorId::LogicalAnd)) return {};
        return ReferenceTypeRule::apply(p, i);
    }
};

}  // namespace

RulePtr make_reference_type_rule() { return std::make_unique<ReferenceTypeRule>(); }

RulePtr make_late_reference_type_rule() {
    return std::make_unique<LateReferenceTypeRule>();
}
