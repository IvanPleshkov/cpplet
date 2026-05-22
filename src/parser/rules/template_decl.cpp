#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[template, <, params, >]` → TemplateParamList. Runs at high
// priority so the `<` / `>` of the parameter list don't get
// swallowed by `binary-op`. After this rule fires the trailing
// declaration (ClassDecl / FuncDef / FuncDecl) can form against the
// already-clean TemplateParamList without interference. The
// wrapping into `TemplateDecl` is then done by a separate rule that
// matches `[TemplateParamList, decl]`.
//
// Param kinds:
//   - `typename T` / `class T` [`= default-type`] → TemplateTypeParam.
//   - `Type N` [`= default-expr`] → TemplateNonTypeParam.
// All comma-separated. Default args optional.
class TemplateParamListRule : public Rule {
public:
    std::string_view name() const override { return "template-param-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Template; }
    // Position 2 is always `<` opening the template-param list.
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Less; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* tkw = peek(p, i);
        const Node* lt = peek(p, i, 1);
        if (!is_kw(tkw, KeywordId::Template)) return {};
        if (!is_punct(lt, PunctuatorId::Less)) return {};

        // Find matching `>`, allowing `>>` to count as two `>`s.
        std::size_t j = i + 2;
        int depth = 1;
        bool split_close = false;
        while (j < p.children.size()) {
            const Node* x = peek(p, j);
            if (is_punct(x, PunctuatorId::Less)) {
                ++depth;
            } else if (is_punct(x, PunctuatorId::Greater)) {
                if (--depth == 0) break;
            } else if (is_punct(x, PunctuatorId::RightShift)) {
                depth -= 2;
                if (depth <= 0) {
                    split_close = (depth < 0);
                    depth = 0;
                    break;
                }
            }
            ++j;
        }
        if (j >= p.children.size() || depth != 0) return {};
        const std::size_t gt_idx = j;

        // Walk param region in TWO phases: first VALIDATE every param
        // and collect the indices we'll move from `p.children`,
        // without moving anything; only on full success commit the
        // moves. Moving before validation succeeds leaves null
        // unique_ptrs behind if a later param turns out malformed,
        // which segfaults the parent step() on the next pass.
        enum class Kind { TypeParam, TemplateTemplateParam, NonTypeParam };
        struct Slot {
            Kind kind;
            KeywordId kw_id = KeywordId::Invalid;
            bool is_pack = false;
            std::size_t type_or_inner_idx = SIZE_MAX; // for non-type / template-template
            std::size_t name_idx = SIZE_MAX;
            std::size_t default_idx = SIZE_MAX;
            // CB-74 — set when name_idx points at a pre-folded
            // BinaryOp(=, NameRef, TypeShape) carrying the param's
            // name + default in one slot. The commit phase peels the
            // BinaryOp and splices the name + default directly into
            // the TemplateTypeParam.
            bool binary_assign_slot = false;
        };
        std::vector<Slot> slots;
        std::size_t k = i + 2;
        bool expect_param = (k < gt_idx);
        while (k < gt_idx) {
            const Node* x = peek(p, k);
            if (is_punct(x, PunctuatorId::Comma)) {
                if (expect_param) return {};
                expect_param = true;
                ++k;
                continue;
            }
            if (!expect_param) return {};

            // typename T / class T [= default-type] — TypeParam.
            if (x && x->kind == NodeKind::TokenKw
                && (x->keyword_id == KeywordId::Typename
                    || x->keyword_id == KeywordId::Class)) {
                Slot s; s.kind = Kind::TypeParam; s.kw_id = x->keyword_id;
                std::size_t kw_offset = 1;
                if (k + kw_offset < gt_idx
                    && is_punct(peek(p, k + kw_offset), PunctuatorId::Ellipsis)) {
                    s.is_pack = true;
                    ++kw_offset;
                }
                const Node* name = peek(p, k + kw_offset);
                std::size_t consume = kw_offset;
                // CB-74 — `binary-op` may have already folded
                // `Name = DefaultType` into a `BinaryOp(=, NameRef,
                // TypeShape)` before this rule fires (template-param-
                // list runs at high priority but TemplateId / leaf-
                // type folding happens first, and `binary-op` claims
                // `NameRef = TemplateId` ahead of us when two
                // defaults each contain a `<...>` — the param-list's
                // own `>` matching counts depth correctly but the
                // intra-param `=` got grabbed first). Recognise the
                // pre-folded `BinaryOp(=)` shape and unpack the
                // name + default in place; commit phase below
                // borrows the children straight out of the BinaryOp.
                if (name && name->kind == NodeKind::BinaryOp
                    && name->punct_id == PunctuatorId::Assign
                    && name->children.size() == 2
                    && name->children[0]
                    && name->children[0]->kind == NodeKind::NameRef
                    && name->children[1]
                    && is_type_kind(name->children[1]->kind)) {
                    s.name_idx = k + kw_offset;
                    s.binary_assign_slot = true;
                    consume += 1;
                } else if (name && name->kind == NodeKind::NameRef) {
                    s.name_idx = k + kw_offset;
                    consume += 1;
                }
                if (!s.binary_assign_slot
                    && k + consume < gt_idx
                    && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                    const Node* def = peek(p, k + consume + 1);
                    if (!def || !is_type_kind(def->kind)) return {};
                    s.default_idx = k + consume + 1;
                    consume += 2;
                }
                slots.push_back(s);
                k += consume;
                expect_param = false;
                continue;
            }

            // template <inner> class/typename [Name] [= default] —
            // TemplateTemplateParam.
            if (x && x->kind == NodeKind::TemplateParamList) {
                Slot s; s.kind = Kind::TemplateTemplateParam;
                s.type_or_inner_idx = k;
                std::size_t off = 1;
                if (k + off < gt_idx
                    && is_punct(peek(p, k + off), PunctuatorId::Ellipsis)) {
                    s.is_pack = true;
                    ++off;
                }
                const Node* kw_cls = peek(p, k + off);
                if (!is_kw(kw_cls, KeywordId::Class)
                    && !is_kw(kw_cls, KeywordId::Typename)) return {};
                s.kw_id = kw_cls->keyword_id;
                ++off;
                const Node* name = peek(p, k + off);
                std::size_t consume = off;
                if (name && name->kind == NodeKind::NameRef) {
                    s.name_idx = k + off;
                    consume += 1;
                }
                if (k + consume < gt_idx
                    && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                    const Node* def = peek(p, k + consume + 1);
                    if (!def
                        || (def->kind != NodeKind::NameRef
                             && def->kind != NodeKind::QualifiedName
                             && def->kind != NodeKind::TemplateId)) return {};
                    s.default_idx = k + consume + 1;
                    consume += 2;
                }
                slots.push_back(s);
                k += consume;
                expect_param = false;
                continue;
            }

            // Type Name [= default-expr] — NonTypeParam.
            if (x && is_type_kind(x->kind)) {
                Slot s; s.kind = Kind::NonTypeParam;
                s.type_or_inner_idx = k;
                std::size_t type_consume = 1;
                if (k + type_consume < gt_idx
                    && is_punct(peek(p, k + type_consume),
                                  PunctuatorId::Ellipsis)) {
                    s.is_pack = true;
                    ++type_consume;
                }
                const Node* name = peek(p, k + type_consume);
                if (!name || name->kind != NodeKind::NameRef) return {};
                s.name_idx = k + type_consume;
                std::size_t consume = type_consume + 1;
                if (k + consume < gt_idx
                    && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                    const Node* def = peek(p, k + consume + 1);
                    if (!def || !is_expr_kind(def->kind)) return {};
                    s.default_idx = k + consume + 1;
                    consume += 2;
                }
                slots.push_back(s);
                k += consume;
                expect_param = false;
                continue;
            }

            return {};
        }
        if (expect_param) return {};

        // Validation passed — commit the moves.
        auto param_list = fresh(NodeKind::TemplateParamList, *tkw, *peek(p, gt_idx));
        for (const Slot& s : slots) {
            switch (s.kind) {
                case Kind::TypeParam: {
                    const Node& head = (s.name_idx != SIZE_MAX)
                        ? *p.children[s.name_idx]
                        : *peek(p, gt_idx);
                    auto tp = fresh(NodeKind::TemplateTypeParam, head, head);
                    tp->keyword_id = s.kw_id;
                    tp->is_pack = s.is_pack;
                    if (s.binary_assign_slot && s.name_idx != SIZE_MAX) {
                        // Peel the pre-folded BinaryOp(=, NameRef,
                        // DefaultType) into the TemplateTypeParam's
                        // (Name, Default) children. CB-74.
                        NodePtr bop = std::move(p.children[s.name_idx]);
                        if (bop && bop->children.size() == 2) {
                            tp->children.push_back(std::move(bop->children[0]));
                            tp->children.push_back(std::move(bop->children[1]));
                        }
                    } else {
                        if (s.name_idx != SIZE_MAX) {
                            tp->children.push_back(std::move(p.children[s.name_idx]));
                        }
                        if (s.default_idx != SIZE_MAX) {
                            tp->children.push_back(std::move(p.children[s.default_idx]));
                        }
                    }
                    param_list->children.push_back(std::move(tp));
                    break;
                }
                case Kind::TemplateTemplateParam: {
                    const Node& head = (s.name_idx != SIZE_MAX)
                        ? *p.children[s.name_idx]
                        : *p.children[s.type_or_inner_idx];
                    auto tp = fresh(NodeKind::TemplateTemplateParam, head, head);
                    tp->keyword_id = s.kw_id;
                    tp->is_pack = s.is_pack;
                    tp->children.push_back(std::move(p.children[s.type_or_inner_idx]));
                    if (s.name_idx != SIZE_MAX) {
                        tp->children.push_back(std::move(p.children[s.name_idx]));
                    }
                    if (s.default_idx != SIZE_MAX) {
                        tp->children.push_back(std::move(p.children[s.default_idx]));
                    }
                    param_list->children.push_back(std::move(tp));
                    break;
                }
                case Kind::NonTypeParam: {
                    auto ntp = fresh(NodeKind::TemplateNonTypeParam,
                                      *p.children[s.type_or_inner_idx],
                                      *p.children[s.name_idx]);
                    ntp->is_pack = s.is_pack;
                    ntp->children.push_back(std::move(p.children[s.type_or_inner_idx]));
                    ntp->children.push_back(std::move(p.children[s.name_idx]));
                    if (s.default_idx != SIZE_MAX) {
                        ntp->children.push_back(std::move(p.children[s.default_idx]));
                    }
                    param_list->children.push_back(std::move(ntp));
                    break;
                }
            }
        }

        RuleResult result;
        result.consumed = gt_idx + 1 - i;
        result.replacement = std::move(param_list);
        if (split_close) {
            const Node& src = *peek(p, gt_idx);
            auto gt_tok = std::make_unique<Node>();
            gt_tok->kind = NodeKind::TokenPunct;
            gt_tok->punct_id = PunctuatorId::Greater;
            gt_tok->start_loc = src.start_loc;
            gt_tok->end_loc = src.end_loc;
            result.trailing = std::move(gt_tok);
        }
        return result;
    }
};

// `[TemplateParamList, [requires, Expr]?, decl]` → TemplateDecl. Runs
// at the top-level declaration cluster after the inner decl has
// formed. The optional `requires <Expr>` clause folds into a
// RequiresClause node and sits between the params and the decl, so
// TemplateDecl carries either (TemplateParamList, decl) or
// (TemplateParamList, RequiresClause, decl).
class TemplateDeclRule : public Rule {
public:
    std::string_view name() const override { return "template-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TemplateParamList; }
    // Allowed at file/namespace scope (free templates) and inside a
    // ClassBody (member templates).
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* pl = peek(p, i);
        if (!pl || pl->kind != NodeKind::TemplateParamList) return {};

        // Walk alive offsets — template-param-list (this rule's
        // priority neighbour) consumes 4+ slots into a single
        // TemplateParamList, leaving raw-position tombstones between
        // the new TemplateParamList and the trailing declaration.
        // Without alive-offset traversal we'd bail until compact()
        // pulled them out, forcing the work into pass 2.
        std::size_t dec_idx = index_alive_offset(p, i, 1);
        if (dec_idx == static_cast<std::size_t>(-1)) return {};
        std::size_t req_kw_idx = SIZE_MAX;
        std::size_t req_expr_idx = SIZE_MAX;
        if (is_kw(peek(p, dec_idx), KeywordId::Requires)) {
            std::size_t e_idx = index_alive_offset(p, dec_idx, 1);
            if (e_idx == static_cast<std::size_t>(-1)) return {};
            const Node* e = peek(p, e_idx);
            if (!e || !is_expr_kind(e->kind)) return {};
            req_kw_idx = dec_idx;
            req_expr_idx = e_idx;
            dec_idx = index_alive_offset(p, e_idx, 1);
            if (dec_idx == static_cast<std::size_t>(-1)) return {};
        }

        const Node* dec = peek(p, dec_idx);
        if (!dec) return {};
        // Variable templates land as VarDecl directly or as
        // DeclModifierList(VarDecl) when the source prepends modifiers
        // like `constexpr` / `static`. Both shapes are accepted as the
        // wrapped declaration; downstream passes locate the VarDecl
        // through the same `template_wrapped_decl` API used for the
        // other declaration kinds.
        if (dec->kind != NodeKind::ClassDecl
            && dec->kind != NodeKind::FuncDecl
            && dec->kind != NodeKind::FuncDef
            && dec->kind != NodeKind::CtorDecl
            && dec->kind != NodeKind::CtorDef
            && dec->kind != NodeKind::TypedefDecl
            && dec->kind != NodeKind::UsingAliasDecl
            && dec->kind != NodeKind::ConceptDecl
            && dec->kind != NodeKind::VarDecl
            && dec->kind != NodeKind::DeclModifierList) {
            return {};
        }
        auto rep = fresh(NodeKind::TemplateDecl, *pl, *dec);
        rep->children.push_back(std::move(p.children[i]));
        if (req_expr_idx != SIZE_MAX) {
            const Node& kw_n = *peek(p, req_kw_idx);
            const Node& expr_n = *peek(p, req_expr_idx);
            auto rc = fresh(NodeKind::RequiresClause, kw_n, expr_n);
            rc->children.push_back(std::move(p.children[req_expr_idx]));
            rep->children.push_back(std::move(rc));
        }
        rep->children.push_back(std::move(p.children[dec_idx]));
        // consumed count includes any tombstones between i and dec_idx
        return {dec_idx - i + 1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_template_param_list_rule() {
    return std::make_unique<TemplateParamListRule>();
}
RulePtr make_template_decl_rule() { return std::make_unique<TemplateDeclRule>(); }
