#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Three using-directive shapes:
//   `using <Name> ;`                — using-declaration
//   `using namespace <Name> ;`      — using-directive
//   `using enum <Name> ;`           — using-enum-declaration (C++20)
//
// All produce a `UsingDirective` node. The optional kind keyword
// (namespace / enum) lands in `keyword_id`; the qualified name lives
// as the single child. The `using <Name> = Type;` (using-alias)
// shape is handled by `using_alias.cpp` at higher priority — this
// rule explicitly refuses when a `=` follows the name.
class UsingDirectiveRule : public Rule {
public:
    std::string_view name() const override { return "using-directive"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Using; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::Block
            || k == NodeKind::ClassBody;
    }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Using)) return {};

        std::size_t cur = i + 1;
        KeywordId kind = KeywordId::Invalid;
        if (is_kw(peek(p, cur), KeywordId::Namespace)
            || is_kw(peek(p, cur), KeywordId::Enum)) {
            kind = peek(p, cur)->keyword_id;
            ++cur;
        }
        const Node* name = peek(p, cur);
        // Inside a Block, expr-stmt may have already absorbed the
        // trailing `Name;` into an `ExprStmt(NameRef)` before this
        // rule fires — handle that form by reaching through the
        // ExprStmt wrapper. The ExprStmt subsumes the `;` so we
        // consume one fewer child.
        if (name && name->kind == NodeKind::ExprStmt
            && name->children.size() == 1
            && (name->children[0]->kind == NodeKind::NameRef
                 || name->children[0]->kind == NodeKind::QualifiedName)) {
            auto rep = fresh(NodeKind::UsingDirective, *k, *name);
            rep->keyword_id = kind;
            rep->children.push_back(std::move(p.children[cur]->children[0]));
            return {cur + 1 - i, std::move(rep)};
        }
        // `using Ts::operator()...;` — a pack using-declaration. By
        // the time this rule can fire, `pack-expansion` has already
        // wrapped the qualified name (its right-context guard accepts
        // the trailing `;`), so the name slot arrives as
        // `PackExpansion(QualifiedName)`. Build the UsingDirective
        // around the PATTERN and put the PackExpansion back on the
        // outside: expanding a ClassBody slot into one UsingDirective
        // per pack element is what `substitute()` already knows how
        // to do at instantiation time.
        const bool packed =
            name && name->kind == NodeKind::PackExpansion
            && name->children.size() == 1 && name->children[0]
            && (name->children[0]->kind == NodeKind::NameRef
                 || name->children[0]->kind == NodeKind::QualifiedName);
        if (!packed && (!name || (name->kind != NodeKind::NameRef
                       && name->kind != NodeKind::QualifiedName))) return {};
        const Node* term = peek(p, cur + 1);
        // Refuse if `=` follows — that's the using-alias form.
        if (is_punct(term, PunctuatorId::Assign)) return {};
        if (!is_punct(term, PunctuatorId::Semicolon)) return {};

        auto rep = fresh(NodeKind::UsingDirective, *k, *term);
        rep->keyword_id = kind;
        if (packed) {
            NodePtr pe = std::move(p.children[cur]);
            rep->children.push_back(std::move(pe->children[0]));
            pe->children.clear();
            pe->children.push_back(std::move(rep));
            return {cur + 2 - i, std::move(pe)};
        }
        rep->children.push_back(std::move(p.children[cur]));
        return {cur + 2 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_using_directive_rule() {
    return std::make_unique<UsingDirectiveRule>();
}
