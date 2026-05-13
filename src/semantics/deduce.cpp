#include "semantics/deduce.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <unordered_set>

namespace {

NodePtr make_builtin(KeywordId kw, const Node& loc_src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BuiltinType;
    n->keyword_id = kw;
    n->start_loc = loc_src.start_loc;
    n->end_loc = loc_src.end_loc;
    return n;
}

// Recursive structural equality of two type-shape nodes. Used by
// deduction to verify that the same template parameter, when it
// appears more than once, was deduced to the same concrete type.
// Compares kind + payload + children; locations are intentionally
// ignored (they trivially differ between sites).
bool types_equal(const Node& a, const Node& b) {
    if (a.kind != b.kind) return false;
    if (a.keyword_id != b.keyword_id) return false;
    if (a.punct_id != b.punct_id) return false;
    if (a.text != b.text) return false;
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (!types_equal(*a.children[i], *b.children[i])) return false;
    }
    return true;
}

// Extract a NameRef's owning declaration, used by infer_type when the
// expression is a variable / parameter / field reference.
const Declaration* lookup_name_decl(const Node& name_ref,
                                     const SymbolTable& st,
                                     const Scope* scope) {
    if (name_ref.kind != NodeKind::NameRef) return nullptr;
    LookupRequest req;
    req.path = {name_ref.text};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    if (res.candidates.size() != 1) return nullptr;
    return res.candidates.front();
}

// For a Declaration that's a Variable / Parameter / Field, the AST
// shape is one of:
//   VarDecl(Type, Name, …)
//   ParamDecl(Type, Name)
//   FieldDecl(Type, Name) — not yet a distinct kind, falls into VarDecl
// The type slot is children[0] of the decl's ast_node.
const Node* type_slot_of(const Declaration& d) {
    if (!d.ast_node) return nullptr;
    const Node& n = *d.ast_node;
    if (n.kind == NodeKind::VarDecl
        || n.kind == NodeKind::ParamDecl
        || n.kind == NodeKind::FieldDecl) {
        if (!n.children.empty()) return n.children[0].get();
    }
    return nullptr;
}

}  // namespace

NodePtr infer_type(const Node& expr,
                    const SymbolTable& st,
                    const Scope* scope) {
    switch (expr.kind) {
        case NodeKind::IntegerLit:
            return make_builtin(KeywordId::Int, expr);
        case NodeKind::BoolLit:
            return make_builtin(KeywordId::Bool, expr);
        case NodeKind::CharLit:
            return make_builtin(KeywordId::Char, expr);
        case NodeKind::FloatLit:
            // We don't have a `double` keyword in the lexer right
            // now; the canonical builtin we keep is `int` for the
            // numeric flavour. Mark unknown so deduction doesn't
            // false-equate `1.0` with `1`.
            return nullptr;
        case NodeKind::TemplateId: {
            // A TemplateId is already a type-shape node; deep-copy
            // so the caller's `owned_storage` retains lifetime.
            return deep_copy(expr);
        }
        case NodeKind::NameRef: {
            if (const Declaration* d = lookup_name_decl(expr, st, scope)) {
                if (const Node* t = type_slot_of(*d)) return deep_copy(*t);
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}

bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           const SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           std::vector<NodePtr>& owned_storage) {
    if (template_decl.kind != NodeKind::TemplateDecl) return false;
    if (template_decl.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node& wrapped = *template_decl.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (wrapped.kind != NodeKind::FuncDef
        && wrapped.kind != NodeKind::FuncDecl) {
        // Class templates can't be deduced from a call.
        return false;
    }
    if (wrapped.children.size() < 3) return false;
    const Node& param_list = *wrapped.children[2];
    if (param_list.kind != NodeKind::ParamList) return false;

    // Count actual ParamDecls; must match arg count.
    std::vector<const Node*> param_decls;
    for (const auto& c : param_list.children) {
        if (c->kind == NodeKind::ParamDecl) param_decls.push_back(c.get());
    }
    if (call_args.kind != NodeKind::ArgList) return false;
    if (param_decls.size() != call_args.children.size()) return false;

    // Collect template-type-param names. Slice-7 deduction handles
    // only type params; non-type params have to be supplied
    // explicitly via TemplateId for now.
    std::unordered_set<std::string_view> type_param_names;
    for (const auto& p : params.children) {
        if (p->kind != NodeKind::TemplateTypeParam) continue;
        if (p->children.empty()) continue;
        if (p->children[0]->kind != NodeKind::NameRef) continue;
        type_param_names.insert(p->children[0]->text);
    }
    if (type_param_names.empty()) return false;

    // For each (param-type, arg) pair: if param-type is a bare
    // NameRef matching a template type-param, infer arg's type and
    // record it in the mapping.
    for (std::size_t i = 0; i < param_decls.size(); ++i) {
        const Node& pd = *param_decls[i];
        if (pd.children.empty()) continue;
        const Node& param_type = *pd.children[0];
        if (param_type.kind != NodeKind::NameRef) continue;
        if (!type_param_names.count(param_type.text)) continue;

        NodePtr inferred = infer_type(*call_args.children[i], st, scope);
        if (!inferred) return false;  // undeducible position

        auto it = out_mapping.find(param_type.text);
        if (it == out_mapping.end()) {
            owned_storage.push_back(std::move(inferred));
            out_mapping[param_type.text] = owned_storage.back().get();
        } else {
            // Consistency check.
            if (!types_equal(*it->second, *inferred)) return false;
        }
    }

    // All type params covered?
    for (std::string_view nm : type_param_names) {
        if (!out_mapping.count(nm)) return false;
    }
    return true;
}
