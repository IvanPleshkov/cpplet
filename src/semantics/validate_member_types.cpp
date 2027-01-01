#include "semantics/validate_member_types.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/aggregate.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using ast_helpers::child_at;
using ast_helpers::peel_cv;

// `C::m`, or `C::m<int>`, a template-id with a qualified head.
bool is_name(const Node& n) {
    const Node* const head = n.kind == NodeKind::TemplateId ? child_at(n, 0) : &n;
    return head && head->kind == NodeKind::QualifiedName && head->children.size() >= 2;
}

// Of a class that is only declared, `template <class T> struct Bad;`, others speak.
bool is_defined(const Node& t, SymbolTable& st, const Scope* s, const InstanceRegistry& registry) {
    const Declaration* const cls = class_instance_for_type(t, st, s, &registry);
    return !cls || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl
        || std::any_of(cls->ast_node->children.begin(), cls->ast_node->children.end(),
                       [](const NodePtr& c) { return c && c->kind == NodeKind::ClassBody; });
}

class MemberTypes {
public:
    MemberTypes(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag)
        : st_(st), registry_(registry), diag_(diag) {}

    // Code outside of templates.
    void read(const Node& n, const Scope* s) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr) return;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        if (n.kind == NodeKind::ClassDecl) {
            read_.insert(&n);
            subobjects(n, s);
        }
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
    std::unordered_set<const Node*> laid_out_;   // those whose bases and members are looked at
    std::vector<const Node*> open_;              // the ones being looked at, the innermost last

    static DiagnosticLocation loc_of(const Node& n) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(n.start_loc.line);
        loc.column = static_cast<std::uint32_t>(n.start_loc.column);
        loc.tu_index = n.tu_index;
        return loc;
    }

    void incomplete(const Node& type, const std::string& why) {
        const DiagnosticLocation loc = loc_of(type);
        std::string name;
        if (canonical::spell(type, name, st_.target_info())) name = " '" + name + "'";
        if (!diag_.has_error_at(loc)) diag_.error(loc, "a base or a member has the incomplete type" + name + why);
    }

    // A base and a non-static member are objects of a complete type ([class.derived.general]/2, [class.mem.general]/18):
    // not of the class they are in, nor of one that is in it, nor of one that is only declared.
    void subobjects(const Node& cls, const Scope* s) {
        if (!laid_out_.insert(&cls).second) return;
        open_.push_back(&cls);
        for (const NodePtr& part : cls.children) {
            if (!part) continue;
            if (part->kind == NodeKind::BaseSpec) subobject(child_at(*part, 0), s);
            if (part->kind != NodeKind::BaseSpecList && part->kind != NodeKind::ClassBody) continue;
            for (const NodePtr& c : part->children) {
                const Node* member = c.get();
                bool is_static = false;
                if (member && member->kind == NodeKind::DeclModifierList) {
                    for (const NodePtr& m : member->children)
                        is_static |= m && m->kind == NodeKind::TokenKw
                            && (m->keyword_id == KeywordId::Static || m->keyword_id == KeywordId::Friend || m->keyword_id == KeywordId::Extern);
                    member = member->children.empty() ? nullptr : member->children.back().get();
                }
                if (member && !is_static && (member->kind == NodeKind::BaseSpec || member->kind == NodeKind::VarDecl))
                    subobject(child_at(*member, 0), s);
            }
        }
        open_.pop_back();
    }

    void subobject(const Node* t, const Scope* s) {
        for (t = peel_cv(t); t && t->kind == NodeKind::ArrayType;) t = peel_cv(child_at(*t, 0));
        if (!t || (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName && t->kind != NodeKind::TemplateId)
            || tree_has_dependent_name_ref(*t)) return;
        if (ambiguous_class_specialization(t, st_, s)) {
            if (const DiagnosticLocation at = loc_of(*t); !diag_.has_error_at(at)) diag_.error(at, kAmbiguousSpecialization);
            return;
        }
        const Declaration* const cls = class_instance_for_type(*t, st_, s, &registry_);
        if (!cls || !cls->ast_node) return;
        if (std::find(open_.begin(), open_.end(), cls->ast_node) != open_.end())
            return incomplete(*t, open_.back() == cls->ast_node ? ", that of the class it is in" : ", a class that contains it");
        if (cls->ast_node->kind == NodeKind::ClassDecl && !cls->is_template && !cls->template_decl_node) {
            const Scope* const own = st_.scope_for(cls->ast_node);
            if (semantics::class_body_of(cls)) return subobjects(*cls->ast_node, own ? own : s);
            incomplete(*t, ", which is only declared");
            return;
        }
        // `template <class T> struct pick;` and `struct ms : pick<T>`, where no instance is made.
        if (t->kind != NodeKind::TemplateId || semantics::class_body_of(cls)) return;
        const SpecMatch match = select_specialization_for_template_id(st_, *cls, *t);
        if (!match.spec && !match.undecided && !match.constraint_undecided && !match.needs_enclosing && !match.ambiguous)
            incomplete(*t, ", which is only declared");
    }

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
        if (t->kind == NodeKind::TemplateId) constrained(*t, s);
        if (t->kind == NodeKind::QualifiedName)
            for (const NodePtr& c : t->children)
                if (c && c->kind == NodeKind::TemplateId) constrained(*c, s);
    }

    // The template-id `id` of a type and what is in it ([temp.names]/8).
    void constrained(const Node& id, const Scope* s) {
        if (class_constraints_fail(id, st_, s) && !diag_.has_error_at(loc_of(id))) diag_.error(loc_of(id), constraints_not_satisfied(id, st_));
        arguments(id, s);
    }

    void name(const Node& written, MemberWanted wanted, const Scope* s) {
        if (auto missing = missing_member(written, wanted, st_, s, registry_); missing && !diag_.has_error_at(missing->at))
            diag_.error(missing->at, std::move(missing->message));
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
            if (!read_.insert(refused->tree.get()).second) return;
            subobjects(*refused->tree, s);
            members(*refused->tree, s);
            return;
        }
        if (!cls || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl || cls->is_template
            || cls->template_decl_node || !read_.insert(cls->ast_node).second) return;
        const Scope* const own = st_.scope_for(cls->ast_node);
        subobjects(*cls->ast_node, own ? own : s);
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

std::optional<MissingMember> missing_member(const Node& written, MemberWanted wanted, SymbolTable& st, const Scope* s,
                                            const InstanceRegistry& registry) {
    // `B::operator=(o)` may name the implicit one ([class.copy.assign]/2), and `B::operator==(o)` the
    // one that comes with a defaulted `<=>` ([class.compare.default]/5).
    const std::string_view leaf_name = ast_helpers::member_function_name(written).leaf->text;
    if (leaf_name == "operator=" || leaf_name == "operator==") return std::nullopt;
    if (!is_name(written) || tree_has_dependent_name_ref(written)
        || member_named(written, wanted, st, s, nullptr, /*make_classes=*/false) != MemberAnswer::No) return std::nullopt;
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
        if (!last && member_named(*path, MemberWanted::Type, st, s, nullptr, false) != MemberAnswer::No) continue;
        if (!is_defined(*around, st, s, registry)) return std::nullopt;
        MissingMember missing;
        missing.at.line = static_cast<std::uint32_t>(leaf.start_loc.line);
        missing.at.column = static_cast<std::uint32_t>(leaf.start_loc.column);
        missing.at.tu_index = leaf.tu_index;
        std::string in;
        if (!canonical::spell(*around, in, st.target_info())) in = "the class before it";
        else in = "'" + in + "'";
        const Node& id = leaf.kind == NodeKind::TemplateId && !leaf.children.empty() ? *leaf.children[0] : leaf;
        const std::string what = "'" + std::string(id.text) + "'";
        const bool other = member_named(*path, MemberWanted::Any, st, s, nullptr, false) == MemberAnswer::Yes;
        missing.message = other ? what + " in " + in + " is not a type"
                                : (wanted == MemberWanted::Any && last ? "no member named " : "no type named ")
                                      + what + " in " + in;
        return missing;
    }
    return std::nullopt;
}

void validate_member_types(SymbolTable& st, const InstanceRegistry& registry, Diagnostics& diag, const Node& root) {
    if (diag.has_errors()) return;
    MemberTypes(st, registry, diag).read(root, &st.root());
}
