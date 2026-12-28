#include "semantics/name_anonymous_unions.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"

#include <memory>
#include <string>
#include <unordered_map>
#include <utility>

namespace {

// Builds nodes at the place of `src`, for the lookup as well as for a message.
NodePtr node_at(NodeKind kind, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    n->tu_index = src.tu_index;
    n->tu_order = src.tu_order;
    return n;
}

struct Walker {
    SymbolTable& st;
    Scope* current;   // of the union
    // The variable a member was declared as, and the object it is a member of.
    std::unordered_map<const Declaration*, const Declaration*> object_of;
    int count = 0;

    static Node* union_in(Node& n) {
        Node* u = &n;
        while (u && u->kind == NodeKind::DeclModifierList) u = u->children.empty() ? nullptr : u->children.back().get();
        return u && u->kind == NodeKind::ClassDecl && u->keyword_id == KeywordId::Union
            && ast_helpers::is_anonymous_member(*u) ? u : nullptr;
    }

    NodePtr name(std::string_view text, const Node& src, const Declaration* denotes) {
        NodePtr n = node_at(NodeKind::NameRef, src);
        n->text = text;
        n->resolved_decl = denotes;
        return n;
    }

    // The members of an anonymous union or struct in the union are its own.
    void note_members(const Node& body, const Declaration* object) {
        for (const auto& m : body.children) {
            if (!m) continue;
            if (ast_helpers::is_anonymous_member(*m)) {
                note_members(*m->children.front(), object);
                continue;
            }
            const Node* field = ast_helpers::nonstatic_data_member(m.get());
            if (!field || field->children.size() < 2 || !field->children[1]) continue;
            if (const auto* hit = current->find_direct(field->children[1]->text))
                for (const Declaration* d : *hit)
                    if (d->ast_node == field) object_of[d] = object;
        }
    }

    void name_union(Node& parent, std::size_t at) {
        Node& u = *union_in(*parent.children[at]);
        const std::string k = std::to_string(count++);
        const std::string_view type = st.intern("__anon_union_" + k);
        const std::string_view object = st.intern("__anon_union_object_" + k);

        NodePtr var = node_at(NodeKind::VarDecl, u);
        var->children.push_back(name(type, u, nullptr));
        var->children.push_back(name(object, u, nullptr));
        const Node* const var_decl = var.get();
        Node& type_name = *var->children[0];
        // `static` and the like belong to the object.
        NodePtr written = std::move(parent.children[at]);
        NodePtr cls;
        if (written.get() == &u) {
            cls = std::move(written);
        } else {
            Node* list = written.get();
            while (list->children.back().get() != &u) list = list->children.back().get();
            cls = std::exchange(list->children.back(), std::move(var));
            var = std::move(written);
        }
        cls->children.insert(cls->children.begin(), name(type, u, nullptr));
        parent.children[at] = std::move(cls);
        parent.children.insert(parent.children.begin() + static_cast<std::ptrdiff_t>(at) + 1, std::move(var));
        register_declaration(st, *parent.children[at], current);
        register_declaration(st, *parent.children[at + 1], current);
        const Scope* const members = st.scope_for(&u);
        type_name.resolved_decl = members ? members->owning_decl : nullptr;
        const Declaration* declared = nullptr;
        if (const auto* hit = current->find_direct(object))
            for (const Declaration* d : *hit)
                if (d->ast_node == var_decl) declared = d;
        if (declared) note_members(*u.children[1], declared);
    }

    struct Around {
        const Node* node;
        const Around* outer;
    };

    void name_unions(Node& n, const Around* outer) {
        const Around here{&n, outer};
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            if (union_in(*n.children[i])) {
                Scope* scope = nullptr;
                for (const Around* a = &here; a && !scope; a = a->outer) scope = st.scope_for(a->node);
                current = scope ? scope : &st.root();
                if (!scope_pred::is_class(current)) name_union(n, i);
            }
            name_unions(*n.children[i], &here);
        }
    }

    // A closure stands before the union that its body names, so this is a walk of its own.
    void rewrite_names(NodePtr& slot) {
        Node& n = *slot;
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            const Node* const before = n.children[i].get();
            if (!before) continue;
            rewrite_names(n.children[i]);
            if (n.children[i].get() == before) continue;
            n.children.refresh_kind(i);
            if (n.kind == NodeKind::SizeofType) n.kind = NodeKind::SizeofExpr;   // `sizeof(ns::i)`
        }
        if (!n.resolved_decl || (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName)) return;
        const auto it = object_of.find(n.resolved_decl);
        if (it == object_of.end()) return;
        // `i` and `ns::i`: the qualifier names the scope of the object.
        const std::string_view member = n.kind == NodeKind::NameRef ? n.text : n.children.back()->text;
        NodePtr access = node_at(NodeKind::MemberAccess, n);
        access->punct_id = PunctuatorId::Dot;
        NodePtr of = name(member, n, nullptr);
        n.resolved_decl = it->second;
        (n.kind == NodeKind::NameRef ? n : *n.children.back()).text = it->second->name;
        if (n.kind == NodeKind::QualifiedName) n.children.back()->resolved_decl = it->second;
        access->children.push_back(std::move(slot));
        access->children.push_back(std::move(of));
        slot = std::move(access);
    }
};

}  // namespace

void name_anonymous_unions(SymbolTable& st, Node& root) {
    Walker w{st, &st.root(), {}};
    w.name_unions(root, nullptr);
    if (w.object_of.empty()) return;
    for (NodePtr& c : root.children)
        if (c) w.rewrite_names(c);
}
