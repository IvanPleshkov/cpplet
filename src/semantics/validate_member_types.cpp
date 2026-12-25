#include "semantics/validate_member_types.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>

namespace {

using ast_helpers::child_at;
using ast_helpers::peel_cv;

class MemberTypes {
public:
    MemberTypes(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag)
        : st_(st), registry_(registry), diag_(diag) {}

    // Code outside of templates.
    void read(const Node& n, const Scope* s) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr) return;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        if (n.kind == NodeKind::ClassDecl) read_.insert(&n);
        declaration(n, s);
        parameters(n, s, /*by_value=*/n.kind == NodeKind::FuncDef);
        if (n.kind == NodeKind::TemplateId) arguments(n, s);
        if (n.kind == NodeKind::SizeofExpr || n.kind == NodeKind::NewExpr || n.kind == NodeKind::NamedCast)
            if (const Node* const of = child_at(n, 0)) {
                name(*of, n.kind == NodeKind::SizeofExpr ? MemberWanted::Any : MemberWanted::Type, s);
                complete(of, s);
            }
        // `C<int>::m` needs the class.
        if (n.kind == NodeKind::QualifiedName) complete(child_at(n, 0), s);
        for (const NodePtr& c : n.children)
            if (c) read(*c, s);
    }

private:
    SymbolTable& st_;
    const InstanceRegistry& registry_;
    Diagnostics& diag_;
    std::unordered_set<const Node*> read_;   // the classes

    void parameters(const Node& n, const Scope* s, bool by_value) {
        for (const NodePtr& part : n.children) {
            if (!part || part->kind != NodeKind::ParamList) continue;
            for (const NodePtr& p : part->children) {
                if (!p) continue;
                declaration(*p, s);
                if (by_value) complete(child_at(*p, 0), s);
            }
        }
    }

    // An argument may be a value; that the class has no such member is wrong for both.
    void arguments(const Node& id, const Scope* s) {
        if (const Node* const list = child_at(id, 1))
            for (const NodePtr& a : list->children) {
                if (!a) continue;
                if (is_name(*a)) name(*a, MemberWanted::Any, s);
                else type(a.get(), s);
            }
    }

    // The types that the declaration `n` itself writes.
    void declaration(const Node& n, const Scope* s) {
        switch (n.kind) {
        case NodeKind::UsingAliasDecl:
            type(child_at(n, 1), s);
            break;
        case NodeKind::TypedefDecl: case NodeKind::ParamDecl:
            type(child_at(n, 0), s);
            break;
        case NodeKind::VarDecl: case NodeKind::BaseSpec:
            type(child_at(n, 0), s);
            complete(child_at(n, 0), s);
            break;
        case NodeKind::FuncDecl: case NodeKind::FuncDef:
            type(child_at(n, 0), s);
            break;
        default:
            break;
        }
    }

    void type(const Node* t, const Scope* s) {
        while (t && (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::PointerType
                     || t->kind == NodeKind::ReferenceType || t->kind == NodeKind::ArrayType)) t = child_at(*t, 0);
        if (!t) return;
        name(*t, MemberWanted::Type, s);
        if (t->kind == NodeKind::TemplateId) arguments(*t, s);
        if (t->kind == NodeKind::QualifiedName)
            for (const NodePtr& c : t->children)
                if (c && c->kind == NodeKind::TemplateId) arguments(*c, s);
    }

    // `C::m`, or `C::m<int>`, a template-id with a qualified head.
    static bool is_name(const Node& n) {
        const Node* const head = n.kind == NodeKind::TemplateId ? child_at(n, 0) : &n;
        return head && head->kind == NodeKind::QualifiedName && head->children.size() >= 2;
    }

    void name(const Node& written, MemberWanted wanted, const Scope* s) {
        if (!is_name(written) || tree_has_dependent_name_ref(written)
            || member_named(written, wanted, st_, s, nullptr, /*make_classes=*/false) != MemberAnswer::No) return;
        const NodePtr copy = deep_copy(written.kind == NodeKind::TemplateId ? *written.children[0] : written);
        if (written.kind == NodeKind::TemplateId) {
            const NodePtr id = deep_copy(written);
            id->children[0] = std::move(copy->children.back());
            copy->children.back() = deep_copy(*id);
        }
        const Node& q = *copy;
        // Which of the components is the first that names nothing?
        auto path = std::make_unique<Node>();
        path->kind = NodeKind::QualifiedName;
        path->children.push_back(deep_copy(*q.children[0]));
        for (std::size_t i = 1; i < q.children.size(); ++i) {
            const Node& leaf = *q.children[i];
            const NodePtr around = path->children.size() == 1 ? deep_copy(*path->children[0]) : deep_copy(*path);
            path->children.push_back(deep_copy(leaf));
            const bool last = i + 1 == q.children.size();
            if (!last && member_named(*path, MemberWanted::Type, st_, s, nullptr, false) != MemberAnswer::No) continue;
            if (!is_defined(*around, s)) return;
            DiagnosticLocation loc;
            loc.line = static_cast<std::uint32_t>(leaf.start_loc.line);
            loc.column = static_cast<std::uint32_t>(leaf.start_loc.column);
            loc.tu_index = leaf.tu_index;
            if (diag_.has_error_at(loc)) return;
            std::string in, what;
            if (!canonical::spell(*around, in, st_.target_info())) in = "the class before it";
            else in = "'" + in + "'";
            const Node& id = leaf.kind == NodeKind::TemplateId && !leaf.children.empty() ? *leaf.children[0] : leaf;
            what = "'" + std::string(id.text) + "'";
            const bool other = member_named(*path, MemberWanted::Any, st_, s, nullptr, false) == MemberAnswer::Yes;
            diag_.error(loc, other ? what + " in " + in + " is not a type"
                                   : (wanted == MemberWanted::Any && last ? "no member named " : "no type named ")
                                         + what + " in " + in);
            return;
        }
    }

    // Of a class that is only declared, `template <class T> struct Bad;`, others speak.
    bool is_defined(const Node& t, const Scope* s) const {
        const Declaration* const cls = class_instance_for_type(t, st_, s, &registry_);
        return !cls || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
            || std::any_of(cls->ast_node->children.begin(), cls->ast_node->children.end(),
                           [](const NodePtr& c) { return c && c->kind == NodeKind::ClassBody; });
    }

    // An object of the type `t` is made: the members of its class are declared.
    void complete(const Node* t, const Scope* s) {
        for (t = peel_cv(t); t && t->kind == NodeKind::ArrayType;) t = peel_cv(child_at(*t, 0));
        if (!t || (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName && t->kind != NodeKind::TemplateId)
            || tree_has_dependent_name_ref(*t)) return;
        const Declaration* const cls = class_instance_for_type(*t, st_, s, &registry_);
        // `Str<int>` with `typename T::m` in it was not made, and nothing said so.
        std::string key;
        const Instance* const refused = !cls || cls->is_template || cls->template_decl_node
            ? (canonical::spell(*t, key, st_.target_info()) ? registry_.find(key) : nullptr) : nullptr;
        if (refused && refused->pruned && refused->tree && refused->tree->kind == NodeKind::ClassDecl) {
            if (read_.insert(refused->tree.get()).second) members(*refused->tree, s);
            return;
        }
        if (!cls || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl || cls->is_template
            || cls->template_decl_node || !read_.insert(cls->ast_node).second) return;
        const Scope* const own = st_.scope_for(cls->ast_node);
        members(*cls->ast_node, own ? own : s);
    }

    void members(const Node& n, const Scope* s) {
        for (const NodePtr& c : n.children) {
            if (!c) continue;
            if (c->kind == NodeKind::ClassBody || c->kind == NodeKind::BaseSpecList || c->kind == NodeKind::DeclModifierList) {
                members(*c, s);
                continue;
            }
            declaration(*c, s);
            parameters(*c, s, /*by_value=*/false);
        }
    }
};

}  // namespace

void validate_member_types(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag, const Node& root) {
    if (diag.has_errors()) return;
    MemberTypes(st, registry, diag).read(root, &st.root());
}
