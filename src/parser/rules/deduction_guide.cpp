#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// C++17 class-template argument deduction guide
// ([temp.deduct.guide]) — a FUNCTION-DECLARATION shape, not a call:
//
//   template-head explicit-specifier NAME ( parameter-declaration-clause ) ->
//       simple-template-id ;
//
// #1191 — prefold now marks the guide's parameter parens as a
// declarator context (`parser.cpp`, the `template < … > NAME (`
// silhouette), so the clause is decoded by the SAME machinery a
// function declaration's is (`param-list` / `array-ref-param` /
// `func-param-rescue`) and the raw shape reaching this rule is
//
//   TemplateParamList(<T, U>)
//   NameRef Tmpl
//   ParenGroup( ParamList(ParamDecl…) )
//   TokenPunct(->)
//   TemplateId | ExprStmt(TemplateId)
//   TokenPunct(;)                       // when the tail is bare
//
// Before #1191 only the EXPRESSION-shaped clause folded — `W(T)`
// became `CallExpr(NameRef, ArgList)` — so every guide whose
// parameter is a declarator that is not also an expression
// (`const C (&)[N]`, `const T&`, `T*`, `Ts...`) stranded as loose
// Root siblings and CTAD through it could not work at all. That
// legacy shape is still accepted (a template head ending in `>>`
// never gets the prefold mark) and is CONVERTED to a ParamList here,
// so the node has ONE representation:
//
//   DeductionGuide
//     TemplateParamList   // explicit template params
//     ParamList           // guide parameter declarations
//     TemplateId          // result type spelled `Tmpl<T, U>`
//     RequiresClause      // if there is one
//     TokenKw explicit    // if there is one; its condition, a ParenExpr, follows
//
// `apply_ctad` (semantics) walks the enclosing class template's
// guide list and matches against the user-call's args. The implicit
// "aggregate deduction candidate" generated for aggregate templates
// still lives in `apply_ctad`'s hardcoded single-array-field path —
// guides only add the explicit user-written form.
class DeductionGuideRule : public Rule {
public:
    std::string_view name() const override { return "deduction-guide"; }
    bool accepts_first_kind(NodeKind k) const override {
        return k == NodeKind::TemplateParamList || k == NodeKind::NameRef
            || k == NodeKind::CallExpr || k == NodeKind::TokenKw;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }

    // The trailing `Tmpl<…>` result type, in either of the two shapes
    // the sweep can leave it in: bare, or already wrapped by
    // `expr-stmt`. Returns null when `n` is neither.
    static const Node* result_tid(const Node* n) {
        if (!n) return nullptr;
        if (n->kind == NodeKind::TemplateId) return n;
        if (n->kind == NodeKind::ExprStmt
            && n->children.size() == 1
            && n->children[0]
            && n->children[0]->kind == NodeKind::TemplateId) {
            return n->children[0].get();
        }
        return nullptr;
    }

    // One `ArgList` child of the legacy expression-shaped clause as a
    // `ParamDecl`. Mirrors what `param-list` builds for the same
    // source text: the PackExpansion wrapper is unwrapped and the
    // pack-ness moved onto the ParamDecl (CB-104's contract), so
    // downstream sees one shape whichever path produced it.
    static NodePtr arg_as_param_decl(const Node& a) {
        const Node* pattern = &a;
        bool is_pack = a.is_pack;
        if (a.kind == NodeKind::PackExpansion
            && !a.children.empty() && a.children[0]) {
            pattern = a.children[0].get();
            is_pack = true;
        }
        auto pd = fresh(NodeKind::ParamDecl, a, a);
        pd->is_pack = is_pack;
        pd->children.push_back(deep_copy(*pattern));
        return pd;
    }

    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* tpl = peek(p, i);
        if (!tpl) return {};
        const bool has_template = tpl->kind == NodeKind::TemplateParamList;
        if (tpl->kind == NodeKind::TokenKw && tpl->keyword_id != KeywordId::Explicit) return {};
        // The guide begins with its template head or with `explicit`.
        if (!has_template && (follows_explicit(p, i) || under_template_head(p, i))) return {};
        std::size_t head_off = has_template ? 1 : 0;
        std::size_t req_kw = SIZE_MAX;
        std::size_t req_last = SIZE_MAX;
        if (has_template && is_kw(peek(p, i, head_off), KeywordId::Requires)) {
            req_kw = index_alive_offset(p, i, head_off);
            req_last = scan_requires_clause(p, req_kw);
            if (req_last == SIZE_MAX) return {};
            while (index_alive_offset(p, i, head_off) <= req_last) ++head_off;
        }

        // `explicit`, `explicit(sizeof(T) > 1)` ([temp.deduct.guide]/1)
        std::size_t explicit_slots = 0;
        const std::size_t explicit_at = head_off;
        if (is_kw(peek(p, i, head_off), KeywordId::Explicit)) {
            const Node* const condition = peek(p, i, head_off + 1);
            if (condition && condition->kind == NodeKind::ParenGroup) return {};   // not folded yet
            explicit_slots = condition && condition->kind == NodeKind::ParenExpr ? 2 : 1;
            head_off += explicit_slots;
        }

        // Slot 1 is either the folded declarator (`NameRef` +
        // `ParenGroup(ParamList)`, two siblings) or the legacy
        // expression fold (`CallExpr(NameRef, ArgList)`, one).
        const Node* second = peek(p, i, head_off);
        if (!second) return {};
        std::size_t decl_slots = 0;   // siblings the declarator occupies
        const Node* gname = nullptr;  // the guide's NAME
        const Node* clause = nullptr; // ParamList or legacy ArgList
        if (second->kind == NodeKind::NameRef) {
            const Node* pg = peek(p, i, head_off + 1);
            if (!pg || pg->kind != NodeKind::ParenGroup) return {};
            // An empty parameter clause is a ParenGroup with no
            // children — `param-list` has nothing to fold there.
            if (!pg->children.empty()) {
                if (pg->children.size() != 1 || !pg->children[0]
                    || pg->children[0]->kind != NodeKind::ParamList) {
                    return {};
                }
                clause = pg->children[0].get();
            }
            gname = second;
            decl_slots = 2;
        } else if (second->kind == NodeKind::CallExpr
                   && second->children.size() == 2
                   && second->children[0] && second->children[1]
                   && second->children[0]->kind == NodeKind::NameRef
                   && second->children[1]->kind == NodeKind::ArgList) {
            gname = second->children[0].get();
            clause = second->children[1].get();
            decl_slots = 1;
        } else {
            return {};
        }

        const Node* arrow = peek(p, i, head_off + decl_slots);
        if (!is_punct(arrow, PunctuatorId::Arrow)) return {};
        const Node* tail = peek(p, i, head_off + 1 + decl_slots);
        const Node* tid = result_tid(tail);
        if (!tid) return {};
        // [temp.deduct.guide]: the guide's name is the class
        // template's own name, which is also the result's head.
        if (!tid->children.empty() && tid->children[0]
            && tid->children[0]->kind == NodeKind::NameRef
            && gname->text != tid->children[0]->text) return {};

        // The `;` terminating the declaration. When `expr-stmt`
        // already claimed it the tail is an ExprStmt and there is
        // nothing left; otherwise it is still a sibling and must be
        // consumed here — leaving it behind stranded a stray
        // `(TokenPunct ;)` at Root for every guide (#1191).
        long last_off = head_off + 1 + static_cast<long>(decl_slots);
        if (is_punct(peek(p, i, last_off + 1), PunctuatorId::Semicolon)) {
            ++last_off;
        } else if (tail->kind != NodeKind::ExprStmt) {
            return {};
        }
        // `consumed` is a RAW sibling span (the driver tombstones
        // `[i+1, i+consumed)` by index), while every `peek(p, i, k)`
        // above counted ALIVE siblings. With tombstones between them
        // — the `W < T >` -> TemplateId fold in the guide's own result
        // leaves three — a raw count of the alive slots erases the
        // wrong window and leaves the tail of the guide live with its
        // children moved out. ONE conversion for all three rules that
        // hit this (#1209).
        const std::size_t consumed = raw_span(p, i, static_cast<std::size_t>(last_off) + 1);
        if (!consumed) return {};

        const std::size_t explicit_index[] = {index_alive_offset(p, i, explicit_at), index_alive_offset(p, i, explicit_at + 1)};
        auto rep = fresh(NodeKind::DeductionGuide, *tpl, *tail);
        if (has_template) rep->children.push_back(std::move(p.children[i]));
        else rep->children.push_back(fresh(NodeKind::TemplateParamList, *tpl, *tpl));
        // ONE representation for the parameter clause: a ParamList of
        // ParamDecls, whether it arrived folded by `param-list` or as
        // the legacy ArgList.
        if (clause && clause->kind == NodeKind::ParamList) {
            Node& pg = *p.children[index_alive_offset(p, i, head_off + 1)];
            rep->children.push_back(std::move(pg.children[0]));
        } else {
            auto pl = clause ? fresh(NodeKind::ParamList, *clause, *clause)
                             : fresh(NodeKind::ParamList, *tpl, *tpl);
            if (clause) {
                for (const auto& a : clause->children) {
                    if (a) pl->children.push_back(arg_as_param_decl(*a));
                }
            }
            rep->children.push_back(std::move(pl));
        }
        // The result TemplateId, out of whichever wrapper holds it.
        Node& tail_owner =
            *p.children[index_alive_offset(p, i, head_off + 1 + decl_slots)];
        if (tail_owner.kind == NodeKind::ExprStmt) {
            rep->children.push_back(std::move(tail_owner.children[0]));
        } else {
            rep->children.push_back(
                std::move(p.children[index_alive_offset(p, i,
                                                        head_off + 1 + decl_slots)]));
        }
        if (req_kw != SIZE_MAX) {
            rep->children.push_back(take_requires_clause(p, req_kw, req_last));
        }
        for (std::size_t k = 0; k < explicit_slots; ++k)
            rep->children.push_back(std::move(p.children[explicit_index[k]]));
        return {consumed, std::move(rep)};
    }
};

}  // namespace

RulePtr make_deduction_guide_rule() {
    return std::make_unique<DeductionGuideRule>();
}
