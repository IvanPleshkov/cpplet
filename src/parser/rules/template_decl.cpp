#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>
#include <vector>

using namespace rules;

// ============================================================================
// template-param-list — `[template, <, params, >]` → TemplateParamList.
// Note: Match.trailing — populated for the `>>` case where the closing
// `>>` digraph splits into two `>`s; the outer `>` becomes the
// TemplateParamList terminator and the trailing `>` is left in the
// parent's children for an outer template-id to consume.
// ============================================================================
namespace template_param_list_logic {

struct Match {
    NodePtr node;
    std::size_t consumed;
    NodePtr trailing;  // optional `>` token from `>>` split
};

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* tkw = peek(p, i);
    const Node* lt = peek(p, i, 1);
    if (!is_kw(tkw, KeywordId::Template)) return std::nullopt;
    if (!is_punct(lt, PunctuatorId::Less)) return std::nullopt;

    // Find matching `>`.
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
    if (j >= p.children.size() || depth != 0) return std::nullopt;
    const std::size_t gt_idx = j;

    // Two-phase parse: validate every param then commit moves only on
    // full success.
    enum class Kind { TypeParam, TemplateTemplateParam, NonTypeParam };
    struct Slot {
        Kind kind;
        KeywordId kw_id = KeywordId::Invalid;
        bool is_pack = false;
        std::size_t type_or_inner_idx = SIZE_MAX;
        std::size_t name_idx = SIZE_MAX;
        std::size_t default_idx = SIZE_MAX;
        bool binary_assign_slot = false;
    };
    std::vector<Slot> slots;
    std::size_t k = i + 2;
    bool expect_param = (k < gt_idx);
    while (k < gt_idx) {
        const Node* x = peek(p, k);
        if (is_punct(x, PunctuatorId::Comma)) {
            if (expect_param) return std::nullopt;
            expect_param = true;
            ++k;
            continue;
        }
        if (!expect_param) return std::nullopt;

        // typename T / class T [= default-type]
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
            // CB-74: pre-folded BinaryOp(=, NameRef, Type) form.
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
                if (!def || !is_type_kind(def->kind)) return std::nullopt;
                s.default_idx = k + consume + 1;
                consume += 2;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        // template <inner> class/typename [Name] [= default]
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
                && !is_kw(kw_cls, KeywordId::Typename)) return std::nullopt;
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
                         && def->kind != NodeKind::TemplateId)) return std::nullopt;
                s.default_idx = k + consume + 1;
                consume += 2;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        // Type Name [= default-expr]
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
            // CB-74 shape, non-type side: when the head has a further param
            // after this one, `N = <expr>` is folded into a BinaryOp by an
            // earlier-priority assignment rule before this rule ever runs.
            if (name && name->kind == NodeKind::BinaryOp
                && name->punct_id == PunctuatorId::Assign
                && name->children.size() == 2
                && name->children[0]
                && name->children[0]->kind == NodeKind::NameRef
                && name->children[1]
                && is_expr_kind(name->children[1]->kind)) {
                s.name_idx = k + type_consume;
                s.binary_assign_slot = true;
                slots.push_back(s);
                k += type_consume + 1;
                expect_param = false;
                continue;
            }
            if (!name || name->kind != NodeKind::NameRef) return std::nullopt;
            s.name_idx = k + type_consume;
            std::size_t consume = type_consume + 1;
            if (k + consume < gt_idx
                && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                const Node* def = peek(p, k + consume + 1);
                if (!def || !is_expr_kind(def->kind)) return std::nullopt;
                s.default_idx = k + consume + 1;
                consume += 2;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        return std::nullopt;
    }
    if (expect_param) return std::nullopt;

    // Commit moves.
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
                if (s.binary_assign_slot) {
                    NodePtr bop = std::move(p.children[s.name_idx]);
                    if (bop && bop->children.size() == 2) {
                        ntp->children.push_back(std::move(bop->children[0]));
                        ntp->children.push_back(std::move(bop->children[1]));
                    }
                    param_list->children.push_back(std::move(ntp));
                    break;
                }
                ntp->children.push_back(std::move(p.children[s.name_idx]));
                if (s.default_idx != SIZE_MAX) {
                    ntp->children.push_back(std::move(p.children[s.default_idx]));
                }
                param_list->children.push_back(std::move(ntp));
                break;
            }
        }
    }

    Match m;
    m.consumed = gt_idx + 1 - i;
    m.node = std::move(param_list);
    if (split_close) {
        const Node& src = *peek(p, gt_idx);
        auto gt_tok = std::make_unique<Node>();
        gt_tok->kind = NodeKind::TokenPunct;
        gt_tok->punct_id = PunctuatorId::Greater;
        gt_tok->start_loc = src.start_loc;
        gt_tok->end_loc = src.end_loc;
        m.trailing = std::move(gt_tok);
    }
    return m;
}

}  // namespace template_param_list_logic

// ============================================================================
// template-decl — `[TemplateParamList, [requires, Expr]?, decl]` → TemplateDecl.
// ============================================================================
namespace template_decl_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* pl = peek(p, i);
    if (!pl || pl->kind != NodeKind::TemplateParamList) return std::nullopt;

    std::size_t dec_idx = index_alive_offset(p, i, 1);
    if (dec_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    std::size_t req_kw_idx = SIZE_MAX;
    std::size_t req_expr_idx = SIZE_MAX;
    if (is_kw(peek(p, dec_idx), KeywordId::Requires)) {
        std::size_t e_idx = index_alive_offset(p, dec_idx, 1);
        if (e_idx == static_cast<std::size_t>(-1)) return std::nullopt;
        const Node* e = peek(p, e_idx);
        if (!e || !is_expr_kind(e->kind)) return std::nullopt;
        req_kw_idx = dec_idx;
        req_expr_idx = e_idx;
        dec_idx = index_alive_offset(p, e_idx, 1);
        if (dec_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }

    const Node* dec = peek(p, dec_idx);
    if (!dec) return std::nullopt;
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
        return std::nullopt;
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
    return Match{std::move(rep), dec_idx - i + 1};
}

}  // namespace template_decl_logic

// ============================================================================
// Rule-engine wrappers
// ============================================================================
namespace {

class TemplateParamListRule : public Rule {
public:
    std::string_view name() const override { return "template-param-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Template; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Less; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = template_param_list_logic::try_match(p, i)) {
            RuleResult r;
            r.consumed = m->consumed;
            r.replacement = std::move(m->node);
            r.trailing = std::move(m->trailing);
            return r;
        }
        return {};
    }
};

class TemplateDeclRule : public Rule {
public:
    std::string_view name() const override { return "template-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TemplateParamList; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = template_decl_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_template_param_list_rule() {
    return std::make_unique<TemplateParamListRule>();
}
RulePtr make_template_decl_rule() { return std::make_unique<TemplateDeclRule>(); }
