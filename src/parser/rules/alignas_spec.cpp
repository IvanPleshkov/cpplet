#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/layout_attributes.h"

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
//   2. `[class|struct|union, alignas, paren]` — the spec sits in the
//      class head, between the tag keyword and the class name.
//      Consume three children, re-emit just the tag keyword so
//      class-decl can match `[kw, NameRef, …]`.
//
// #785 — the layout honours `alignas` on a class and on a data member,
// so those two shapes KEEP the specifier (see each arm); elsewhere it
// is dropped once it no longer blocks downstream rules.
class AlignasSpecRule : public Rule {
public:
    std::string_view name() const override { return "alignas-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        // Form 1: leading `class`/`struct`/`union` (class-head form).
        // Form 2: leading `alignas` (prefix decl-specifier form).
        return kid == KeywordId::Class
            || kid == KeywordId::Struct
            || kid == KeywordId::Union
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

        // Class-head form: `[class|struct|union, alignas, paren]`.
        if (k->keyword_id == KeywordId::Class
            || k->keyword_id == KeywordId::Struct
            || k->keyword_id == KeywordId::Union) {
            std::size_t aln_idx = index_alive_offset(p, i, 1);
            bool layout_attribute = k->unmodelled_layout_attribute;
            while (aln_idx != static_cast<std::size_t>(-1)
                   && peek(p, aln_idx)->kind == NodeKind::AttributeList) {
                layout_attribute = layout_attribute
                    || attribute_list_has_unmodelled_layout(*peek(p, aln_idx));
                aln_idx = index_alive_offset(p, aln_idx, 1);
            }
            if (aln_idx == static_cast<std::size_t>(-1)) return {};
            const Node* maybe_aln = peek(p, aln_idx);
            const Node* maybe_arg = peek(p, aln_idx, 1);
            if (is_kw(maybe_aln, KeywordId::Alignas)
                && maybe_arg
                && (maybe_arg->kind == NodeKind::ParenGroup
                    || maybe_arg->kind == NodeKind::ParenExpr)) {
                // #1911 — the class-decl rule copies this onto the
                // ClassDecl it builds from the tag keyword.
                // #785 — and it carries the specifier itself along:
                // the `alignas` keyword, with its parenthesised
                // argument as its one child, rides on the tag keyword
                // and lands as a ClassDecl child before the body,
                // where the layout reads it (and an instantiation
                // substitutes `alignas(T)` with the rest of the tree).
                const std::size_t arg_idx = index_alive_offset(p, aln_idx, 1);
                NodePtr spec = std::move(p.children[aln_idx]);
                spec->children.push_back(std::move(p.children[arg_idx]));
                p.children[i]->has_alignment_spec = true;
                p.children[i]->unmodelled_layout_attribute = layout_attribute;
                p.children[i]->children.push_back(std::move(spec));
                return {arg_idx + 1 - i, std::move(p.children[i]), {}, {}};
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
        const std::size_t arg_idx = index_alive_offset(p, i, 1);
        const std::size_t dec_idx = index_alive_offset(p, i, 2);
        p.children[dec_idx]->has_alignment_spec = true;
        // #785 — a DATA MEMBER's specifier is part of the class layout,
        // so it is kept: the member becomes `(DeclModifierList (TokenKw
        // alignas) (paren) <decl>)`, the same shape the conditional
        // `explicit(expr)` argument has (decl-modifier rule) and a
        // `mutable` member already has. A consumer asking "which are
        // the non-static data members" must read the body through
        // `ast_helpers::nonstatic_data_member`, never test the bare
        // child for VarDecl. A multi-declarator member gets the
        // specifier on every declarator (`clone_leading_decl_modifiers`
        // replays it).
        const bool member_var =
            p.kind == NodeKind::ClassBody
            && (dec->kind == NodeKind::VarDecl
                || dec->kind == NodeKind::FieldDecl
                || dec->kind == NodeKind::DeclModifierList);
        if (member_var) {
            auto rep = fresh(NodeKind::DeclModifierList, *k, *dec);
            rep->has_alignment_spec = true;
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[arg_idx]));
            if (dec->kind == NodeKind::DeclModifierList) {
                for (auto& c : p.children[dec_idx]->children) {
                    rep->children.push_back(std::move(c));
                }
            } else {
                rep->children.push_back(std::move(p.children[dec_idx]));
            }
            return {dec_idx + 1 - i, std::move(rep), {}, {}};
        }
        // A local, static or namespace-scope VARIABLE's specifier is the
        // alignment of its storage ([dcl.align]/1) and appertains to the
        // declared entity, so it hangs on the declarator's name: `(NameRef
        // buf (TokenKw alignas (paren)))`, one child per specifier. Not
        // the member's wrapper: a statement-level DeclModifierList makes
        // another kind of declaration of it for the passes that rewrite
        // plain VarDecls (a coroutine's locals, a header declaration).
        // On anything else — a function, a class behind a modifier — it
        // says nothing cpplet models and is dropped.
        Node* var = p.children[dec_idx].get();
        while (var && var->kind == NodeKind::DeclModifierList) {
            var = var->children.empty() ? nullptr : var->children.back().get();
        }
        if (var && var->kind == NodeKind::VarDecl && var->children.size() >= 2) {
            Node* name = var->children[1].get();
            while (name && name->kind == NodeKind::QualifiedName) {
                name = name->children.empty() ? nullptr
                                              : name->children.back().get();
            }
            if (name && name->kind == NodeKind::NameRef) {
                NodePtr spec = std::move(p.children[i]);
                spec->children.push_back(std::move(p.children[arg_idx]));
                name->children.push_back(std::move(spec));
            }
        }
        return {dec_idx + 1 - i, std::move(p.children[dec_idx]), {}, {}};
    }
};

}  // namespace

RulePtr make_alignas_spec_rule() {
    return std::make_unique<AlignasSpecRule>();
}
