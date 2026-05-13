#include "semantics/substitute.h"

#include "parser/ast.h"

namespace {

// Walker returns a NodePtr and flips `ok` when it detects an ill-
// formed shape produced by substitution. Today only one detector is
// active: a `QualifiedName` whose first child is not name-like.
NodePtr walk(const Node& subtree,
             const SubstitutionMap& mapping,
             bool& ok) {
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
        out->children.push_back(walk(*c, mapping, ok));
    }

    // SFINAE detector: a QualifiedName's qualifier slots must contain
    // name-like nodes after substitution. The first child may be a
    // NameRef, QualifiedName, or TemplateId; non-first children must
    // be NameRefs (member-name slots). Anything else means a template
    // parameter was substituted into a slot that can't be a name
    // (e.g. `T::value_type` with `T = int` → BuiltinType-int as the
    // qualifier). Slice 6's overload-pruning step uses this signal.
    if (out->kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i < out->children.size(); ++i) {
            const Node& c = *out->children[i];
            if (i == 0) {
                if (c.kind != NodeKind::NameRef
                    && c.kind != NodeKind::QualifiedName
                    && c.kind != NodeKind::TemplateId) {
                    ok = false;
                }
            } else {
                if (c.kind != NodeKind::NameRef) ok = false;
            }
        }
    }

    return out;
}

}  // namespace

SubstitutionResult substitute(const Node& subtree,
                               const SubstitutionMap& mapping) {
    SubstitutionResult result;
    result.ok = true;
    result.tree = walk(subtree, mapping, result.ok);
    return result;
}
