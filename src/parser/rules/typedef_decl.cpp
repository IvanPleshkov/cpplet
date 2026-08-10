#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[typedef, VarDecl(Type, Name)]` → TypedefDecl(Type, Name).
// The VarDecl rule already folds `Type Name ;` into a `VarDecl` even
// after the `typedef` keyword (the `typedef` sits as a sibling). We
// piggy-back on that and just rewrite the resulting pair.
class TypedefDeclRule : public Rule {
public:
    std::string_view name() const override { return "typedef-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Typedef; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            // In-function typedef — `typedef int* IntPtr;` inside a
            // Block. Without this the typedef stays as a raw `TokenKw`
            // sibling of a `VarDecl`, so traits / aliases that consult
            // `resolved_decl->ast_node->kind == TypedefDecl` (e.g.
            // `__is_pointer` peeling through aliases) miss it.
            || k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!is_kw(k, KeywordId::Typedef)) return {};
        // `typedef typename Trait<T>::type Name;` — the disambiguating
        // `typename` sits between the keyword and the VarDecl that the
        // var-decl rule folded, so the plain `[typedef, VarDecl]`
        // window misses it and the whole declaration stays as loose
        // `TokenKw typedef / TokenKw typename / VarDecl` siblings —
        // invisible to lookup, so the alias never names a type. The
        // keyword carries no semantic weight here (the slot after it
        // is already type-shaped), so just skip over it. CB-97.
        long v_off = is_kw(peek(p, i, 1), KeywordId::Typename) ? 2 : 1;
        // `typedef struct { int x; } T;` — [dcl.typedef] the decl-
        // specifier-seq may itself contain a class-specifier. class-decl
        // folds that class on its own and hands the declarator its type
        // name (#566), so the window here is
        // `[typedef, ClassDecl, VarDecl]`, not the plain
        // `[typedef, VarDecl]` the rule was written for.
        std::size_t spec_idx = SIZE_MAX;
        if (const Node* spec = peek(p, i, v_off);
            spec && (spec->kind == NodeKind::ClassDecl
                     // `typedef enum { … } T;` — the enum counterpart,
                     // folded by enum-decl the same way (#584).
                     || spec->kind == NodeKind::EnumDecl)) {
            spec_idx = index_alive_offset(p, i, v_off);
            ++v_off;
        }
        const Node* v = peek(p, i, v_off);
        if (!v || v->kind != NodeKind::VarDecl) return {};
        if (v->children.size() < 2) return {};

        auto rep = fresh(NodeKind::TypedefDecl, *k, *v);
        const std::size_t v_idx = index_alive_offset(p, i, v_off);
        rep->children.push_back(std::move(p.children[v_idx]->children[0]));
        rep->children.push_back(std::move(p.children[v_idx]->children[1]));
        if (spec_idx != SIZE_MAX) {
            // Both nodes survive, in source order: the class definition
            // takes the replacement slot and the alias that names it
            // rides back as `trailing`.
            return {v_idx + 1 - i, std::move(p.children[spec_idx]),
                    std::move(rep), {}};
        }
        return {v_idx + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_typedef_decl_rule() { return std::make_unique<TypedefDeclRule>(); }
