#include "semantics/substitute.h"

#include "parser/ast.h"

NodePtr substitute(const Node& subtree, const SubstitutionMap& mapping) {
    // Replacement: a dependent NameRef whose text is mapped becomes
    // a deep-copy of the mapping target. The replacement subtree may
    // itself contain `is_dependent` NameRefs (when the argument was
    // expressed in terms of an enclosing template's parameter) —
    // those stay flagged so a future substitute() pass with a wider
    // mapping can rewrite them too.
    if (subtree.is_dependent && subtree.kind == NodeKind::NameRef) {
        auto it = mapping.find(subtree.text);
        if (it != mapping.end() && it->second) {
            return deep_copy(*it->second);
        }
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
    out->is_dependent = subtree.is_dependent;
    out->children.reserve(subtree.children.size());
    for (const auto& c : subtree.children) {
        out->children.push_back(substitute(*c, mapping));
    }
    return out;
}
