#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Three `using`-headed shapes:
//   `using <Name> ;`                — using-DECLARATION   -> UsingDecl
//   `using namespace <Name> ;`      — using-DIRECTIVE     -> UsingDirective
//   `using enum <Name> ;`           — using-enum-decl     -> UsingDecl
// A using-declaration may list several names, `using A::f, B::g;`.
//
// The DISCRIMINATOR is the token right after `using`, never "is the
// name qualified" (#1064): `using ::ns::T;` is a using-declaration
// even though its name is a QualifiedName, and it must not fold to
// the node kind that nominates a whole namespace. The optional kind
// keyword (namespace / enum) still lands in `keyword_id` — a
// using-enum-declaration is a DECLARATION, so it keeps the
// `UsingDecl` kind and is told from the ordinary form by
// `keyword_id == Enum`. The qualified name lives as the single
// child. The `using <Name> = Type;` (using-alias) shape is handled
// by `using_alias.cpp` at higher priority — this rule explicitly
// refuses when a `=` follows the name.
// [class.qual]/2.2 — `using A::A;`, `using A<T>::A;`: the name is the
// identifier in the last component of the nested-name-specifier.
bool names_constructors(const Node& name) {
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2) return false;
    const Node* leaf = name.children.back().get();
    const Node* qual = name.children[name.children.size() - 2].get();
    if (qual && qual->kind == NodeKind::TemplateId && !qual->children.empty())
        qual = qual->children[0].get();
    if (qual && qual->kind == NodeKind::QualifiedName && !qual->children.empty())
        qual = qual->children.back().get();
    return leaf && qual && leaf->kind == NodeKind::NameRef
        && qual->kind == NodeKind::NameRef && leaf->text == qual->text;
}

void mark_constructors(Node& decl) {
    if (decl.kind == NodeKind::UsingDecl && decl.keyword_id == KeywordId::Invalid)
        decl.int_value = names_constructors(*decl.children[0]) ? 1 : 0;
}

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
        const bool of_type = kind == KeywordId::Invalid && is_kw(peek(p, cur), KeywordId::Typename);
        if (of_type) ++cur;
        // Only `using namespace` nominates a namespace; everything
        // else — including `using enum E;` and every qualified
        // `using ns::f;` — is a using-DECLARATION.
        const NodeKind node_kind = kind == KeywordId::Namespace
                                       ? NodeKind::UsingDirective
                                       : NodeKind::UsingDecl;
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
            auto rep = fresh(node_kind, *k, *name);
            rep->keyword_id = kind;
            rep->children.push_back(std::move(p.children[cur]->children[0]));
            mark_constructors(*rep);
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
        // `using B::f, B::g;` declares what `using B::f; using B::g;` does ([namespace.udecl]).
        const bool more = is_punct(term, PunctuatorId::Comma) && kind == KeywordId::Invalid;
        if (!more && !is_punct(term, PunctuatorId::Semicolon)) return {};
        NodePtr next = more ? deep_copy(*k) : nullptr;
        // `using typename B<T>::type;` names a type whatever `T` is: it is `using type = typename
        // B<T>::type;`.
        if (of_type) {
            const Node* const one = packed ? name->children[0].get() : name;
            if (one->kind != NodeKind::QualifiedName || one->children.back()->kind != NodeKind::NameRef) return {};
            auto alias = fresh(NodeKind::UsingAliasDecl, *k, *term);
            alias->children.push_back(deep_copy(*one->children.back()));
            if (!packed) {
                alias->children.push_back(std::move(p.children[cur]));
                return {cur + 2 - i, std::move(alias), std::move(next)};
            }
            NodePtr of_each = std::move(p.children[cur]);   // `using typename B::type...;`
            alias->children.push_back(std::move(of_each->children[0]));
            of_each->children.clear();
            of_each->children.push_back(std::move(alias));
            return {cur + 2 - i, std::move(of_each), std::move(next)};
        }

        auto rep = fresh(node_kind, *k, *term);
        rep->keyword_id = kind;
        if (packed) {
            NodePtr pe = std::move(p.children[cur]);
            rep->children.push_back(std::move(pe->children[0]));
            mark_constructors(*rep);
            pe->children.clear();
            pe->children.push_back(std::move(rep));
            return {cur + 2 - i, std::move(pe), std::move(next)};
        }
        rep->children.push_back(std::move(p.children[cur]));
        mark_constructors(*rep);
        return {cur + 2 - i, std::move(rep), std::move(next)};
    }
};

}  // namespace

RulePtr make_using_directive_rule() {
    return std::make_unique<UsingDirectiveRule>();
}
