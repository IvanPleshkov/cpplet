#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `Type Name : WidthExpr ;` inside a ClassBody → BitFieldDecl.
// Sits next to var-decl in the priority order and must run before
// var-decl matches the `Type Name` prefix with the colon-bearing tail
// it doesn't understand. The width expression has already folded to a
// proper Expr by this point (a literal IntegerLit in nearly all
// real-world bit-field declarations).
class BitFieldDeclRule : public Rule {
public:
    std::string_view name() const override { return "bit-field-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    // Position 1 is either the `:` (unnamed bit-field) or a NameRef
    // (named bit-field). Both branches require a `:` somewhere in the
    // window, so the block-level Colon mask check still short-circuits
    // empty blocks correctly.
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::TokenPunct || k == NodeKind::NameRef;
    }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        // A later declarator inherits its type only after the preceding
        // field has split at the comma. Never read its name as a type.
        if (!at_member_decl_start(p, i)
            || is_punct(peek(p, i, -1), PunctuatorId::Comma)) return {};

        auto finish = [&](NodePtr rep, std::size_t end_offset) {
            const Node* term = peek(p, i, end_offset);
            RuleResult result;
            result.consumed = index_alive_offset(p, i, end_offset) + 1 - i;
            if (is_punct(term, PunctuatorId::Comma)) {
                auto modifiers = clone_leading_decl_modifiers(p, i);
                modifiers.push_back(deep_copy(*rep->children[0]));
                result.trailing = std::move(modifiers.front());
                for (std::size_t k = 1; k < modifiers.size(); ++k)
                    result.trailing_extra.push_back(std::move(modifiers[k]));
            }
            result.replacement = std::move(rep);
            return result;
        };

        // The `:` of a ternary `cond ? A : B` inside a member
        // initializer (`static constexpr int v = c ? x : y;`) is NOT a
        // bit-field colon. Detect it by a matching `?` to the left at
        // this level (before any statement boundary) and bail so the
        // ternary parses normally — otherwise `c ? x : y` mis-parses as
        // `c`, a stranded `?`, and a bit-field `x : y`. Drives recursive
        // `is_same`-NTTP helpers (`get<T>` / index_of), whose member
        // value is exactly `cond ? I : next<…>::value`.
        for (std::size_t back = 1; ; ++back) {
            const Node* x = peek(p, i, -static_cast<long>(back));
            if (!x) break;
            if (is_punct(x, PunctuatorId::Question)) return {};
            if (is_punct(x, PunctuatorId::Semicolon)
                || is_punct(x, PunctuatorId::LeftBrace)
                || is_punct(x, PunctuatorId::RightBrace)
                || is_punct(x, PunctuatorId::Colon)) {
                break;
            }
        }

        // Unnamed bit-field: `Type : Width ;` (padding bits, or the
        // `:0` zero-width alignment marker). No NameRef between Type
        // and the `:`.
        if (is_punct(peek(p, i, 1), PunctuatorId::Colon)) {
            const Node* w = peek(p, i, 2);
            const Node* s = peek(p, i, 3);
            if (!w || !is_expr_kind(w->kind)) return {};
            if (!is_punct(s, PunctuatorId::Semicolon)
            && !is_punct(s, PunctuatorId::Comma)) return {};
            auto rep = fresh(NodeKind::BitFieldDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 2)]));
            return finish(std::move(rep), 3);
        }

        // Named bit-field: `Type Name : Width ;`. Also handles the
        // C++20 default-init form `Type Name : Width = Init ;`, where
        // binary-op typically folds `Width = Init` into a BinaryOp(=)
        // before this rule sees it.
        const Node* n = peek(p, i, 1);
        const Node* c = peek(p, i, 2);
        const Node* w = peek(p, i, 3);
        const Node* s = peek(p, i, 4);
        if (!n || n->kind != NodeKind::NameRef) return {};
        if (!is_punct(c, PunctuatorId::Colon)) return {};
        if (!w) return {};
        // `unsigned b : 4 {6};` (#3214): a braced default member
        // initializer, [class.mem.general] member-declarator. Nothing but
        // the width stands between the `:` and the braces.
        const Node* after_braces = peek(p, i, 5);
        if (s && (s->kind == NodeKind::Block || s->kind == NodeKind::InitList)
            && is_expr_kind(w->kind)
            && !(w->kind == NodeKind::BinaryOp
                 && w->punct_id == PunctuatorId::Assign)
            && (is_punct(after_braces, PunctuatorId::Semicolon)
                || is_punct(after_braces, PunctuatorId::Comma))) {
            auto init = fold_brace_init_element(deep_copy(*s));
            if (init->kind != NodeKind::InitList) return {};
            auto rep = fresh(NodeKind::BitFieldDecl, *t, *after_braces);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
            rep->children.push_back(std::move(init));
            return finish(std::move(rep), 5);
        }
        // `int a : 5 __attribute__((packed));`
        if (s && s->kind == NodeKind::AttributeList && is_expr_kind(w->kind) && is_punct(after_braces, PunctuatorId::Semicolon)) {
            auto field = fresh(NodeKind::BitFieldDecl, *t, *after_braces);
            for (const std::size_t at : {std::size_t{0}, std::size_t{1}, std::size_t{3}})
                field->children.push_back(std::move(p.children[index_alive_offset(p, i, at)]));
            auto rep = fresh(NodeKind::DeclModifierList, *t, *after_braces);
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 4)]));
            rep->children.push_back(std::move(field));
            return finish(std::move(rep), 5);
        }
        if (!is_punct(s, PunctuatorId::Semicolon)
            && !is_punct(s, PunctuatorId::Comma)) return {};

        // Default-init form: `w` is a BinaryOp(=, Width, Init).
        if (w->kind == NodeKind::BinaryOp
            && w->punct_id == PunctuatorId::Assign
            && w->children.size() == 2
            && is_expr_kind(w->children[0]->kind)
            && is_expr_kind(w->children[1]->kind)) {
            auto rep = fresh(NodeKind::BitFieldDecl, *t, *s);
            rep->children.push_back(std::move(p.children[i]));
            rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
            // Width is BinaryOp's left operand; Init is the right.
            auto& bin = *p.children[index_alive_offset(p, i, 3)];
            rep->children.push_back(std::move(bin.children[0]));
            rep->children.push_back(std::move(bin.children[1]));
            return finish(std::move(rep), 4);
        }
        if (!is_expr_kind(w->kind)) return {};

        auto rep = fresh(NodeKind::BitFieldDecl, *t, *s);
        rep->children.push_back(std::move(p.children[i]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        rep->children.push_back(std::move(p.children[index_alive_offset(p, i, 3)]));
        return finish(std::move(rep), 4);
    }
};

}  // namespace

RulePtr make_bit_field_decl_rule() {
    return std::make_unique<BitFieldDeclRule>();
}
