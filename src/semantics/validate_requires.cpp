#include "semantics/validate_requires.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/abbreviated_templates.h"

namespace {

bool introduces_template_context(const Node& node) {
    if (node.kind == NodeKind::TemplateDecl) {
        return !node.children.empty() && node.children[0]
            && node.children[0]->kind == NodeKind::TemplateParamList
            && !node.children[0]->children.empty();
    }
    if (node.kind != NodeKind::FuncDecl && node.kind != NodeKind::FuncDef
        && node.kind != NodeKind::CtorDecl && node.kind != NodeKind::CtorDef
        && node.kind != NodeKind::LambdaExpr) return false;
    for (const auto& child : node.children) {
        if (!child) continue;
        if (child->kind == NodeKind::TemplateParamList
            && !child->children.empty()) return true;
        if (has_placeholder_parameters(*child)) return true;
    }
    return false;
}

void walk(const Node& node, Diagnostics& diagnostics, bool templated) {
    templated = templated || introduces_template_context(node);
    if (!templated
        && (node.kind == NodeKind::FuncDecl || node.kind == NodeKind::FuncDef
            || node.kind == NodeKind::CtorDecl || node.kind == NodeKind::CtorDef
            || node.kind == NodeKind::LambdaExpr)) {
        for (const auto& child : node.children) {
            if (!child || child->kind != NodeKind::RequiresClause) continue;
            DiagnosticLocation location;
            location.line = child->start_loc.line;
            location.column = child->start_loc.column;
            diagnostics.error(location,
                "non-templated function cannot have a requires-clause");
        }
    }
    for (const auto& child : node.children) {
        if (child) walk(*child, diagnostics, templated);
    }
}

} // namespace

void validate_requires_placement(const Node& root, Diagnostics& diagnostics) {
    walk(root, diagnostics, false);
}

void validate_fold_operands(const Node& node, Diagnostics& diagnostics) {
    for (const auto& child : node.children) {
        if (!child) continue;
        if (node.kind == NodeKind::FoldExpr) {
            switch (child->kind) {
                // (g++ and clang++ take a `throw` there, which is none either.)
                case NodeKind::BinaryOp: case NodeKind::TernaryExpr: case NodeKind::CommaExpr: {
                    DiagnosticLocation location;
                    location.line = child->start_loc.line;
                    location.column = child->start_loc.column;
                    diagnostics.error(location,
                        "an operand of a fold-expression that is no cast-expression needs parentheses");
                    break;
                }
                default: break;
            }
        }
        validate_fold_operands(*child, diagnostics);
    }
}
