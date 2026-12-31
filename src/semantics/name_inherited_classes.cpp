#include "semantics/name_inherited_classes.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <vector>

namespace {

struct Inherited {
    const Node* base = nullptr;   // `Self<int>` as a class writes it
    bool several = false;         // two bases: which one is not said
    bool dependent = false;       // may it have the parameters of the template that `cls` is, `face<view<T>>`?
};

// The specialization of the class template `primary` among the bases of the class `cls`.
void find_base(const Node& cls, const Declaration& primary, SymbolTable& st, Inherited& out, int depth = 0) {
    if (depth > 16) return;
    const auto one = [&](const Node& spec) {
        const Node* const type = spec.children.empty() || !spec.children[0]
            ? nullptr : peel_type_alias_chain(spec.children[0].get(), st, nullptr, nullptr);
        if (!type) return;
        if (type->kind == NodeKind::TemplateId && !type->children.empty() && type->children[0]) {
            const Node& head = *type->children[0];
            const Declaration* d = head.resolved_decl;
            if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
                d = head.children.back()->resolved_decl;
            if (d != &primary || (tree_has_dependent_name_ref(*type) && !(out.dependent && depth == 0))) return;
            out.several = out.base != nullptr;
            out.base = type;
            return;
        }
        const Declaration* d = type->resolved_decl;
        if (!d && type->kind == NodeKind::QualifiedName && !type->children.empty() && type->children.back())
            d = type->children.back()->resolved_decl;
        if (d && !d->is_template && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl)
            find_base(*d->ast_node, primary, st, out, depth + 1);
    };
    for (const auto& c : cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec) one(*c);
        if (c->kind == NodeKind::BaseSpecList)
            for (const auto& b : c->children)
                if (b && b->kind == NodeKind::BaseSpec) one(*b);
    }
}

class Walk {
public:
    explicit Walk(SymbolTable& st) : st_(st) {}

    void visit(Node& n) {
        const Node* const cls = class_of(n);
        if (cls) classes_.push_back(cls);
        if (!classes_.empty() && n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0] && n.children[1])
            for (std::size_t i = 0; i < n.children[1]->children.size(); ++i)
                if (NodePtr& arg = n.children[1]->children[i]) name_type(arg, n.children[0].get(), i);
        // `struct item : face {}` and `using F = face;` in a class derived from `face<view>`.
        const std::size_t type = n.kind == NodeKind::BaseSpec ? 0 : 1;
        if (!classes_.empty() && (n.kind == NodeKind::BaseSpec || n.kind == NodeKind::UsingAliasDecl)
            && n.children.size() > type && n.children[type]) name_type(n.children[type]);
        for (const auto& c : n.children) if (c) visit(*c);
        if (cls) classes_.pop_back();
    }

private:
    SymbolTable& st_;
    std::vector<const Node*> classes_;   // the classes around, the innermost last

    // The class that `n` puts its children in: its own, or that of a member defined outside of it.
    static const Node* class_of(const Node& n) {
        if (n.kind == NodeKind::ClassDecl) return &n;
        if (n.kind != NodeKind::FuncDef || n.children.size() < 2 || !n.children[1]
            || n.children[1]->kind != NodeKind::QualifiedName) return nullptr;
        const Declaration* const member = n.children[1]->resolved_decl;
        const Scope* const home = member ? member->owning_scope : nullptr;
        const Declaration* const cls = home && home->kind == ScopeKind::Class ? home->owning_decl : nullptr;
        return cls && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl ? cls->ast_node.get() : nullptr;
    }

    // Is argument `i` of the template `head` a type, whatever overload it is? For `template <template <class> class>`
    // the name stands for the template.
    bool takes_type(const Node& head, std::size_t i) const {
        const Node& last = head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back()
            ? *head.children.back() : head;
        const Declaration* const pinned = head.resolved_decl ? head.resolved_decl : last.resolved_decl;
        const auto type_at = [&](const Declaration* d) {
            const Node* const p = d ? ast_helpers::template_param_for_argument(d->template_decl_node, i) : nullptr;
            return p && p->kind == NodeKind::TemplateTypeParam;
        };
        if (pinned) return type_at(pinned);
        if (head.kind != NodeKind::NameRef || !classes_.back()->children[0]) return false;
        LookupRequest req;
        req.path = {head.text};
        req.from_scope = st_.scope_for(classes_.back());
        req.kind = LookupKind::Ordinary;
        if (!req.from_scope) return false;
        const LookupResult found = lookup(st_, req);
        return !found.candidates.empty() && std::all_of(found.candidates.begin(), found.candidates.end(), type_at);
    }

    static bool names_class_template(const Declaration* d) {
        return d && d->is_template && d->kind == DeclKind::Type && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl;
    }

    // `view::face`, where the class `view` has the base `face<view>`; in `view` itself also as a template.
    void name_member(NodePtr& slot, const Node* head, std::size_t i) {
        if (slot->children.size() < 2 || !slot->children.back() || slot->children.back()->kind != NodeKind::NameRef) return;
        const Declaration* const d = slot->resolved_decl ? slot->resolved_decl : slot->children.back()->resolved_decl;
        const Node* const owner = slot->children[slot->children.size() - 2].get();
        const Declaration* const cls = owner ? owner->resolved_decl : nullptr;
        if (!names_class_template(d) || !cls || cls->kind != DeclKind::Type || !cls->ast_node
            || cls->ast_node->kind != NodeKind::ClassDecl || (head && !takes_type(*head, i))) return;
        Inherited in;
        in.dependent = std::find(classes_.begin(), classes_.end(), cls->ast_node) != classes_.end();
        if (cls->is_template && !in.dependent) return;
        find_base(*cls->ast_node, *d, st_, in);
        if (in.base && !in.several) slot = deep_copy(*in.base);
    }

    // `Self`, argument `i` of the template `head`; or, without a `head`, in `Self*` and `const Self&`, where the
    // name is a type in any case.
    void name_type(NodePtr& slot, const Node* head = nullptr, std::size_t i = 0) {
        switch (slot->kind) {
        case NodeKind::PointerType: case NodeKind::ReferenceType: case NodeKind::QualifiedType:
        case NodeKind::ArrayType: case NodeKind::FunctionType: case NodeKind::ParamList: case NodeKind::ParamDecl:
        case NodeKind::MemberPointerType:
            for (auto& c : slot->children) if (c) name_type(c);
            return;
        case NodeKind::NameRef: break;
        case NodeKind::QualifiedName: name_member(slot, head, i); return;
        default: return;
        }
        const Declaration* const d = slot->resolved_decl;
        if (!names_class_template(d) || slot->is_global_qualified || (head && !takes_type(*head, i))) return;
        for (auto cls = classes_.rbegin(); cls != classes_.rend(); ++cls) {
            if (*cls == d->ast_node) return;   // the class template itself
            Inherited in;
            find_base(**cls, *d, st_, in);
            if (!in.base) continue;
            if (!in.several) slot = deep_copy(*in.base);
            return;
        }
    }
};

}  // namespace

void name_inherited_classes(SymbolTable& st, Node& root) { Walk(st).visit(root); }
