#include "semantics/desugar_tuple_like_bindings.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"

#include <string>

namespace {

int sb_counter = 0;

NodePtr make_node(NodeKind k, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = k;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = make_node(NodeKind::NameRef, src);
    n->text = text;
    return n;
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = make_node(NodeKind::IntegerLit, src);
    n->int_value = v;
    return n;
}

NodePtr make_auto_type(const Node& src) {
    auto n = make_node(NodeKind::BuiltinType, src);
    n->keyword_id = KeywordId::Auto;
    return n;
}

// `auto&` — ReferenceType wrapping `auto`.
NodePtr make_auto_ref_type(const Node& src) {
    auto n = make_node(NodeKind::ReferenceType, src);
    n->children.push_back(make_auto_type(src));
    return n;
}

NodePtr make_var_decl(NodePtr type, std::string_view name,
                        NodePtr init, const Node& src) {
    auto n = make_node(NodeKind::VarDecl, src);
    n->children.push_back(std::move(type));
    n->children.push_back(make_name_ref(name, src));
    if (init) n->children.push_back(std::move(init));
    return n;
}

// `get<I>(arg)` — CallExpr(TemplateId(NameRef get, TemplateArgList(I)),
// ArgList(NameRef arg)).
NodePtr make_get_call(std::int64_t index, std::string_view arg_name,
                       const Node& src) {
    auto callee = make_node(NodeKind::TemplateId, src);
    callee->children.push_back(make_name_ref("get", src));
    auto args_t = make_node(NodeKind::TemplateArgList, src);
    args_t->children.push_back(make_int_lit(index, src));
    callee->children.push_back(std::move(args_t));

    auto call = make_node(NodeKind::CallExpr, src);
    call->children.push_back(std::move(callee));
    auto args = make_node(NodeKind::ArgList, src);
    args->children.push_back(make_name_ref(arg_name, src));
    call->children.push_back(std::move(args));
    return call;
}

// True iff `type_spec`'s outermost shape includes a ReferenceType
// wrapper (handles `auto&`, `auto&&`, `const auto&`).
bool type_spec_has_reference(const Node& t) {
    if (t.kind == NodeKind::ReferenceType) return true;
    if (t.kind == NodeKind::QualifiedType && !t.children.empty()) {
        return type_spec_has_reference(*t.children[0]);
    }
    return false;
}

// Resolve `std::tuple_size` from `scope` and return its primary
// template Declaration. Skips through using-directives and re-opens
// — the std namespace is shared across every header that contributes
// to the tuple-like surface.
Declaration* find_tuple_size_primary(SymbolTable& st, const Scope* scope) {
    LookupRequest req;
    req.path = {std::string_view{"std"}, std::string_view{"tuple_size"}};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type && d->is_template
            && !d->is_specialization) {
            return const_cast<Declaration*>(d);
        }
    }
    return nullptr;
}

// True iff the user opted into tuple-like decomposition for
// `src_type` by providing a `std::tuple_size<src_type>`
// specialisation. This is the [dcl.struct.bind]/4.1 trigger —
// stricter than a naive "is `get` callable?" check, and the
// reason we land the rewrite over `std::pair` / `std::tuple` (and
// any user type that opts in) without disturbing aggregate-source
// decomposition for ordinary structs.
//
// We do NOT read `::value` (the binding count) because cpplet's
// constexpr folder doesn't yet resolve `integral_constant<…>::value`
// inside an unevaluated probe — the binding count comes from the
// user's `auto [a, b, …]` arity instead, and a count mismatch
// shows up as a `get<N>` resolution failure further down.
bool has_tuple_size_spec(SymbolTable& st, const Scope* scope,
                           const Node& src_type) {
    Declaration* primary = find_tuple_size_primary(st, scope);
    if (!primary) return false;
    std::vector<const Node*> args = {&src_type};
    SpecMatch match = select_specialization(st, *primary, args);
    return match.spec != nullptr;
}

// Locate the existing binding Declaration for `name` registered by
// scope_builder against `sbd_ast`. Returns nullptr if not found
// (shouldn't happen for well-formed input).
Declaration* find_binding_decl(Scope* parent, std::string_view name,
                                 const Node& sbd_ast) {
    if (!parent) return nullptr;
    const auto* hit = parent->find_direct(name);
    if (!hit) return nullptr;
    for (Declaration* d : *hit) {
        if (d->ast_node == &sbd_ast) return d;
    }
    return nullptr;
}

// Build the rewritten statement list. Returns a vector of NodePtrs
// that the walker splices in place of the original SBD.
//
// The shape we produce, for `auto[&]? [a, b, …] = init;`:
//     auto[&]? __sb_K = init;
//     auto& a = get<0>(__sb_K);
//     auto& b = get<1>(__sb_K);
//     …
//
// `auto&` is forced on the per-binding VarDecls regardless of the
// user-written qualifier — `get<I>` returns a reference, so binding
// it through `auto&` preserves write-through semantics. The
// hidden `__sb`'s qualifier mirrors the user's: `auto&` source →
// `auto& __sb` referencing init, plain `auto` → `auto __sb` copying.
std::vector<NodePtr> build_rewrite(SymbolTable& st,
                                     Scope* parent_scope,
                                     Node& sbd,
                                     const std::vector<const Node*>& names) {
    std::vector<NodePtr> out;
    const Node& type_spec = *sbd.children[0];
    NodePtr init_owned = std::move(sbd.children[2]);

    int k = ++sb_counter;
    std::string_view sb_name = st.intern("__sb_tl_" + std::to_string(k));

    // Hidden `__sb_K` VarDecl.
    NodePtr sb_type = type_spec_has_reference(type_spec)
                          ? make_auto_ref_type(sbd)
                          : make_auto_type(sbd);
    NodePtr sb_vd = make_var_decl(std::move(sb_type), sb_name,
                                    std::move(init_owned), sbd);
    Node* sb_vd_ptr = sb_vd.get();

    // Register Declaration for __sb_K so name lookup finds it from
    // the `get<I>(__sb_K)` call sites below.
    Declaration* sb_decl = st.make_declaration(sb_name,
                                                  DeclKind::Variable,
                                                  parent_scope, sb_vd_ptr);
    sb_decl->location = sbd.start_loc;
    (void)sb_decl;
    out.push_back(std::move(sb_vd));

    // One VarDecl per binding name: `auto& <name> = get<i>(__sb_K);`.
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (!names[i]) continue;
        std::string_view bname = names[i]->text;
        NodePtr bvd = make_var_decl(
            make_auto_ref_type(sbd), bname,
            make_get_call(static_cast<std::int64_t>(i), sb_name, sbd),
            sbd);
        Node* bvd_ptr = bvd.get();

        // Re-point the existing binding Declaration at the new
        // VarDecl so the lowerer's `lower_var_decl` (which keys
        // `var_map_` by `d->ast_node == &n`) finds it.
        if (Declaration* d = find_binding_decl(parent_scope, bname, sbd)) {
            d->ast_node = bvd_ptr;
            d->synthesized_type.reset();
        }
        out.push_back(std::move(bvd));
    }
    return out;
}

// Splice `replacement` (a list of statements) into `parent.children`
// at position `idx`, replacing exactly one node. Returns the number
// of nodes inserted (so the caller can advance the walk index).
std::size_t splice_at(Node& parent, std::size_t idx,
                        std::vector<NodePtr> replacement) {
    parent.children.erase(parent.children.begin()
                           + static_cast<std::ptrdiff_t>(idx));
    parent.children.insert(parent.children.begin()
                            + static_cast<std::ptrdiff_t>(idx),
                            std::make_move_iterator(replacement.begin()),
                            std::make_move_iterator(replacement.end()));
    return replacement.size();
}

struct Walker {
    SymbolTable& st;
    Scope* current = nullptr;

    void visit(Node& n) {
        // Track the current scope across scope-introducing nodes.
        Scope* saved = current;
        if (Scope* inner = st.scope_for(&n)) {
            current = inner;
        }

        // Walk children with an index — splicing may invalidate
        // iterators and we want to re-examine inserted nodes for
        // nested rewrites.
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            Node& c = *n.children[i];
            if (c.kind == NodeKind::StructuredBindingDecl) {
                if (try_rewrite(n, i)) {
                    // `i` now indexes the first replacement node;
                    // descend into it (and the rest) on next iter.
                    continue;
                }
            }
            visit(*n.children[i]);
        }
        current = saved;
    }

    bool try_rewrite(Node& parent, std::size_t idx) {
        Node& sbd = *parent.children[idx];
        if (sbd.children.size() < 3) return false;
        const Node& bracket = *sbd.children[1];
        if (bracket.kind != NodeKind::BracketGroup) return false;
        const Node& init = *sbd.children[2];

        // Collect binding name NameRefs.
        std::vector<const Node*> names;
        for (const auto& c : bracket.children) {
            if (c && c->kind == NodeKind::NameRef) names.push_back(c.get());
        }
        if (names.empty()) return false;

        // Resolve init's type. Tuple-like decomposition only applies
        // to class types — built-in arrays go through the array path,
        // pointers / scalars aren't decomposable at all. Without a
        // type we can't tell which path applies, so we skip.
        NodePtr src_type = infer_type(init, st, current);
        if (!src_type) return false;
        if (src_type->kind != NodeKind::NameRef
            && src_type->kind != NodeKind::QualifiedName
            && src_type->kind != NodeKind::TemplateId) {
            return false;
        }

        // The standard's tuple-like trigger: a matching specialisation
        // of `std::tuple_size<T>` exists.
        if (!has_tuple_size_spec(st, current, *src_type)) return false;

        std::vector<NodePtr> replacement =
            build_rewrite(st, current, sbd, names);
        if (replacement.empty()) return false;

        splice_at(parent, idx, std::move(replacement));
        return true;
    }
};

}  // namespace

void desugar_tuple_like_bindings(SymbolTable& st, Node& root) {
    sb_counter = 0;
    Walker w{st, &st.root()};
    w.visit(root);
}
