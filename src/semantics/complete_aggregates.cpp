#include "semantics/complete_aggregates.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

#include <string_view>

namespace semantics {

namespace {

// Match a `std::meta::<fn>` or bare `<fn>` callee (after `using
// namespace std::meta;`). Returns the unqualified function name on
// success; an empty view when the callee isn't a recognised meta
// call. Mirrors the matcher in `intrinsics.cpp` but lives here
// because Tier 13 isn't part of the intrinsics fold dispatch.
std::string_view match_std_meta(const Node& callee) {
    if (callee.kind == NodeKind::NameRef) {
        const std::string_view t = callee.text;
        if (t == "define_aggregate" || t == "data_member_spec") return t;
        return {};
    }
    if (callee.kind == NodeKind::QualifiedName
        && callee.children.size() == 3
        && callee.children[0]
        && callee.children[0]->kind == NodeKind::NameRef
        && callee.children[0]->text == "std"
        && callee.children[1]
        && callee.children[1]->kind == NodeKind::NameRef
        && callee.children[1]->text == "meta"
        && callee.children[2]
        && callee.children[2]->kind == NodeKind::NameRef) {
        const std::string_view t = callee.children[2]->text;
        if (t == "define_aggregate" || t == "data_member_spec") return t;
    }
    return {};
}

// Build the field VarDecl that backs one `data_member_spec(^^T,
// "name")` call. Children of the resulting node: (Type, NameRef).
// Returns null when the spec didn't match the expected shape — the
// caller skips the member silently rather than synthesising a
// half-formed field.
NodePtr build_field_from_spec(const Node& spec_call, SymbolTable& st) {
    if (spec_call.kind != NodeKind::CallExpr
        || spec_call.children.size() < 2) return nullptr;
    const Node& callee = *spec_call.children[0];
    if (match_std_meta(callee) != "data_member_spec") return nullptr;
    const Node& args = *spec_call.children[1];
    if (args.kind != NodeKind::ArgList
        || args.children.size() < 2) return nullptr;
    const Node& type_arg = *args.children[0];
    const Node& name_arg = *args.children[1];
    if (type_arg.kind != NodeKind::ReflectionExpr
        || type_arg.children.empty()) return nullptr;
    if (name_arg.kind != NodeKind::StringLit) return nullptr;

    // Type slot — deep-copy the operand subtree of `^^T`. Builtin
    // types (`^^int`), NameRef-of-class (`^^Foo`), and TemplateId
    // shapes (`^^Box<int>`) all flow through as the operand carries
    // the structural identity. ReflectionExprs whose operand is
    // `^^::` or a unique sentinel get caught earlier (no Declaration
    // pinned by `fold_reflection_operator`).
    NodePtr type_node = deep_copy(*type_arg.children[0]);

    auto name_node = std::make_unique<Node>();
    name_node->kind = NodeKind::NameRef;
    name_node->text = st.intern(name_arg.text);
    name_node->start_loc = name_arg.start_loc;
    name_node->end_loc = name_arg.end_loc;

    auto vd = std::make_unique<Node>();
    vd->kind = NodeKind::VarDecl;
    vd->start_loc = spec_call.start_loc;
    vd->end_loc = spec_call.end_loc;
    vd->children.push_back(std::move(type_node));
    vd->children.push_back(std::move(name_node));
    return vd;
}

// Apply one `define_aggregate(^^Cls, {spec, …})` call. Returns true
// when the target class was located and at least one spec parsed
// and registered — the caller then rewrites the CallExpr in place
// to keep the surrounding expression well-formed.
bool apply_define_aggregate(SymbolTable& st, const Node& call) {
    if (call.kind != NodeKind::CallExpr
        || call.children.size() < 2) return false;
    const Node& callee = *call.children[0];
    if (match_std_meta(callee) != "define_aggregate") return false;
    const Node& args = *call.children[1];
    if (args.kind != NodeKind::ArgList
        || args.children.size() < 2) return false;

    // First arg — `^^Cls` reflection of the target.
    const Node& target_refl = *args.children[0];
    if (target_refl.kind != NodeKind::ReflectionExpr) return false;
    const Declaration* target = target_refl.resolved_decl;
    if (!target || target->kind != DeclKind::Type) return false;
    if (!target->ast_node
        || target->ast_node->kind != NodeKind::ClassDecl) return false;
    if (!target->introduced_scope) return false;

    // The Declaration's `ast_node` is borrowed-const; the class
    // body is owned by the parser and outlives us, so this
    // `const_cast` is a controlled adjustment (we never alter
    // fields we don't own — just append to `children` and tweak
    // a body we synth here).
    Node& class_decl = const_cast<Node&>(*target->ast_node);

    Node* body = nullptr;
    for (auto& c : class_decl.children) {
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    }
    if (!body) {
        // Incomplete forward declaration — synth a fresh ClassBody
        // so the new members have a home in the AST.
        auto nb = std::make_unique<Node>();
        nb->kind = NodeKind::ClassBody;
        nb->start_loc = class_decl.start_loc;
        nb->end_loc = class_decl.end_loc;
        body = nb.get();
        class_decl.children.push_back(std::move(nb));
    }

    // Second arg — InitList of `data_member_spec(...)` calls.
    const Node& members = *args.children[1];
    if (members.kind != NodeKind::InitList) return false;

    bool any = false;
    for (const auto& mc : members.children) {
        if (!mc) continue;
        NodePtr vd = build_field_from_spec(*mc, st);
        if (!vd) continue;
        const Node* vd_raw = vd.get();
        body->children.push_back(std::move(vd));
        // Graft the new field's Declaration into the class's
        // introduced_scope. `register_declaration` is the same
        // entry point the instantiator uses for slice-4 deferred
        // specialisations — no re-running of build_scopes needed.
        register_declaration(st, *vd_raw, target->introduced_scope);
        any = true;
    }
    return any;
}

void walk(SymbolTable& st, Node& n, bool& any) {
    // Fire bottom-up: nested `data_member_spec(...)` calls don't
    // need their own substitution today (they're consumed by the
    // enclosing `define_aggregate`), but recursing first keeps the
    // pass robust if we later add a transform on the spec call
    // itself.
    for (auto& c : n.children) {
        if (c) walk(st, *c, any);
    }
    if (apply_define_aggregate(st, n)) {
        // Rewrite the call in place to `IntegerLit 0`. The standard
        // form is `consteval { define_aggregate(...); }`; cpplet's
        // pragmatic trigger is `int _ = (define_aggregate(...), 0);`
        // so the residue needs to be a valid expression that
        // lowers without consulting a body.
        n.kind = NodeKind::IntegerLit;
        n.text = {};
        n.int_value = 0;
        n.keyword_id = KeywordId::Invalid;
        n.punct_id = PunctuatorId::Invalid;
        n.resolved_decl = nullptr;
        n.children.clear();
        any = true;
    }
}

}  // namespace

bool complete_aggregates(SymbolTable& st, Node& root) {
    bool any = false;
    walk(st, root, any);
    return any;
}

}  // namespace semantics
