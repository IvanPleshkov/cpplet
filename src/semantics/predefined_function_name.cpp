#include "semantics/predefined_function_name.h"

#include <string>
#include <string_view>

#include "parser/ast.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

namespace {

// The last component of a declarator-id: `f`, `S::f`, `f<int>`, `n::f<int>`.
const Node* unqualified_name(const Node* n) {
    while (n && !n->children.empty()
           && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId))
        n = n->kind == NodeKind::TemplateId ? n->children.front().get()
                                            : n->children.back().get();
    return n;
}

// The name of a function definition, empty for a node that is none (or whose
// name has no spelling).
std::string_view defined_function_name(const Node& n, SymbolTable& st) {
    const auto child_name = [&](std::size_t i) -> std::string_view {
        const Node* name = i < n.children.size() ? unqualified_name(n.children[i].get()) : nullptr;
        return name ? declared_name_of(*name, st) : std::string_view{};
    };
    switch (n.kind) {
        case NodeKind::FuncDef:
            return child_name(1);
        case NodeKind::CtorDef:
            return child_name(0);
        case NodeKind::DtorDef:
        case NodeKind::OutOfLineDtorDef: {
            const std::string_view cls = child_name(0);
            return cls.empty() ? cls : st.intern("~" + std::string(cls));
        }
        case NodeKind::LambdaExpr:
            return "operator()";
        default:
            return {};
    }
}

void replace_in(Node& n, std::string_view function, SymbolTable& st) {
    const std::string_view defined = defined_function_name(n, st);
    if (!defined.empty()) function = defined;
    for (auto& c : n.children)
        if (c) replace_in(*c, function, st);
    if (n.kind != NodeKind::NameRef || function.empty()
        || (n.text != "__func__" && n.text != "__FUNCTION__"))
        return;
    n.kind = NodeKind::StringLit;
    n.keyword_id = KeywordId::Char;
    n.text = function;
}

}  // namespace

void replace_predefined_function_names(SymbolTable& st, Node& root) {
    replace_in(root, {}, st);
}
