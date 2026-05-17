#include "semantics/expand_template_for.h"

#include "parser/ast.h"

namespace semantics {

namespace {

// Deep-copy `subtree`, replacing every `NameRef` whose `text` matches
// `var_name` with a fresh deep-copy of `replacement`. Other nodes are
// copied verbatim. Used to splice the per-iteration value into the
// body so loop-var references in the body become the actual constant
// (or expression) — enabling the body's AST-fold-time metafunctions
// to see a literal arg.
NodePtr deep_copy_with_substitution(const Node& subtree,
                                      std::string_view var_name,
                                      const Node& replacement) {
    if (subtree.kind == NodeKind::NameRef && subtree.text == var_name) {
        return deep_copy(replacement);
    }
    auto out = std::make_unique<Node>();
    out->kind = subtree.kind;
    out->start_loc = subtree.start_loc;
    out->end_loc = subtree.end_loc;
    out->keyword_id = subtree.keyword_id;
    out->punct_id = subtree.punct_id;
    out->text = subtree.text;
    out->int_value = subtree.int_value;
    out->float_value = subtree.float_value;
    out->ud_suffix = subtree.ud_suffix;
    out->type_modifiers = subtree.type_modifiers;
    out->is_dependent = subtree.is_dependent;
    out->is_pack = subtree.is_pack;
    out->is_defaulted = subtree.is_defaulted;
    out->is_noexcept = subtree.is_noexcept;
    out->is_final = subtree.is_final;
    out->is_pure_virtual = subtree.is_pure_virtual;
    out->resolved_decl = subtree.resolved_decl;
    out->children.reserve(subtree.children.size());
    for (const auto& c : subtree.children) {
        if (!c) {
            out->children.push_back(nullptr);
        } else {
            out->children.push_back(
                deep_copy_with_substitution(*c, var_name, replacement));
        }
    }
    return out;
}

NodePtr expand_one(const Node& tfor) {
    if (tfor.children.size() < 4) return nullptr;
    const Node& name_slot = *tfor.children[1];
    const Node& range = *tfor.children[2];
    const Node& body = *tfor.children[3];
    if (name_slot.kind != NodeKind::NameRef) return nullptr;
    if (range.kind != NodeKind::InitList) return nullptr;
    const std::string_view var_name = name_slot.text;

    // P1306 semantics — each iteration's body is a separately
    // compiled copy with the loop variable substituted by the
    // current element. We splice the element directly into NameRef
    // sites in the body so AST-fold-time metafunctions see a
    // literal (`identifier_of(m)` where `m` got `^^Foo` substituted
    // can fold to the StringLit `"Foo"`).
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::Block;
    out->start_loc = tfor.start_loc;
    out->end_loc = tfor.end_loc;
    for (const auto& elem : range.children) {
        if (!elem) continue;
        auto iter_body = deep_copy_with_substitution(body, var_name, *elem);
        // Wrap each iteration in its own Block so a `break` /
        // `continue` inside the body (not standard for template-for
        // but the user may have one anyway) doesn't escape the
        // unrolled chain. The wrapper Block also gives us a clean
        // scope frame per iteration.
        auto iter_block = std::make_unique<Node>();
        iter_block->kind = NodeKind::Block;
        iter_block->start_loc = tfor.start_loc;
        iter_block->end_loc = tfor.end_loc;
        if (iter_body->kind == NodeKind::Block) {
            // Body already a Block — move its children straight in
            // so the user's local var decls remain at the right
            // scope depth.
            for (auto& c : iter_body->children) {
                if (c) iter_block->children.push_back(std::move(c));
            }
        } else {
            iter_block->children.push_back(std::move(iter_body));
        }
        out->children.push_back(std::move(iter_block));
    }
    return out;
}

void walk(Node& node) {
    // Post-order: descend first so nested template-fors inside the
    // body of an outer template-for get expanded before we rewrite
    // the outer one (whose body deep-copy would otherwise duplicate
    // unresolved inner TemplateForStmts N times).
    for (auto& c : node.children) {
        if (c) walk(*c);
    }
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        Node* c = node.children[i].get();
        if (!c || c->kind != NodeKind::TemplateForStmt) continue;
        if (auto rep = expand_one(*c)) {
            node.children[i] = std::move(rep);
        }
    }
}

}  // namespace

void expand_template_for(Node& root) {
    walk(root);
}

}  // namespace semantics
