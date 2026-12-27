#pragma once

#include "parser/ast.h"
#include "semantics/declaration.h"

#include <string_view>

// The qualified name in the using-declaration of the class `cls` for the member `name`: `J::type` of
// `struct U : I, J { using J::type; };`. Null when the class has none. What it names is the member of
// `U`, whatever the bases declare ([class.member.lookup]/4), also when they were not known when the
// scope of `U` was built and the scope has no entry for it.
inline const Node* using_declared_name(const Declaration& cls, std::string_view name) {
    if (name.empty() || !cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl) return nullptr;
    for (const NodePtr& body : cls.ast_node->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const NodePtr& m : body->children) {
            const Node* const named = m && m->kind == NodeKind::UsingDecl && m->keyword_id != KeywordId::Enum
                && !m->children.empty() ? m->children[0].get() : nullptr;
            if (named && named->kind == NodeKind::QualifiedName && named->children.size() >= 2
                && named->children.back() && named->children.back()->kind == NodeKind::NameRef
                && named->children.back()->text == name && named->children[named->children.size() - 2])
                return named;
        }
    }
    return nullptr;
}
