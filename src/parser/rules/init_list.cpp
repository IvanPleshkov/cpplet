#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `{ e1, e2, … }` in an expression position → InitList. The brace
// rule has already wrapped the braces as a `Block` (outside a class/
// struct head). When that Block sits in an expression slot — directly
// after `=` in a var-decl, after `return`, or as a comma-separated
// arg element — we re-classify it.
//
// Detection: look at the preceding sibling.  If it's a `=` punctuator,
// a `return` keyword, a `,` punctuator (arg-list context), or `(` /
// `[` open of a paren/bracket group, this is an init-list slot.
class InitListRule : public Rule {
public:
    std::string_view name() const override { return "init-list"; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* b = peek(p, i);
        if (!b || b->kind != NodeKind::Block) return {};
        // Init-list fires in sequence-shaped parents OR inside a
        // ClassBody (member declarations may carry brace-init).
        if (!is_sequence_kind(p.kind) && p.kind != NodeKind::ClassBody) {
            return {};
        }

        bool ok = false;
        if (i == 0) {
            // Position 0 inside a ParenGroup/BracketGroup/ArgList — an
            // init-list shape like `f({1,2})` first arg.
            ok = (p.kind == NodeKind::ParenGroup
                  || p.kind == NodeKind::BracketGroup
                  || p.kind == NodeKind::ArgList);
        } else {
            const Node* prev = peek(p, i - 1);
            if (is_punct(prev, PunctuatorId::Assign)) ok = true;
            else if (is_punct(prev, PunctuatorId::Comma)) ok = true;
            else if (is_kw(prev, KeywordId::Return)) ok = true;
            // Brace-init for a var-decl: `Type Name {init}` shape.
            // Fire when the preceding NameRef sits at the tail of a
            // `Type Name` declarator (its left neighbour is a type-
            // shape node). Restricted to declaration / block contexts
            // so an inline `name { … }` in expression position doesn't
            // accidentally re-classify.
            else if (prev && prev->kind == NodeKind::NameRef && i >= 2
                     && (is_decl_scope_kind(p.kind)
                          || p.kind == NodeKind::Block
                          || p.kind == NodeKind::ClassBody)) {
                const Node* prev2 = peek(p, i - 2);
                if (prev2 && is_type_kind(prev2->kind)) ok = true;
            }
        }
        if (!ok) return {};

        auto rep = fresh(NodeKind::InitList, *b, *b);
        // Pull out comma-separated Expr children from the Block.
        for (auto& c : p.children[i]->children) {
            if (is_punct(c.get(), PunctuatorId::Comma)) continue;
            if (!is_expr_kind(c->kind)) {
                // Unexpected non-expression element — abort to leave
                // the Block intact for later rules.
                return {};
            }
            rep->children.push_back(std::move(c));
        }
        return {1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_init_list_rule() { return std::make_unique<InitListRule>(); }
