#include "semantics/type_listed_enumerators.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/symbol_table.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace {

struct EnumeratorList {
    SymbolTable& st;
    const Node& decl;
    const Scope* scope;             // where the list is written
    std::vector<const Node*> enumerators;
    std::vector<NodePtr> types;     // filled on demand, null = not asked yet
};

const Node* initializer(const Node& enumerator) {
    return enumerator.children.size() > 1 ? enumerator.children[1].get() : nullptr;
}

NodePtr make_node(NodeKind kind, const Node& at) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = at.start_loc;
    n->end_loc = at.end_loc;
    n->tu_index = at.tu_index;
    n->tu_order = at.tu_order;
    return n;
}

// Which of the first `count` enumerators does `name` name? `count` for none.
// In a template the name of an enumerator whose type depends is not bound: it
// names the enumerator all the same, declared closer than anything outside.
std::size_t listed(const Node& name, const EnumeratorList& list, std::size_t count) {
    const Declaration* d = name.resolved_decl;
    if (!d && name.kind == NodeKind::NameRef && name.is_dependent) {
        for (std::size_t i = count; i-- > 0;)
            if (list.enumerators[i]->children[0] && list.enumerators[i]->children[0]->text == name.text) return i;
        return count;
    }
    if (!d && name.kind == NodeKind::QualifiedName && !name.children.empty() && name.children.back())
        d = name.children.back()->resolved_decl;
    if (!d || d->kind != DeclKind::Enumerator) return count;
    for (std::size_t i = 0; i < count; ++i)
        if (list.enumerators[i] == d->ast_node) return i;
    return count;
}

std::optional<std::int64_t> value_of(std::size_t index, const EnumeratorList& list) {
    Declaration d;
    d.kind = DeclKind::Enumerator;
    d.ast_node = list.enumerators[index];
    d.enum_decl_node = &list.decl;
    return semantics::enumerator_value(d, list.st.target_info());
}

bool names_type(const Node& name, const EnumeratorList& list) {
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = const_cast<Scope*>(list.scope);
    req.tu = name.tu_index;
    const LookupResult found = lookup(list.st, req);
    const Declaration* const d = found.candidates.empty() ? nullptr : found.candidates[0];
    return d && (d->kind == DeclKind::Type || d->kind == DeclKind::TemplateParam);
}

const Node& type_of(std::size_t index, EnumeratorList& list);

// Gives the names of the first `count` enumerators below `n` their types;
// `shows` says whether the type of an operand shows here.
void type_names(Node& n, bool shows, EnumeratorList& list, std::size_t count) {
    shows = shows || n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::ArgList
        || n.kind == NodeKind::SizeofExpr;
    for (std::size_t c = 0; c < n.children.size(); ++c) {
        // The names of members, which are no operands.
        if ((n.kind == NodeKind::MemberAccess && c > 0)
            || (n.kind == NodeKind::DesignatedInit && c == 0)) continue;
        NodePtr& child = n.children[c];
        if (!child) continue;
        const bool name = child->kind == NodeKind::NameRef || child->kind == NodeKind::QualifiedName;
        const std::size_t i = shows && name ? listed(*child, list, count) : count;
        if (i == count) {
            type_names(*child, shows, list, count);
            continue;
        }
        auto cast = make_node(NodeKind::NamedCast, *child);
        cast->text = list.st.intern("static_cast");
        cast->keyword_id = KeywordId::StaticCast;
        cast->children.push_back(deep_copy(type_of(i, list)));
        cast->children.push_back(std::move(child));
        child = std::move(cast);
    }
}

NodePtr type_of_value(std::size_t index, EnumeratorList& list) {
    const Node& e = *list.enumerators[index];
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(list.decl);
    if (parts.base) return deep_copy(*parts.base);
    const bool scoped = list.decl.keyword_id == KeywordId::Class
        || list.decl.keyword_id == KeywordId::Struct;
    const Node* init = initializer(e);
    if (scoped || (!init && index == 0)) return semantics::int_kind_type_node(target::IntKind::Int, e);
    if (!init) {
        // The predecessor's type, and a wider one for a value it does not hold.
        const Node& before = type_of(index - 1, list);
        const auto kind = semantics::int_kind_of(before);
        const auto value = kind ? value_of(index, list) : std::nullopt;
        if (value && *value >= 0)
            for (const target::IntKind k : {*kind, target::IntKind::Int, target::IntKind::Long})
                if (semantics::int_kind_holds_value(k, *value, false, list.st.target_info()))
                    return semantics::int_kind_type_node(k, e);
        return deep_copy(before);
    }
    // `T(3)`, `(T)3`, `static_cast<T>(3)` with a template parameter `T`.
    const Node& value = *ast_helpers::peel_parens(init);
    const Node* const target = value.children.size() == 2 && value.children[0]
            && value.children[0]->kind == NodeKind::NameRef
            && (value.kind == NodeKind::NamedCast || value.kind == NodeKind::CastExpr || value.kind == NodeKind::CallExpr)
        ? value.children[0].get() : nullptr;
    if (target && target->is_dependent && names_type(*target, list)) return deep_copy(*target);
    // `auto(init)`, with every name in it typed.
    auto prvalue = make_node(NodeKind::ArgList, *init);
    prvalue->children.push_back(deep_copy(*init));
    type_names(*prvalue, true, list, index);
    NodePtr type = infer_type(*prvalue->children[0], list.st, list.scope);
    while (type && !type->children.empty() && type->children[0]
           && (type->kind == NodeKind::ReferenceType || type->kind == NodeKind::QualifiedType)) {
        NodePtr inner = std::move(type->children[0]);
        type = std::move(inner);
    }
    if (type) return type;
    auto automatic = make_node(NodeKind::BuiltinType, *init);
    automatic->keyword_id = KeywordId::Auto;
    auto decayed = make_node(NodeKind::CallExpr, *init);
    decayed->children.push_back(std::move(automatic));
    decayed->children.push_back(std::move(prvalue));
    auto out = make_node(NodeKind::DecltypeExpr, *init);
    out->children.push_back(std::move(decayed));
    return out;
}

const Node& type_of(std::size_t index, EnumeratorList& list) {
    if (!list.types[index]) list.types[index] = type_of_value(index, list);
    return *list.types[index];
}

void walk(SymbolTable& st, Node& n, const Scope* scope) {
    if (const Scope* own = st.scope_for(&n)) scope = own;
    for (auto& c : n.children)
        if (c) walk(st, *c, scope);
    if (n.kind != NodeKind::EnumDecl) return;
    EnumeratorList list{st, n, scope, {}, {}};
    for (auto& c : n.children) {
        if (!c || c->kind != NodeKind::Enumerator || c->children.empty()) continue;
        const std::size_t before = list.enumerators.size();
        list.enumerators.push_back(c.get());
        list.types.emplace_back();
        if (before > 0) type_names(*c, false, list, before);
    }
}

}  // namespace

void type_listed_enumerators(SymbolTable& st, Node& root) { walk(st, root, nullptr); }
