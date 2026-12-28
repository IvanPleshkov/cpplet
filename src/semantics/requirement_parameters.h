#pragma once

#include "parser/ast.h"
#include "semantics/constraint.h"

#include <cstddef>
#include <vector>

namespace semantics {

// While a walk is in `requires (R& r) { … }` and `R` is still a template parameter: `r`. Its uses have no pin,
// and what `tr<decltype(r.begin())>` is cannot be told (`select_specialization`).
class RequirementParameters {
public:
    explicit RequirementParameters(const Node& n) : opens_(n.kind == NodeKind::RequiresExpr) {
        if (!opens_) return;
        before_ = open().size();
        for (const NodePtr& c : n.children) {
            const Node* const list = c && c->kind == NodeKind::ParenGroup && !c->children.empty() ? c->children[0].get() : c.get();
            if (!list || list->kind != NodeKind::ParamList) continue;
            for (const NodePtr& p : list->children) {
                if (p && p->kind == NodeKind::ParamDecl && p->children.size() > 1 && p->children[0] && p->children[1])
                    open().push_back(p.get());
            }
        }
    }
    RequirementParameters(const RequirementParameters&) = delete;
    RequirementParameters& operator=(const RequirementParameters&) = delete;
    ~RequirementParameters() { if (opens_) open().resize(before_); }

    // Does the expression `n` name one?
    static bool named_in(const Node& n) {
        if (open().empty()) return false;
        if (n.kind == NodeKind::NameRef && !n.resolved_decl)
            for (const Node* const p : open())
                if (p->children[1]->text == n.text && tree_has_dependent_name_ref(*p->children[0])) return true;
        for (const NodePtr& c : n.children)
            if (c && named_in(*c)) return true;
        return false;
    }

private:
    static std::vector<const Node*>& open() {
        static thread_local std::vector<const Node*> parameters;
        return parameters;
    }
    const bool opens_;
    std::size_t before_ = 0;
};

}  // namespace semantics
