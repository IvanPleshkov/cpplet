#include "semantics/validate_class_completeness.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    loc.tu_index = n.tu_index;
    return loc;
}

bool is_expression_unevaluated(NodeKind k) {
    return k == NodeKind::SizeofExpr || k == NodeKind::SizeofType || k == NodeKind::DecltypeExpr
        || k == NodeKind::NoexceptExpr || k == NodeKind::TypeidExpr || k == NodeKind::RequiresExpr
        || k == NodeKind::LambdaExpr;
}

// `R`, `O::R`, `R<long>`: the last component.
const Node* last_component(const Node* n) {
    if (n && n->kind == NodeKind::QualifiedName && !n->children.empty()) n = n->children.back().get();
    return n;
}

class Completeness {
public:
    Completeness(SymbolTable& st, Diagnostics& diag) : st_(st), diag_(diag) {}

    void declaration(const Node& n, Scope* scope, bool in_template) {
        if (n.kind == NodeKind::TemplateDecl)
            in_template = in_template || (!n.children.empty() && n.children[0] && !n.children[0]->children.empty());
        if (Scope* own = st_.scope_for(&n)) scope = own;
        if (n.kind == NodeKind::ClassDecl) {
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::ClassBody) return body(n, *c, scope, in_template);
        }
        for (const auto& c : n.children)
            if (c) declaration(*c, scope, in_template);
    }

private:
    struct Open {
        const Node* decl;    // ClassDecl
        const Scope* scope;
        bool in_template;
    };
    SymbolTable& st_;
    Diagnostics& diag_;
    std::vector<Open> open_;   // the classes around whose `}` is still to come, the outermost first

    void body(const Node& cls, const Node& body, Scope* scope, bool in_template) {
        if (Scope* own = st_.scope_for(&body)) scope = own;
        open_.push_back({&cls, scope, in_template});
        for (const auto& m : body.children)
            if (m) member(*m, scope, in_template);
        open_.pop_back();
    }

    void member(const Node& m, Scope* scope, bool in_template) {
        bool is_static = false, is_constexpr = false, is_inline = false;
        const Node* d = &m;
        if (m.kind == NodeKind::DeclModifierList) {
            for (const auto& c : m.children) {
                if (!c || c->kind != NodeKind::TokenKw) continue;
                is_static = is_static || c->keyword_id == KeywordId::Static;
                is_constexpr = is_constexpr || c->keyword_id == KeywordId::Constexpr || c->keyword_id == KeywordId::Constinit;
                is_inline = is_inline || c->keyword_id == KeywordId::Inline;
            }
            d = m.children.empty() ? nullptr : m.children.back().get();
            if (!d) return;
        }
        switch (d->kind) {
            case NodeKind::ClassDecl:
                declaration(*d, scope, in_template);
                return;
            case NodeKind::VarDecl: {
                const Node* const type = ast_helpers::child_at(*d, 0);
                const Node* const init = ast_helpers::child_at(*d, 2);
                if (type) constants_in(*type, scope);
                if (!is_static) break;   // a default member initializer
                if (type && (is_constexpr || is_inline)) object_of(*type, *d, scope);
                if (!init) return;
                // [class.static.data]/4; `static inline const` may be initialized when the program runs.
                if (is_constexpr || (type && type->kind == NodeKind::QualifiedType && !is_inline)) constant(*init, scope);
                objects_in(*init, scope);
                return;
            }
            case NodeKind::BitFieldDecl:
                if (const Node* width = ast_helpers::child_at(*d, 2)) constant(*width, scope);
                break;
            case NodeKind::EnumDecl:
                for (const auto& e : d->children)
                    if (e && e->kind == NodeKind::Enumerator && e->children.size() > 1 && e->children[1]) {
                        constant(*e->children[1], scope);
                        objects_in(*e->children[1], scope);
                    }
                return;
            case NodeKind::StaticAssertDecl:
                if (const Node* condition = ast_helpers::child_at(*d, 0)) {
                    constant(*condition, scope);
                    objects_in(*condition, scope);
                }
                return;
            case NodeKind::TypedefDecl:
            case NodeKind::UsingAliasDecl:
                constants_in(*d, scope);
                return;
            default:
                break;
        }
        // A function, a default member initializer: the classes around are complete there.
        std::vector<Open> around;
        around.swap(open_);
        declaration(*d, scope, in_template);
        around.swap(open_);
    }

    // What of the type `t` has to be constant: an array bound, a template argument.
    void constants_in(const Node& t, Scope* scope) {
        if (is_expression_unevaluated(t.kind)) return;
        for (std::size_t i = 0; i < t.children.size(); ++i) {
            if (!t.children[i]) continue;
            if (ast_helpers::requires_constant(t, i) && t.kind != NodeKind::TemplateArgList) {
                constant(*t.children[i], scope);
                objects_in(*t.children[i], scope);
            } else if (t.kind == NodeKind::TemplateArgList && t.children[i]->kind == NodeKind::CallExpr) {
                constant(*t.children[i], scope);
            } else {
                constants_in(*t.children[i], scope);
            }
        }
    }

    LookupResult find(const Node& name, Scope* scope) const {
        LookupRequest req;
        if (name.kind == NodeKind::QualifiedName) {
            for (const auto& c : name.children) {
                if (!c || c->kind != NodeKind::NameRef || c->text.empty()) return {};
                req.path.push_back(c->text);
            }
        } else {
            const Node* const id = name.kind == NodeKind::TemplateId ? ast_helpers::child_at(name, 0) : &name;
            if (!id || id->kind != NodeKind::NameRef || id->text.empty()) return {};
            req.path.push_back(id->text);
        }
        req.from_scope = scope;
        return lookup_declared_before(st_, req, name.tu_order);
    }

    // The class around that `name` names, not complete yet.
    const Open* open_class(const Node* name, Scope* scope) const {
        name = ast_helpers::peel_cv(name);
        if (!name || (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName
                      && name->kind != NodeKind::TemplateId)) return nullptr;
        const LookupResult found = find(*name, scope);
        if (found.is_ambiguous || found.candidates.size() != 1 || !found.candidates[0]) return nullptr;
        for (const Open& c : open_)
            if (found.candidates[0]->ast_node == c.decl) return &c;
        return nullptr;
    }

    // Declared by one of the classes around, or by a class in one of them.
    bool is_member_of_open_class(const Declaration& d) const {
        for (const Scope* s = d.owning_scope; s && s->kind == ScopeKind::Class; s = s->parent)
            for (const Open& c : open_)
                if (c.scope == s) return !c.in_template;
        return false;
    }

    // A constant expression: is there a call in what of `e` is evaluated for certain?
    void constant(const Node& e, Scope* scope) {
        if (is_expression_unevaluated(e.kind)) return;
        if (e.kind == NodeKind::CallExpr)
            if (const Node* callee = ast_helpers::child_at(e, 0)) {
                const LookupResult found = find(*callee, scope);
                bool all = !found.is_ambiguous && found.found_any();
                for (const Declaration* d : found.candidates)
                    all = all && d && d->kind == DeclKind::Function && is_member_of_open_class(*d);
                if (all) {
                    diag_.error(loc_of(e), "a call of '" + std::string(found.candidates[0]->name)
                        + "' is not a constant expression here: the bodies of member functions are read behind the '}' of the class");
                    return;
                }
            }
        const bool logical = e.kind == NodeKind::BinaryOp
            && (e.punct_id == PunctuatorId::LogicalAnd || e.punct_id == PunctuatorId::LogicalOr);
        const std::size_t certain = logical || e.kind == NodeKind::TernaryExpr ? 1 : e.children.size();
        for (std::size_t i = 0; i < certain && i < e.children.size(); ++i)
            if (e.children[i]) constant(*e.children[i], scope);
    }

    // An object of a class around, or the size of one.
    void objects_in(const Node& e, Scope* scope) {
        if (e.kind == NodeKind::QualifiedName && !e.children.empty()) return members_of(e, scope);
        const bool size = e.kind == NodeKind::SizeofExpr || e.kind == NodeKind::SizeofType;
        if (is_expression_unevaluated(e.kind) && !size) return;
        if (size || e.kind == NodeKind::NewExpr || e.kind == NodeKind::CallExpr) {
            const Node* type = ast_helpers::child_at(e, 0);
            while (type && type->kind == NodeKind::ArrayType) type = ast_helpers::child_at(*type, 0);
            if (const Open* c = open_class(type, scope); c && !c->in_template) {
                incomplete(e, *type);
                return;
            }
            if (size) return;
        }
        for (const auto& c : e.children)
            if (c) objects_in(*c, scope);
    }

    // `R<long>::a` in the class template `R`.
    void members_of(const Node& name, Scope* scope) {
        const Node* const first = name.children[0].get();
        if (!first || first->kind != NodeKind::TemplateId) return;
        const Open* const c = open_class(first, scope);
        const Node* const args = ast_helpers::child_at(*first, 1);
        if (!c || !c->in_template || !args || args->children.empty() || is_specialized(*c)) return;
        const auto written_out = [](const NodePtr& a) {
            return a && (a->kind == NodeKind::BuiltinType || a->kind == NodeKind::IntegerLit
                         || a->kind == NodeKind::BoolLit || a->kind == NodeKind::CharLit);
        };
        if (std::all_of(args->children.begin(), args->children.end(), written_out)) incomplete(name, *first);
    }

    // Is there a specialization `template <> struct R<…>`, partial or explicit?
    static bool is_specialized(const Open& c) {
        const Node* const name = ast_helpers::child_at(*c.decl, 0);
        if (!name || name->kind != NodeKind::NameRef || !c.scope || !c.scope->parent) return true;
        const Scope* around = c.scope->parent;
        while (around->parent && around->kind == ScopeKind::TemplateParams) around = around->parent;
        for (const auto& [key, declared] : around->by_name)
            for (const Declaration* d : declared) {
                const Node* const other = d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
                    ? ast_helpers::child_at(*d->ast_node, 0) : nullptr;
                const Node* const of = other && other->kind == NodeKind::TemplateId ? ast_helpers::child_at(*other, 0) : nullptr;
                if (of && of->text == name->text) return true;
            }
        return false;
    }

    // `static constexpr R r{3};` in `R`.
    void object_of(const Node& type, const Node& at, Scope* scope) {
        const Node* t = &type;
        while (t && t->kind == NodeKind::ArrayType) t = ast_helpers::child_at(*t, 0);
        if (const Open* c = open_class(t, scope); c && !c->in_template) incomplete(at, *ast_helpers::peel_cv(t));
    }

    void incomplete(const Node& at, const Node& type) {
        const Node* name = last_component(&type);
        if (name && name->kind == NodeKind::TemplateId) name = ast_helpers::child_at(*name, 0);
        diag_.error(loc_of(at), "'" + std::string(name ? name->text : std::string_view())
            + "' is not complete here: its '}' is still to come");
    }
};

}  // namespace

void validate_class_completeness(SymbolTable& st, Diagnostics& diag, const Node& root) {
    Completeness(st, diag).declaration(root, &st.root(), false);
}
