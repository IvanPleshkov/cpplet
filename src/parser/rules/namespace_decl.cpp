#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <optional>

using namespace rules;

// `[namespace, NameRef-or-QualifiedName, Block]` → NamespaceDecl.
//
// Note on `produces_raw_container`: the wrapper Rule below sets this
// flag so the dispatcher recursively step()s on the new NamespaceDecl
// (its NamespaceBody contains children that need re-classification
// under the new parent_kind). The extracted try_match builds the
// NamespaceDecl but does NOT recurse — that's a dispatcher concern.
// A future hand-written skeleton parser would call its own recursive
// parser on the NamespaceBody after try_match returns.
namespace namespace_decl_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    std::size_t cur = i;
    // [namespace.alias] — a namespace-alias-definition is legal at
    // namespace scope AND at block scope, but a namespace
    // DEFINITION (named, anonymous, or inline) inside a function body
    // is ill-formed. The rule's `accepts_parent_kind` admits Block
    // (#840) so `namespace fs = std::filesystem;` folds inside a
    // function; this flag keeps the definition branches from
    // misfiring there.
    const bool alias_only = (p.kind == NodeKind::Block);
    bool inlined = false;
    if (is_kw(peek(p, cur), KeywordId::Inline)) {
        if (alias_only) return std::nullopt;
        inlined = true;
        ++cur;
    }
    const Node* k = peek(p, cur);
    if (!is_kw(k, KeywordId::Namespace)) return std::nullopt;
    // `namespace [[deprecated]] n { … }`: no attribute of a namespace has a meaning here.
    while (peek(p, cur + 1) && peek(p, cur + 1)->kind == NodeKind::AttributeList) ++cur;
    const Node* nm = peek(p, cur + 1);
    const Node* b = peek(p, cur + 2);
    if (!nm) return std::nullopt;
    // Anonymous namespace `namespace { … }`.
    if (!alias_only && nm->kind == NodeKind::Block) {
        auto inner_body = fresh(NodeKind::NamespaceBody, *nm, *nm);
        for (auto& c : p.children[cur + 1]->children) {
            inner_body->children.push_back(std::move(c));
        }
        auto rep = fresh(NodeKind::NamespaceDecl, *k, *nm);
        if (inlined) rep->keyword_id = KeywordId::Inline;
        rep->children.push_back(std::move(inner_body));
        return Match{std::move(rep), cur + 2 - i};
    }
    // Namespace alias `namespace name = path ;`.
    if (nm->kind == NodeKind::BinaryOp
        && nm->punct_id == PunctuatorId::Assign
        && nm->children.size() == 2
        && nm->children[0]->kind == NodeKind::NameRef
        && (nm->children[1]->kind == NodeKind::NameRef
             || nm->children[1]->kind == NodeKind::QualifiedName)) {
        const Node* term = peek(p, cur + 2);
        if (!is_punct(term, PunctuatorId::Semicolon)) return std::nullopt;
        auto rep = fresh(NodeKind::UsingDirective, *k, *term);
        rep->keyword_id = KeywordId::Namespace;
        rep->text = nm->children[0]->text;
        rep->children.push_back(std::move(p.children[cur + 1]->children[1]));
        return Match{std::move(rep), cur + 3 - i};
    }
    // Block-scope alias, post-`expr-stmt` shape (#840):
    // `[namespace, ExprStmt(BinaryOp = (NameRef) (path))]`.
    // `expr-stmt` is registered at a HIGHER priority than this rule
    // (spike_rules.cpp), so inside a function body it folds
    // `ab = a::b ;` — semicolon included — before we ever get to
    // look at the run. Reach through the wrapper, exactly as
    // `using-directive` does for `using X;` in a Block. The ExprStmt
    // subsumes the `;`, so this form consumes one child fewer than
    // the namespace-scope form above.
    if (nm->kind == NodeKind::ExprStmt
        && nm->children.size() == 1
        && nm->children[0]
        && nm->children[0]->kind == NodeKind::BinaryOp
        && nm->children[0]->punct_id == PunctuatorId::Assign
        && nm->children[0]->children.size() == 2
        && nm->children[0]->children[0]
        && nm->children[0]->children[1]
        && nm->children[0]->children[0]->kind == NodeKind::NameRef
        && (nm->children[0]->children[1]->kind == NodeKind::NameRef
             || nm->children[0]->children[1]->kind == NodeKind::QualifiedName)) {
        auto rep = fresh(NodeKind::UsingDirective, *k, *nm);
        rep->keyword_id = KeywordId::Namespace;
        rep->text = nm->children[0]->children[0]->text;
        rep->children.push_back(
            std::move(p.children[cur + 1]->children[0]->children[1]));
        return Match{std::move(rep), cur + 2 - i};
    }
    if (nm->kind != NodeKind::NameRef
        && nm->kind != NodeKind::QualifiedName) return std::nullopt;
    // Raw `[NameRef, =, target, ;]` (when binary-op hasn't fired).
    if (b && is_punct(b, PunctuatorId::Assign)
        && nm->kind == NodeKind::NameRef) {
        const Node* target = peek(p, cur + 3);
        if (!target
            || (target->kind != NodeKind::NameRef
                 && target->kind != NodeKind::QualifiedName)) return std::nullopt;
        const Node* term = peek(p, cur + 4);
        if (!is_punct(term, PunctuatorId::Semicolon)) return std::nullopt;
        auto rep = fresh(NodeKind::UsingDirective, *k, *term);
        rep->keyword_id = KeywordId::Namespace;
        rep->text = nm->text;
        rep->children.push_back(std::move(p.children[cur + 3]));
        return Match{std::move(rep), cur + 5 - i};
    }
    // Everything below DEFINES a namespace — never legal in a Block.
    if (alias_only) return std::nullopt;
    // `namespace a::inline b::c {` ([namespace.def.general]/1): the names between two
    // `inline` stand in one node.
    struct Part { NodePtr* name; bool is_inline; };
    std::vector<Part> parts;
    std::size_t body = cur + 1;
    for (bool is_inline = inlined;; is_inline = true) {
        NodePtr& names = p.children[body++];
        if (names->kind == NodeKind::NameRef) parts.push_back({&names, is_inline});
        else for (auto& n : names->children) parts.push_back({&n, is_inline && &n == &names->children[0]});
        if (!is_punct(peek(p, body), PunctuatorId::ScopeResolution) || !is_kw(peek(p, body + 1), KeywordId::Inline)) break;
        body += 2;
        const Node* const next = peek(p, body);
        if (!next || (next->kind != NodeKind::NameRef && next->kind != NodeKind::QualifiedName)) return std::nullopt;
    }
    b = peek(p, body);
    if (!b || b->kind != NodeKind::Block) return std::nullopt;

    auto inner_body = fresh(NodeKind::NamespaceBody, *b, *b);
    for (auto& c : p.children[body]->children) {
        inner_body->children.push_back(std::move(c));
    }

    if (parts.size() == 1) {
        auto rep = fresh(NodeKind::NamespaceDecl, *k, *b);
        if (inlined) rep->keyword_id = KeywordId::Inline;
        rep->children.push_back(std::move(p.children[cur + 1]));
        rep->children.push_back(std::move(inner_body));
        return Match{std::move(rep), body + 1 - i};
    }

    // Wrap from innermost out.
    NodePtr nest;
    for (std::size_t idx = parts.size(); idx > 0; --idx) {
        NodePtr& part = *parts[idx - 1].name;
        NodePtr around = std::move(inner_body);
        if (!around) {
            around = fresh(NodeKind::NamespaceBody, *part, *part);
            around->children.push_back(std::move(nest));
        }
        auto decl = fresh(NodeKind::NamespaceDecl, *part, *b);
        if (parts[idx - 1].is_inline) decl->keyword_id = KeywordId::Inline;
        decl->children.push_back(std::move(part));
        decl->children.push_back(std::move(around));
        nest = std::move(decl);
    }
    return Match{std::move(nest), body + 1 - i};
}

}  // namespace namespace_decl_logic

// `[extern, StringLit, Block]` (`extern "C" { ... }`) → the same
// (NamespaceDecl (NamespaceBody ...)) container shape the
// anonymous-namespace branch above produces, so every phase that walks
// namespace bodies folds and visits the declarations inside (#589). It
// is NOT a namespace and introduces no scope ([dcl.link]/4): the node
// is stamped `is_linkage_spec` (and `is_c_linkage_spec` for "C"), and
// scope_builder's `register_namespace_decl` binds it to the ENCLOSING
// scope and registers its members there directly (since b0ebb49d — a
// separate scope made a header included under `extern "C" { }` in one
// TU only a different entity from the same header elsewhere, #1838).
// `is_c_linkage_spec` is what gives the functions declared inside C
// language linkage (`Declaration::has_c_language_linkage`). Unbraced
// `extern "C" decl;` / `extern "C" ret f() {...}` are not this shape —
// they're plain siblings of whatever scope they sit in.
namespace linkage_spec_logic {

struct Match { NodePtr node; std::size_t consumed; };

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* k = peek(p, i);
    const Node* lang = peek(p, i + 1);
    const Node* b = peek(p, i + 2);
    if (!is_kw(k, KeywordId::Extern)) return std::nullopt;
    if (!lang || lang->kind != NodeKind::StringLit) return std::nullopt;
    if (!b || b->kind != NodeKind::Block) return std::nullopt;

    auto inner_body = fresh(NodeKind::NamespaceBody, *b, *b);
    for (auto& c : p.children[i + 2]->children) {
        inner_body->children.push_back(std::move(c));
    }
    auto rep = fresh(NodeKind::NamespaceDecl, *k, *b);
    rep->is_linkage_spec = true;
    rep->is_c_linkage_spec = lang->text == "C";
    rep->children.push_back(std::move(inner_body));
    return Match{std::move(rep), 3};
}

}  // namespace linkage_spec_logic

namespace {

class NamespaceDeclRule : public Rule {
public:
    std::string_view name() const override { return "namespace-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Namespace || kid == KeywordId::Inline;
    }
    // Block is admitted for the namespace-ALIAS form only (#840) —
    // try_match's `alias_only` gate refuses every definition branch
    // when the parent is a Block.
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 12; }   // `namespace a::inline b::inline c::inline d {`
    bool produces_raw_container() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = namespace_decl_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

class LinkageSpecRule : public Rule {
public:
    std::string_view name() const override { return "linkage-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Extern;
    }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody; }
    std::size_t lookforward() const override { return 3; }
    bool produces_raw_container() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = linkage_spec_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node)};
        }
        return {};
    }
};

}  // namespace

RulePtr make_namespace_decl_rule() { return std::make_unique<NamespaceDeclRule>(); }
RulePtr make_linkage_spec_rule() { return std::make_unique<LinkageSpecRule>(); }
