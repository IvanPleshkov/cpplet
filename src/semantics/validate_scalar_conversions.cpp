#include "semantics/validate_scalar_conversions.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/builtin_kinds.h"
#include "semantics/canonical_name.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_member_access.h"

#include <cstdint>
#include <string>

namespace {

using ast_helpers::child_at;
using ast_helpers::peel_cv;

class ScalarConversions {
public:
    ScalarConversions(SymbolTable& st, Diagnostics& diag) : st_(st), diag_(diag) {}

    // `returned`: what the function around `n` returns, null where that is not written.
    void read(const Node& n, const Scope* s, const Node* returned) {
        if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::ConceptDecl
            || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::DecltypeExpr) return;
        // The body of a lambda is read where it is written; the class may be one of an instance.
        if (n.kind == NodeKind::ClassDecl && is_closure_class_decl(n)) return;
        if (const Scope* const own = st_.scope_for(&n)) s = own;
        switch (n.kind) {
        case NodeKind::VarDecl: case NodeKind::ParamDecl:
            initialise(child_at(n, 0), child_at(n, 2), s, /*copy=*/true);
            break;
        case NodeKind::NewExpr: {
            const std::size_t at = n.is_pack ? 1 : 0;   // behind the arguments of a placement
            const Node* const type = child_at(n, at);
            if (type && n.children.size() == at + 2) initialise(type, child_at(n, at + 1), s, /*copy=*/false);
            if (type && type->kind == NodeKind::ArrayType) index(child_at(*type, 1), s);
            break;
        }
        case NodeKind::SubscriptExpr:
            // `a[i]` and `i[a]`; an operator of a class takes what it declares.
            if (n.children.size() == 2 && !n.resolved_decl) {
                if (is_array_or_pointer(child_at(n, 0), s)) index(child_at(n, 1), s);
                else if (is_array_or_pointer(child_at(n, 1), s)) index(child_at(n, 0), s);
            }
            break;
        case NodeKind::IfStmt: case NodeKind::WhileStmt: case NodeKind::TernaryExpr:
            condition(child_at(n, 0), s);
            break;
        case NodeKind::CallExpr:
            if (n.children.size() != 2) break;
            initialise(child_at(n, 0), child_at(n, 1), s, /*copy=*/false, /*cast=*/true);
            arguments(n, s);
            break;
        case NodeKind::NamedCast:
            if (n.keyword_id != KeywordId::StaticCast) break;
            [[fallthrough]];
        case NodeKind::CastExpr:
            initialise(child_at(n, 0), child_at(n, 1), s, /*copy=*/false, /*cast=*/true);
            break;
        case NodeKind::BinaryOp:
            if (n.punct_id == PunctuatorId::Assign && !n.resolved_decl)
                if (const NodePtr to = child_at(n, 0) ? probed_operand_type(*child_at(n, 0), st_, s) : nullptr)
                    initialise(unwrap(*to), child_at(n, 1), s, /*copy=*/true);
            break;
        case NodeKind::MemInit:
            if (const Node* const member = child_at(n, 0); member && member->resolved_decl
                && member->resolved_decl->kind == DeclKind::Variable && member->resolved_decl->ast_node
                && member->resolved_decl->ast_node->kind == NodeKind::VarDecl)
                initialise(child_at(*member->resolved_decl->ast_node, 0), child_at(n, 1), s, /*copy=*/false);
            break;
        case NodeKind::ReturnStmt:
            if (returned) initialise(returned, child_at(n, 0), s, /*copy=*/true, /*cast=*/false, nullptr, /*moves=*/true);
            break;
        case NodeKind::FuncDef:
            returned = child_at(n, 0);
            break;
        case NodeKind::LambdaExpr:
            returned = n.children.size() >= 2 ? n.children[n.children.size() - 2].get() : nullptr;
            break;
        case NodeKind::CtorDef: case NodeKind::DtorDef:
            returned = nullptr;
            break;
        default:
            break;
        }
        for (const NodePtr& c : n.children)
            if (c) read(*c, s, returned);
    }

private:
    SymbolTable& st_;
    Diagnostics& diag_;

    // An object of a class as an index or as a bound converts to an integer, and as a condition to `bool`.
    void index(const Node* e, const Scope* s) {
        if (e) initialise(semantics::int_kind_type_node(st_.target_info().ptrdiff_type, *e).get(), e, s, /*copy=*/true,
                          /*cast=*/true);
    }

    void condition(const Node* e, const Scope* s) {
        if (!e || e->kind == NodeKind::VarDecl || e->kind == NodeKind::DeclModifierList) return;   // `if (int n = f())`
        initialise(semantics::int_kind_type_node(target::IntKind::Bool, *e).get(), e, s, /*copy=*/false, /*cast=*/true);
    }

    bool is_array_or_pointer(const Node* e, const Scope* s) const {
        const NodePtr type = e ? probed_operand_type(*e, st_, s) : nullptr;
        const Node* const bare = type ? unwrap(*type) : nullptr;
        return bare && (bare->kind == NodeKind::ArrayType || bare->kind == NodeKind::PointerType);
    }

    // The parameters of the function that a call was resolved to.
    void arguments(const Node& call, const Scope* s) {
        const Declaration* const f = call.resolved_decl;
        const Node* const args = child_at(call, 1);
        if (!f || f->kind != DeclKind::Function || f->is_template || !f->ast_node || !args
            || args->kind != NodeKind::ArgList || ast_helpers::has_explicit_object_parameter(*f->ast_node)) return;
        const Node* params = nullptr;
        for (const NodePtr& c : f->ast_node->children)
            if (c && c->kind == NodeKind::ParamList) params = c.get();
        const Scope* const written_in = f->introduced_scope ? f->introduced_scope : f->owning_scope;
        for (std::size_t i = 0; params && i < params->children.size() && i < args->children.size(); ++i) {
            const Node* const p = params->children[i].get();
            const Node* const a = args->children[i].get();
            if (!p || !a || p->kind != NodeKind::ParamDecl || p->is_pack || a->is_pack
                || a->kind == NodeKind::PackExpansion) return;
            initialise(child_at(*p, 0), a, s, /*copy=*/true, /*cast=*/false, written_in);
        }
    }

    bool is_scalar(const Node* type, const Scope* s) const {
        for (int hops = 0; type && hops < 16; ++hops) {
            type = peel_cv(type);
            if (!type || type->kind == NodeKind::ReferenceType || tree_has_dependent_name_ref(*type)) return false;
            if (type->kind == NodeKind::PointerType || type->kind == NodeKind::MemberPointerType) return true;
            if (enumeration(*type, s)) return true;
            if (type->kind == NodeKind::BuiltinType)
                return type->keyword_id != KeywordId::Void && type->keyword_id != KeywordId::Auto;
            const Node* const named = peel_type_alias_chain(type, st_, s, st_.instance_registry());
            if (named == type) return false;
            type = named;
        }
        return false;
    }

    // `written_in`: where `type` is written, null for `s`. `moves`: `return x;` takes an object with a name
    // as an rvalue ([expr.prim.id.unqual]/4).
    void initialise(const Node* type, const Node* from, const Scope* s, bool copy, bool cast = false,
                    const Scope* written_in = nullptr, bool moves = false) {
        if (!type || !from || !is_scalar(type, written_in ? written_in : s)
            || type_awaits_arguments(*type, st_, written_in ? written_in : s)) return;
        // `long n(m);`, `long n{m};`, `new long(m)`
        bool braced = false;
        while (from->kind == NodeKind::ArgList || from->kind == NodeKind::InitList
               || from->kind == NodeKind::ParenExpr || from->kind == NodeKind::ParenGroup) {
            if (from->children.size() != 1 || !from->children[0]) return;
            braced = braced || from->kind == NodeKind::InitList;
            from = from->children[0].get();
            copy = false;
        }
        const Node* const bare_type = peel_cv(type);
        if (from->kind == NodeKind::StringLit && from->ud_suffix.empty() && !cast
            && bare_type->kind == NodeKind::BuiltinType && bare_type->keyword_id != KeywordId::Bool)
            return report(*from, "a string literal", *type);
        const NodePtr of = probed_operand_type(*from, st_, s);
        const Node* const bare = of ? unwrap(*of) : nullptr;
        if (!bare || tree_has_dependent_name_ref(*bare) || type_awaits_arguments(*bare, st_, s)) return;
        const Declaration* const cls = class_instance_for_type(*bare, st_, s, st_.instance_registry());
        const bool object = cls && cls->ast_node && cls->ast_node->kind != NodeKind::EnumDecl;
        // A closure's conversion to a pointer to a function is no declared member.
        if (object && (cls->kind != DeclKind::Type || cls->is_template || cls->template_decl_node
                       || cls->ast_node->kind != NodeKind::ClassDecl || is_closure_class_decl(*cls->ast_node))) return;
        if (!object) {
            // `(int)x` can do more than initialise; `bool b(nullptr);` is direct-initialization.
            if (cast || (!copy && bare_type->kind == NodeKind::BuiltinType
                         && bare_type->keyword_id == KeywordId::Bool)) return;
            if (!is_read(*bare, s) || converts_unread(*bare, *type, *from, s, written_in ? written_in : s)) return;
            // `E e{1};` names a value of an enumeration with a fixed underlying type ([dcl.init.list]/3.8).
            if (braced && may_be_enumeration(*type, written_in ? written_in : s)) return;
        }
        bool undecided = false;
        if (can_construct_type(*type, {of.get()}, st_, written_in ? written_in : s, false, false, copy, &undecided)
            || undecided) return;
        if (moves && object && from->kind == NodeKind::NameRef && of->kind == NodeKind::ReferenceType) {
            of->punct_id = PunctuatorId::LogicalAnd;
            if (can_construct_type(*type, {of.get()}, st_, s, false, false, copy, &undecided) || undecided) return;
        }
        // Not read: a conversion function that is a template, and `float` as a `_Float32`.
        if (object && (class_may_convert_by_template(*cls, st_) || is_extended_float(*bare_type))) return;
        // The judge asks from outside of the class; a member or a friend may use what is private.
        if (object && !context_is_unprivileged(*cls, s)
            && !class_provably_has_no_conversion_function(*cls, st_)) return;
        report(*from, spelling(*bare), *type);
    }

    void report(const Node& at, const std::string& from, const Node& to) {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        loc.tu_index = at.tu_index;
        if (diag_.has_error_at(loc)) return;
        diag_.error(loc, "no viable conversion from " + from + " to " + spelling(to));
    }

    // Is it known what `type`, which names no class, is? A name behind which nothing was found, like the
    // `reference` of a class that has none, says that the type was not read, and nothing about a conversion.
    bool is_read(const Node& type, const Scope* s) const {
        const Node* const named = scalar_type(type, s);
        if (!named) return false;
        return named->kind == NodeKind::BuiltinType || named->kind == NodeKind::PointerType
            || named->kind == NodeKind::MemberPointerType || named->kind == NodeKind::ArrayType
            || named->kind == NodeKind::FunctionType || enumeration(*named, s);
    }

    // Conversions between scalars that others judge, or where the type inferred for `at` may be another.
    bool converts_unread(const Node& from, const Node& to, const Node& at, const Scope* s, const Scope* to_scope) const {
        const Node* const target = scalar_type(to, to_scope);
        const Node* const source = scalar_type(from, s);
        if (!target || !source) return false;
        if (spelling(*source) == spelling(*target)) return true;   // one type, though a name may not be found from `s`
        const auto to_function = [&](const Node& p) {
            const Node* const pointee = p.children.empty() || !p.children[0] ? nullptr
                : peel_cv(peel_type_alias_chain(p.children[0].get(), st_, &p == target ? to_scope : s,
                                                st_.instance_registry()));
            return pointee && pointee->kind == NodeKind::FunctionType;
        };
        if (target->kind == NodeKind::PointerType) {
            // Two pointers to objects are the business of validate_pointer_init.
            if (source->kind == NodeKind::PointerType) return to_function(*source) == to_function(*target);
            // `&S::f` may be one of several, a static one among them.
            return at.kind == NodeKind::UnaryOp && to_function(*target);
        }
        if (const Node* const e = enumeration(*source, s)) {
            const Node* const other = enumeration(*target, to_scope);
            // The body of a lambda is moved into its class, and an enumeration declared there is named from two places.
            if (other && other->tu_index == e->tu_index && other->start_loc.line == e->start_loc.line
                && other->start_loc.column == e->start_loc.column) return true;
            return !other && e->keyword_id != KeywordId::Class && e->keyword_id != KeywordId::Struct
                               && target->kind == NodeKind::BuiltinType;
        }
        return false;
    }

    const Node* scalar_type(const Node& type, const Scope* s) const {
        const Node* const bare = unwrap(type);
        return bare ? peel_cv(peel_type_alias_chain(bare, st_, s, st_.instance_registry())) : nullptr;
    }

    // Its declaration, null for another type.
    const Node* enumeration(const Node& type, const Scope* s) const {
        const Declaration* const named = type.kind == NodeKind::BuiltinType || type.kind == NodeKind::PointerType
                || type.kind == NodeKind::MemberPointerType || type.kind == NodeKind::FunctionType
            ? nullptr : class_decl_for_type(type, st_, s, st_.instance_registry());
        return named && named->ast_node && named->ast_node->kind == NodeKind::EnumDecl ? named->ast_node : nullptr;
    }

    static bool is_extended_float(const Node& type) {
        return type.kind == NodeKind::BuiltinType && type.keyword_id >= KeywordId::Float16
            && type.keyword_id <= KeywordId::BFloat16;
    }

    bool may_be_enumeration(const Node& type, const Scope* s) const {
        const Node* const bare = scalar_type(type, s);
        return bare && enumeration(*bare, s);
    }

    std::string spelling(const Node& type) const {
        std::string text;
        return canonical::spell(type, text, st_.target_info()) ? "'" + text + "'" : "this type";
    }

    static const Node* unwrap(const Node& type) {
        const Node* t = &type;
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)) t = child_at(*t, 0);
        return t;
    }
};

}  // namespace

void validate_scalar_conversions(SymbolTable& st, Diagnostics& diag, const Node& root) {
    if (diag.has_errors()) return;
    ScalarConversions(st, diag).read(root, &st.root(), nullptr);
}
