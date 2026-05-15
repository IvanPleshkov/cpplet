#include "semantics/derive_comparison_ops.h"

#include "parser/ast.h"

#include <array>
#include <memory>
#include <utility>

namespace {

bool is_spaceship_decl(const Node& n) {
    if (n.kind != NodeKind::FuncDecl && n.kind != NodeKind::FuncDef) return false;
    if (!n.is_defaulted) return false;
    if (n.children.size() < 2) return false;
    const Node& name = *n.children[1];
    return name.kind == NodeKind::OperatorName
        && name.punct_id == PunctuatorId::Spaceship;
}

// Build a synthesised FuncDecl for one of the four relational ops.
// Shape mirrors the parsed source-form: `(BuiltinType bool)
// (OperatorName op) (ParamList <deep-copy>)`. The trailing-const
// qualifier rides on `keyword_id`, copied verbatim from the source.
NodePtr synth_comparison_decl(const Node& source, PunctuatorId op) {
    auto rep = std::make_unique<Node>();
    rep->kind = NodeKind::FuncDecl;
    rep->start_loc = source.start_loc;
    rep->end_loc = source.end_loc;
    rep->keyword_id = source.keyword_id;  // const-qualifier, if any.

    auto ret = std::make_unique<Node>();
    ret->kind = NodeKind::BuiltinType;
    ret->keyword_id = KeywordId::Bool;
    ret->start_loc = source.start_loc;
    ret->end_loc = source.end_loc;
    rep->children.push_back(std::move(ret));

    auto name = std::make_unique<Node>();
    name->kind = NodeKind::OperatorName;
    name->punct_id = op;
    name->start_loc = source.start_loc;
    name->end_loc = source.end_loc;
    rep->children.push_back(std::move(name));

    // Source's child layout: [return_type, name, param_list, ...]. The
    // param_list at index 2 is what we duplicate; anything past it
    // (RequiresClause) is left out — defaulted ops don't carry one.
    if (source.children.size() >= 3 && source.children[2]) {
        rep->children.push_back(deep_copy(*source.children[2]));
    } else {
        auto pl = std::make_unique<Node>();
        pl->kind = NodeKind::ParamList;
        pl->start_loc = source.start_loc;
        pl->end_loc = source.end_loc;
        rep->children.push_back(std::move(pl));
    }
    return rep;
}

void process_class_body(Node& body) {
    // First locate each defaulted-<=> child by index so we can splice
    // the four synth siblings in place. Done in a separate pass so we
    // don't invalidate iterators while inserting.
    std::vector<std::size_t> spaceship_positions;
    for (std::size_t k = 0; k < body.children.size(); ++k) {
        const Node* c = body.children[k].get();
        if (c && is_spaceship_decl(*c)) {
            spaceship_positions.push_back(k);
        }
    }
    if (spaceship_positions.empty()) return;

    static constexpr std::array<PunctuatorId, 4> kOps = {
        PunctuatorId::Less,
        PunctuatorId::LessEqual,
        PunctuatorId::Greater,
        PunctuatorId::GreaterEqual,
    };

    // Walk back-to-front so earlier indices stay valid after each
    // insert. Bump the column for each synth so the symbol-table dump
    // (which sorts by (line, column)) gets a deterministic order
    // matching the kOps order — without it, all four would share the
    // source `<=>`'s location and fall back to unordered_map iteration.
    for (auto it = spaceship_positions.rbegin();
         it != spaceship_positions.rend(); ++it) {
        const std::size_t pos = *it;
        const Node& src = *body.children[pos];
        for (std::size_t i = 0; i < kOps.size(); ++i) {
            NodePtr synth = synth_comparison_decl(src, kOps[i]);
            synth->start_loc.column += i + 1;
            body.children.insert(body.children.begin() + pos + 1 + i,
                                 std::move(synth));
        }
    }
}

void walk(Node& n) {
    if (n.kind == NodeKind::ClassBody) {
        process_class_body(n);
    }
    for (auto& c : n.children) {
        if (c) walk(*c);
    }
}

}  // namespace

void derive_comparison_ops(Node& root) {
    walk(root);
}
