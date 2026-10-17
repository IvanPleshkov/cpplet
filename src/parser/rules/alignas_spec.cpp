#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

bool is_decl_kind_for_alignas(NodeKind k) {
    switch (k) {
        case NodeKind::FuncDecl:
        case NodeKind::FuncDef:
        case NodeKind::VarDecl:
        case NodeKind::FieldDecl:
        case NodeKind::ClassDecl:
        case NodeKind::DeclModifierList:
            return true;
        default:
            return false;
    }
}

// `[alignas, (expr-or-type), …]` is a prefix decl-specifier in
// C++. Two shapes are handled:
//
//   1. `[alignas, paren, Decl]` at decl-scope / ClassBody — the
//      spec precedes a complete declaration; consume all three,
//      re-emit just the Decl.
//   2. `[class|struct, alignas, paren]` — the spec sits in the
//      class head, between the tag keyword and the class name.
//      Consume three children, re-emit just the tag keyword so
//      class-decl can match `[kw, NameRef, …]`.
//
// Semantics doesn't track alignment yet — this rule's only job is
// to keep the spec from blocking downstream rules.
class AlignasSpecRule : public Rule {
public:
    std::string_view name() const override { return "alignas-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        // Form 1: leading `class`/`struct` (class-head form).
        // Form 2: leading `alignas` (prefix decl-specifier form).
        return kid == KeywordId::Class
            || kid == KeywordId::Struct
            || kid == KeywordId::Alignas;
    }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody
            // Block: `alignas(T) char buf[N];` is a block-declaration
            // too — without this the specifier stays a loose statement
            // sibling and lowers to a Placeholder (#631).
            || k == NodeKind::Block;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* k = peek(p, i);
        if (!k || k->kind != NodeKind::TokenKw) return {};

        // Class-head form: `[class|struct, alignas, paren]`.
        if (k->keyword_id == KeywordId::Class
            || k->keyword_id == KeywordId::Struct) {
            const Node* maybe_aln = peek(p, i, 1);
            const Node* maybe_arg = peek(p, i, 2);
            if (is_kw(maybe_aln, KeywordId::Alignas)
                && maybe_arg
                && (maybe_arg->kind == NodeKind::ParenGroup
                    || maybe_arg->kind == NodeKind::ParenExpr)) {
                // #1911 — the class-decl rule copies this onto the
                // ClassDecl it builds from the tag keyword.
                p.children[i]->has_alignment_spec = true;
                return {index_alive_offset(p, i, 2) + 1 - i, std::move(p.children[i])};
            }
            return {};
        }

        // Prefix form: `[alignas, paren, Decl]`.
        if (k->keyword_id != KeywordId::Alignas) return {};
        const Node* arg = peek(p, i, 1);
        const Node* dec = peek(p, i, 2);
        if (!arg || (arg->kind != NodeKind::ParenGroup
                      && arg->kind != NodeKind::ParenExpr)) return {};
        if (!dec || !is_decl_kind_for_alignas(dec->kind)) return {};
        p.children[index_alive_offset(p, i, 2)]->has_alignment_spec = true;
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(p.children[index_alive_offset(p, i, 2)])};
    }
};

}  // namespace

RulePtr make_alignas_spec_rule() {
    return std::make_unique<AlignasSpecRule>();
}
