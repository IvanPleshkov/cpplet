#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <vector>

using namespace rules;

namespace {

// `: name(args), name(args), …` after a ctor head (NameRef ParenGroup)
// inside ClassBody, or at file/namespace scope for out-of-line ctor
// definitions (where the head's name is a QualifiedName). Each
// `name(args)` becomes a MemInit with the NameRef and an ArgList
// extracted from the parens.
//
// Priority: must precede `func-call` — an init-list entry shares
// shape with a function call and func-call would otherwise swallow
// it, losing the `name + args` split.
class MemInitListRule : public Rule {
public:
    std::string_view name() const override { return "mem-init-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::ClassBody && !is_decl_scope_kind(p.kind)) return {};
        if (i < 2) return {};
        // The look-back skips an optional `try` keyword for function-
        // try-block ctors (`Foo() try : x_(v) { } catch …`). The
        // `try` itself stays in place — try-stmt later absorbs the
        // resulting MemInitList as the first child of the TryStmt.
        std::size_t back = 1;
        if (is_kw(peek(p, i - back), KeywordId::Try) && i >= 3) {
            ++back;
        }
        const Node* head_name = peek(p, i - back - 1);
        const Node* head_pg   = peek(p, i - back);
        if (!head_name || (head_name->kind != NodeKind::NameRef
                            && head_name->kind != NodeKind::QualifiedName)) return {};
        if (!head_pg || head_pg->kind != NodeKind::ParenGroup) return {};

        const Node* colon = peek(p, i);
        if (!is_punct(colon, PunctuatorId::Colon)) return {};

        struct InitSlot { std::size_t name, args; };
        std::vector<InitSlot> slots;
        std::size_t j = i + 1;
        // The args' wrapper can be either a `ParenGroup` (empty parens,
        // or multi-arg parens still holding an ArgList) or a
        // `ParenExpr` — `paren-expr` eagerly lifts a single-Expr
        // ParenGroup to ParenExpr, so by the time we run on `name(x)`
        // the args are typically a ParenExpr.
        auto is_args_wrapper = [](const Node* n) {
            return n && (n->kind == NodeKind::ParenGroup
                         || n->kind == NodeKind::ParenExpr);
        };
        while (j + 1 < p.children.size()) {
            const Node* name = peek(p, j);
            const Node* args = peek(p, j + 1);
            if (!name || name->kind != NodeKind::NameRef) break;
            if (!is_args_wrapper(args)) break;
            slots.push_back({j, j + 1});
            j += 2;
            if (j >= p.children.size()) break;
            if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
            ++j;
        }
        if (slots.empty()) return {};

        // Dry-run validation FIRST: a malformed args-wrap in slot N
        // would have us bail with {} after slots [0..N-1] had their
        // names moved out, leaving null unique_ptrs behind. Reject
        // any unrecognised wrap shape up front, before committing.
        for (const InitSlot& s : slots) {
            const Node& wrap = *p.children[s.args];
            if (wrap.kind == NodeKind::ParenExpr) continue;
            if (wrap.children.empty()) continue;
            if (wrap.children.size() == 1
                && wrap.children[0]->kind == NodeKind::ArgList) continue;
            if (wrap.children.size() == 1
                && is_expr_kind(wrap.children[0]->kind)) continue;
            return {};
        }

        auto rep = fresh(NodeKind::MemInitList, *colon, *p.children[j - 1]);
        for (const InitSlot& s : slots) {
            auto mi = fresh(NodeKind::MemInit,
                            *p.children[s.name], *p.children[s.args]);
            mi->children.push_back(std::move(p.children[s.name]));
            Node& wrap = *p.children[s.args];
            auto args_list = fresh(NodeKind::ArgList, wrap, wrap);
            if (wrap.kind == NodeKind::ParenExpr) {
                args_list->children.push_back(std::move(wrap.children[0]));
            } else if (wrap.children.size() == 1
                       && wrap.children[0]->kind == NodeKind::ArgList) {
                for (auto& a : wrap.children[0]->children) {
                    args_list->children.push_back(std::move(a));
                }
            } else if (wrap.children.size() == 1
                       && is_expr_kind(wrap.children[0]->kind)) {
                args_list->children.push_back(std::move(wrap.children[0]));
            }
            mi->children.push_back(std::move(args_list));
            rep->children.push_back(std::move(mi));
        }
        return {j - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_mem_init_list_rule() { return std::make_unique<MemInitListRule>(); }
