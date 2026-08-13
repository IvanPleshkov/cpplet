#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Expr . NameRef` or `Expr -> NameRef` → MemberAccess. Tighter
// binding than any binary op, so this rule sits above `binary-op` in
// priority.
class MemberAccessRule : public Rule {
public:
    std::string_view name() const override { return "member-access"; }
    bool accepts_first_kind(NodeKind k) const override { return is_expr_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Dot || pid == PunctuatorId::Arrow; }
    std::size_t lookforward() const override { return 4; }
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
        bool pseudo_dtor = false;
        std::size_t member_off = 2;
        if (member && member->kind == NodeKind::TokenPunct
            && member->punct_id == PunctuatorId::Tilde) {
            const Node* name = peek(p, i, 3);
            if (name && name->kind == NodeKind::NameRef
                && !name->text.empty()) {
                pseudo_dtor = true;
                member = name;
                member_off = 3;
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
        if (!member) return {};
        if (member->kind != NodeKind::NameRef
            && member->kind != NodeKind::TemplateId
            && member->kind != NodeKind::QualifiedName) return {};
        if (member->kind == NodeKind::TemplateId) {
            const Node* after_member = peek(p, i, member_off + 1);
            if (!after_member
                || (after_member->kind != NodeKind::ParenGroup
                     && after_member->kind != NodeKind::ParenExpr)) {
                return {};
            }
        }
        // Guard against eating a function-call argument tail.
        // For chains like `a.foo(5).bar()`, after `(5)` has folded to
        // a `ParenExpr`, we get `[…, MemberAccess(a, foo), ParenExpr(5),
        // ., bar, …]`. Without this check, member-access greedily
        // folds `[ParenExpr, ., bar]` before `func-call` can match
        // `[MemberAccess, ParenExpr]`. Defer when `obj` is a
        // `ParenExpr` whose preceding sibling is itself an Expr —
        // that's the call-arg-tail shape.
        if (obj->kind == NodeKind::ParenExpr && i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && is_expr_kind(prev->kind)) return {};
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
            // NameRef — the member-off check above guarantees
            // `member_off == 3`.
            const std::size_t tilde_idx = index_alive_offset(p, i, 2);
            const std::size_t name_idx = index_alive_offset(p, i, 3);
            Node& name_node = *p.children[name_idx];
            name_node.start_loc = p.children[tilde_idx]->start_loc;
            name_node.is_destructor_name = true;
            rep->is_destructor_name = true;
            rep->children.push_back(std::move(p.children[name_idx]));
            return {name_idx + 1 - i, std::move(rep)};
        }
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_member_access_rule() { return std::make_unique<MemberAccessRule>(); }
