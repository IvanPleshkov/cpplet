#include "semantics/validate_placeholders.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstdint>
#include <string>
#include <utility>

namespace {

using ast_helpers::child_at;

class Placeholders {
public:
    Placeholders(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag)
        : st_(st), registry_(registry), diag_(diag) {}

    // `fn`: the function whose `return` statements are read.
    void read(const Node& n, const Scope* s, const Node* fn) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr) return;
        // The body of a lambda is that of its closure's `operator()`.
        if (n.kind == NodeKind::LambdaExpr) return;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        std::string why;
        if (n.kind == NodeKind::FuncDef) {
            fn = &n;
            if (placeholder_return_without_value(n, st_, s, why)) report(*child_at(n, 0), std::move(why));
        } else if (n.kind == NodeKind::ClassDecl || n.kind == NodeKind::CtorDef || n.kind == NodeKind::DtorDef) {
            fn = nullptr;
        } else if (n.kind == NodeKind::VarDecl && n.children.size() >= 3 && n.children[0] && n.children[2]) {
            if (pointer_placeholder_refuses(*n.children[0], *n.children[2], st_, s, &registry_, why))
                report(*n.children[2], std::move(why));
        } else if (n.kind == NodeKind::ReturnStmt && fn && child_at(n, 0)) {
            if (returned_value_refused(*fn->children[0], *n.children[0], st_, s, &registry_, why))
                report(*n.children[0], std::move(why));
        }
        for (const NodePtr& c : n.children)
            if (c) read(*c, s, fn);
    }

    // The names of class templates that no class is deduced for.
    void read_classes(const Node& n, const Scope* s) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::LambdaExpr) return;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        std::string why;
        if (semantics::class_provably_not_deduced(st_, n, s, why)) report(n, std::move(why));
        for (const NodePtr& c : n.children)
            if (c) read_classes(*c, s);
    }

private:
    SymbolTable& st_;
    const InstanceRegistry& registry_;
    Diagnostics& diag_;

    void report(const Node& at, std::string why) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        loc.tu_index = at.tu_index;
        if (!diag_.has_error_at(loc)) diag_.error(loc, std::move(why));
    }
};

bool is_literal(const Node& n) {
    const Node& e = *ast_helpers::peel_parens(&n);
    return e.kind == NodeKind::IntegerLit || e.kind == NodeKind::FloatLit || e.kind == NodeKind::BoolLit
        || e.kind == NodeKind::CharLit || e.kind == NodeKind::NullPtrLit;
}

}  // namespace

bool returned_value_refused(const Node& type, const Node& operand, SymbolTable& st, const Scope* scope,
                            const InstanceRegistry* registry, std::string& why) {
    if (pointer_placeholder_refuses(type, operand, st, scope, registry, why)) return true;
    if (operand.kind == NodeKind::InitList && type_has_auto_placeholder(type)) {
        why = "a return type is not deduced from a braced list";   // [dcl.spec.auto.general]/9
        return true;
    }
    // A returned literal is the lowering's (P2748, `returning a reference to a literal temporary`),
    // and a name that is moved from is the question of an rvalue reference.
    const Node* const written = peel_type_alias_chain(&type, st, scope, registry);
    if (!written || written->kind != NodeKind::ReferenceType || written->punct_id != PunctuatorId::Amp
        || type_has_auto_placeholder(*written) || operand.kind == NodeKind::InitList || is_literal(operand)) return false;
    Declaration returned;
    returned.kind = DeclKind::Variable;
    returned.owning_scope = const_cast<Scope*>(scope);
    return reference_init_provably_ill_formed(*written, operand, returned, st, scope, why);
}

void validate_placeholders(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag, const Node& root) {
    if (diag.has_errors()) return;
    Placeholders placeholders(st, registry, diag);
    placeholders.read(root, &st.root(), nullptr);
    placeholders.read_classes(root, &st.root());
    for (const auto& instance : registry.entries())
        if (instance && !instance->pruned && instance->tree) placeholders.read_classes(*instance->tree, nullptr);
}
