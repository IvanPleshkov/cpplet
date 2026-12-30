#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"
#include "parser/angle_disambig.h"

using namespace rules;

namespace {

// #622 — the explicit member-operator spelling `it.operator->()`.
// `operator@` folds to its own OperatorName node, which no downstream
// stage recognises in a member slot: scope-builder registers an
// operator member under the STRING key `"operator->"` (scope_builder's
// `operator_name_text`) and both the resolver and the IR member-call
// path key on a NameRef's `text`. So spell the operator here and hand
// the rest of the pipeline the NameRef it already knows how to
// resolve. Only the punctuator operators are spelled — a conversion
// operator retains its target tree in a NameRef wrapper; the resolver
// interns its composite spelling after substitution.
std::string_view spell_member_operator(const Node& n) {
    // `operator new[]` / `operator delete[]` set punct_id=LeftBracket
    // as their array-form marker alongside keyword_id — never an
    // `operator[]`. A keyword_id also marks a builtin-target
    // conversion operator. Neither is a member-call spelling.
    // `a.operator co_await()` is (#775).
    if (n.keyword_id == KeywordId::CoAwait) return "operator co_await";
    if (n.keyword_id != KeywordId::Invalid) return {};
    if (n.punct_id == PunctuatorId::Invalid) return {};
    return spell_operator_punct(n.punct_id);
}

// `Expr . NameRef` or `Expr -> NameRef` → MemberAccess. Tighter
// binding than any binary op, so this rule sits above `binary-op` in
// priority.
class MemberAccessRule : public Rule {
public:
    std::string_view name() const override { return "member-access"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Dot || pid == PunctuatorId::Arrow; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* obj = peek(p, i);
        const Node* op = peek(p, i, 1);
        const Node* member = peek(p, i, 2);
        if (!obj || !is_expr_kind(obj->kind)) return {};
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (op->punct_id != PunctuatorId::Dot
            && op->punct_id != PunctuatorId::Arrow) return {};
        // Pseudo-destructor / explicit-destructor-call shape:
        // `recv.~Name` or `recv->~Name`. The `~` arrives as a
        // standalone TokenPunct(Tilde) followed by the class NameRef
        // — fold the two-token suffix into a single NameRef whose
        // text is "~Name" so the downstream resolver / IR lowerer
        // can recognise it as a dtor-name. cpplet's
        // `std::allocator_traits<…>::destroy` emits exactly this
        // shape; without the fold, MemberAccess gives up and the
        // bare `~` parses as a unary-not on a functional cast.
        // The class can be qualified, `p->B::~B()`: what stands between the
        // operator and the `~` is folded and a `::` follows it.
        bool pseudo_dtor = false;
        std::size_t member_off = 2;
        const bool qualified_dtor = is_punct(peek(p, i, 3), PunctuatorId::ScopeResolution)
            && is_punct(peek(p, i, 4), PunctuatorId::Tilde);
        const std::size_t tilde_off = qualified_dtor ? 4 : 2;
        if (is_punct(peek(p, i, tilde_off), PunctuatorId::Tilde)) {
            const Node* name = peek(p, i, tilde_off + 1);
            // `p->~S<int>()`: a destructor is only named to be called, so
            // what `<` opens behind the name is its template arguments.
            // The name waits for them.
            if (name && name->kind == NodeKind::NameRef
                && (is_punct(peek(p, i, tilde_off + 2), PunctuatorId::Less)
                    || opens_list(peek(p, i, tilde_off + 2)))) return {};
            if (name && (name->kind == NodeKind::TemplateId || name->kind == NodeKind::DecltypeExpr
                         || (name->kind == NodeKind::NameRef
                             && !name->text.empty()))) {
                pseudo_dtor = true;
                if (!qualified_dtor) member = name;
                member_off = tilde_off + 1;
            }
        }
        // CB-138: also accept a TemplateId in the member slot
        // (`obj.fn<I>(args)` / `obj->fn<I>(args)`). The TemplateId
        // already pinned its head name and template-arg list
        // during its own fold, and the downstream resolver /
        // lowerer recognise `MemberAccess(recv, TemplateId)` via
        // the TemplateId's head NameRef. Gate on the next-slot
        // being a `ParenGroup` / `ParenExpr` so we don't eat a
        // deduction-guide trailing return type (`pair(T1, T2) ->
        // pair<T1, T2>;` — `->` followed by a TemplateId, then
        // `;` rather than parens, is the trailing-return shape).
        // #627 — explicit qualification disambiguates a member that
        // several bases declare: `d.B1::x`, `d.B2::x`. `B1::x` folds
        // to a `QualifiedName` long before we get here (qualified-name
        // sits far above member-access in priority), so without this
        // the whole `d . QualifiedName` triple never folded and the
        // statement rules swallowed the qualified half on its own.
        // #622 — the explicit member-operator spelling
        // `it.operator->()` / `obj.operator()(a)` / `obj.operator[](i)`.
        // `operator@` folds to a standalone OperatorName (operator-name
        // sits above member-access in priority), so without accepting it
        // in the member slot the `recv . operator@` triple never folded
        // and the enclosing statement was left as loose tokens. Gated on
        // a call tail like the TemplateId case, or on the end of the
        // statement, `requires { f.operator(); }`: a non-static member
        // is only ever usable as the callee of a call, and the gate
        // keeps us clear of any declarator shape.
        if (!member) return {};
        if (member->kind != NodeKind::NameRef
            && member->kind != NodeKind::TemplateId
            && member->kind != NodeKind::QualifiedName
            && member->kind != NodeKind::OperatorName
            && !(pseudo_dtor && member->kind == NodeKind::DecltypeExpr)) return {};
        // `f<1 | 2>(4).m`: the object is the call.
        if (operand_waits_for_list(p, i)) return {};
        // `m.get1<P[4]>(1)`: the member is the template-id (angle_roles.h).
        if (member->kind == NodeKind::NameRef && !pseudo_dtor
            && opens_list(peek(p, i, member_off + 1))) return {};
        // #3110 — `m.get<P[4]>()`: a member NAME whose `<` closes into
        // an EMPTY call group is a member template called with no
        // arguments — `a < b > ()` has no comparison reading, `()` being
        // no operand. Wait for template-id-typed to fold `get<…>` (its
        // empty-call signal), then take the TemplateId member below.
        // Without the wait `m . get` folds first, and inside an
        // expression paren — where `P[4]` is a subscript, no type
        // evidence — binary-op claims the `<`.
        if (member->kind == NodeKind::NameRef && !pseudo_dtor
            && is_punct(peek(p, i, member_off + 1), PunctuatorId::Less)) {
            const std::size_t lt = index_alive_offset(p, i, member_off + 1);
            const angle::Match m =
                angle::match_forward(p, lt, angle::kFwdExpressionAngle);
            if (m.matched && !m.split_close) {
                const Node* call = nullptr;
                for (std::size_t k = m.close_idx + 1; k < p.children.size(); ++k)
                    if (p.children[k]) { call = p.children[k].get(); break; }
                if (call && call->kind == NodeKind::ParenGroup) {
                    bool any_alive = false;
                    for (const auto& c : call->children)
                        if (c) { any_alive = true; break; }
                    if (!any_alive) return {};
                }
            }
        }
        std::string_view op_member_text;
        if (member->kind == NodeKind::TemplateId
            || member->kind == NodeKind::OperatorName) {
            const Node* after_member = peek(p, i, member_off + 1);
            // #2659 — or the triple is the WHOLE content of a paren
            // group: `(tm.t<long>)(21)` / `(tm.template t<int>)(21)` /
            // `(s.operator+)(t)`. Parentheses around an id-expression
            // change nothing about it, the call tail sits outside the
            // group where we cannot see it, and a group holding only
            // `obj . member` is no declarator.
            const bool whole_paren_group =
                !after_member && p.kind == NodeKind::ParenGroup
                && !peek(p, i, -1);
            // #3090 — `o.vt<21>`: a static member VARIABLE template
            // named through an object ([expr.ref]/7.1) takes no call.
            // The call-tail gate guards `->` against a deduction
            // guide's trailing `-> S<T>`; nothing declares after `.`.
            // Nor does it after a name: `p->vt<2>`, `this->vt<2>`.
            const bool dot_template_id = member->kind == NodeKind::TemplateId
                && (op->punct_id == PunctuatorId::Dot
                    || obj->kind == NodeKind::NameRef
                    || obj->kind == NodeKind::ThisExpr
                    || obj->kind == NodeKind::MemberAccess
                    || member->names_variable_template);
            // `x.operator() == p`: behind the name of an operator that is a symbol no other token belongs to it.
            const bool ends_operand = !after_member || is_punct(after_member, PunctuatorId::Semicolon)
                || (!spell_member_operator(*member).empty()
                    && (is_punct(after_member, PunctuatorId::Comma) || is_punct(after_member, PunctuatorId::Question)
                        || is_punct(after_member, PunctuatorId::Colon) || is_punct(after_member, PunctuatorId::Equal)
                        || is_punct(after_member, PunctuatorId::NotEqual) || is_punct(after_member, PunctuatorId::LogicalAnd)
                        || is_punct(after_member, PunctuatorId::LogicalOr)));
            const bool ends_statement = member->kind == NodeKind::OperatorName && ends_operand;
            if (!whole_paren_group && !dot_template_id && !ends_statement
                && (!after_member
                    || (after_member->kind != NodeKind::ParenGroup
                         && after_member->kind != NodeKind::ParenExpr))) {
                return {};
            }
        }
        if (member->kind == NodeKind::OperatorName) {
            op_member_text = spell_member_operator(*member);
            if (op_member_text.empty()
                && !conv_target_of_operator_name(*member)) return {};
        }
        // Guard against eating a function-call argument tail.
        // For chains like `a.foo(5).bar()`, after `(5)` has folded to
        // a `ParenExpr`, we get `[…, MemberAccess(a, foo), ParenExpr(5),
        // ., bar, …]`. Without this check, member-access greedily
        // folds `[ParenExpr, ., bar]` before `func-call` can match
        // `[MemberAccess, ParenExpr]`. Defer when `obj` is a
        // `ParenExpr` whose preceding sibling is itself an Expr —
        // that's the call-arg-tail shape.
        // Exception (#1075): `if (a) (s).m();` / `if (a) (ps)->m();`.
        // The Expr to our left is the CONDITION of a control-flow head,
        // so `(s)` opens the braceless BODY, not a call-arg tail — there
        // is no outer call for us to defer to and the guard would defer
        // forever, stranding the keyword as a bare `TokenKw` (which
        // lowers to a Placeholder and traps). Same question, same table
        // and same walk as func-call's own paren guard (#1055).
        if (obj->kind == NodeKind::ParenExpr && i > 0) {
            // `mk().operator+(4).x` as well: the member is still to be folded.
            const Node* prev = peek(p, i, -1);
            if (prev && (is_expr_kind(prev->kind) || prev->kind == NodeKind::OperatorName)
                && !opens_braceless_body(p, i, -1)) return {};
            // `make()(4).x`, with `make()` still to be folded.
            if (prev && prev->kind == NodeKind::ParenGroup && prev->children.empty()) return {};
        }
        // The paren to our left may still BELONG to an unfolded
        // `typeid` — `typeid (D) . name()` must fold as
        // `TypeidExpr(D)` first and member-access on top of THAT;
        // grabbing `(D).name` strands the keyword (#626). Mirror of
        // func-call's decltype guard. (`sizeof (x).f` is NOT gated:
        // there the grammar really does bind `.f` inside the operand.)
        if ((obj->kind == NodeKind::ParenExpr
              || obj->kind == NodeKind::ParenGroup)
            && i > 0 && is_kw(peek(p, i, -1), KeywordId::Typeid)) {
            return {};
        }
        // Guard against a chain like `a->b[0]->c.d` collapsing the
        // inner `c.d` before subscript-expr forms `(a->b)[0]`. If the
        // lhs is a bare NameRef and the slot just before it is `->`
        // or `.`, we're the member-name of an outer access whose
        // intervening subscript hasn't folded yet. Defer so the outer
        // `[..., SubscriptExpr, ->, c]` can fire with `c` as its
        // NameRef member slot on a later pass; the trailing `.d` then
        // folds on top of the resulting MemberAccess.
        if (obj->kind == NodeKind::NameRef && i > 0) {
            const Node* prev = peek(p, i, -1);
            if (is_punct(prev, PunctuatorId::Arrow)
                || is_punct(prev, PunctuatorId::Dot)) {
                return {};
            }
        }

        auto rep = fresh(NodeKind::MemberAccess, *obj, *member);
        rep->punct_id = op->punct_id;
        rep->children.push_back(std::move(p.children[i]));
        if (pseudo_dtor) {
            // Mark the MemberAccess itself as a destructor-call —
            // when the trailing class-name later substitutes (e.g.
            // `~T()` with `T = int`) the method slot becomes a
            // BuiltinType, but the dtor-call shape still holds. The
            // resolver / lowerer read this flag from the parent.
            // The leading `~` token is consumed alongside the class
            // name — the member-off check above guarantees that it
            // stands right in front of it.
            const std::size_t tilde_idx = index_alive_offset(p, i, tilde_off);
            const std::size_t name_idx = index_alive_offset(p, i, member_off);
            Node& name_node = *p.children[name_idx];
            name_node.start_loc = p.children[tilde_idx]->start_loc;
            // (On a TemplateId the flag says that its default arguments
            // are filled in.)
            if (name_node.kind == NodeKind::NameRef) name_node.is_destructor_name = true;
            rep->is_destructor_name = true;
            NodePtr named = std::move(p.children[name_idx]);
            if (qualified_dtor) {
                NodePtr owner = std::move(p.children[index_alive_offset(p, i, 2)]);
                if (owner->kind != NodeKind::QualifiedName) {
                    auto path = fresh(NodeKind::QualifiedName, *owner, *named);
                    path->children.push_back(std::move(owner));
                    owner = std::move(path);
                }
                owner->end_loc = named->end_loc;
                owner->children.push_back(std::move(named));
                owner->is_destructor_name = true;   // not the `~T` that a `T` = `n::S` makes
                named = std::move(owner);
            }
            rep->end_loc = named->end_loc;
            rep->children.push_back(std::move(named));
            return {name_idx + 1 - i, std::move(rep)};
        }
        if (conv_target_of_operator_name(*member)) {
            // Retain the target tree for substitution. The resolver
            // interns its spelling after resolving the target's names.
            auto name = fresh(NodeKind::NameRef, *member, *member);
            name->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            rep->children.push_back(std::move(name));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        if (!op_member_text.empty()) {
            // Replace the OperatorName with the NameRef spelling every
            // downstream stage keys on (#622). The text is a static
            // literal, so the string_view outlives the AST.
            auto name = fresh(NodeKind::NameRef, *member, *member);
            name->text = op_member_text;
            rep->children.push_back(std::move(name));
            return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
        }
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_member_access_rule() { return std::make_unique<MemberAccessRule>(); }
