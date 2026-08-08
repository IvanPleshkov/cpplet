#include "semantics/validate_const_correctness.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

bool is_assignment(const Node& n) {
    if (n.kind != NodeKind::BinaryOp) return false;
    switch (n.punct_id) {
        case PunctuatorId::Assign:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign:
            return true;
        default:
            return false;
    }
}

bool is_inc_dec(const Node& n) {
    if (n.kind != NodeKind::UnaryOp && n.kind != NodeKind::PostfixUnaryOp) {
        return false;
    }
    return n.punct_id == PunctuatorId::PlusPlus
           || n.punct_id == PunctuatorId::MinusMinus;
}

// `const` written on the entity itself, not on what it points to:
// `const int`, `const int&` and `int* const` all qualify; `const int*`
// qualifies the pointee, so the pointer stays mutable. A `constexpr`
// slot carries no `QualifiedType` wrapper at all and is therefore
// invisible here — deliberately, since that keeps the pass to the one
// spelling it can read exactly.
bool declared_const(const Node* type) {
    if (type && type->kind == NodeKind::ReferenceType) {
        type = child_at(*type, 0);
    }
    while (type && type->kind == NodeKind::QualifiedType) {
        if (type->keyword_id == KeywordId::Const) return true;
        type = child_at(*type, 0);
    }
    return false;
}

// The slot a pointer points at / a reference binds to has to be a
// concrete built-in scalar spelled out in the source. `auto`, `decltype`,
// class types and template parameters can all deduce or substitute to
// something const — `auto& r = c;` is `const int&` and perfectly legal —
// so none of them is judged. This is also what keeps the compiler's own
// `auto&&` range-for binding out of the pass's way.
bool concrete_builtin(const Node* type) {
    while (type && type->kind == NodeKind::QualifiedType) {
        type = child_at(*type, 0);
    }
    return type && type->kind == NodeKind::BuiltinType
           && type->keyword_id != KeywordId::Auto;
}

const Node* declared_type_of(const Declaration& d) {
    const Node* decl = d.ast_node;
    if (!decl) return nullptr;
    if (decl->kind != NodeKind::VarDecl && decl->kind != NodeKind::ParamDecl) {
        return nullptr;
    }
    return child_at(*decl, 0);
}

bool is_data_member(const Declaration& d) {
    return d.kind == DeclKind::Variable && d.owning_scope
           && d.owning_scope->kind == ScopeKind::Class
           && !d.is_static_member && !d.is_mutable_member;
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;

    // Exactly one declaration for `name` as seen from `s`, or null.
    // Ambiguity and overload sets both mean "not pinned down".
    const Declaration* sole(std::string_view name, Scope* s) const {
        if (name.empty()) return nullptr;
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = s;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
        return res.candidates[0];
    }

    // The mutated entity of an assignment / `++` / `--`, when it is a
    // bare identifier or `this->m`. Every other target shape (member of
    // another object, subscript, dereference, call result, cast) is
    // reported as null and left alone.
    const Node* target_name(const Node* target, bool in_const_method) const {
        if (!target) return nullptr;
        if (target->kind == NodeKind::NameRef) return target;
        if (in_const_method && target->kind == NodeKind::MemberAccess
            && target->punct_id == PunctuatorId::Arrow) {
            const Node* obj = child_at(*target, 0);
            const Node* member = child_at(*target, 1);
            if (obj && obj->kind == NodeKind::ThisExpr && member
                && member->kind == NodeKind::NameRef) {
                return member;
            }
        }
        return nullptr;
    }

    void check_mutation(const Node& op, Scope* s, bool in_const_method,
                        const char* verb) const {
        const Node* name = target_name(child_at(op, 0), in_const_method);
        if (!name || name->text.empty()) return;
        const Declaration* d = sole(name->text, s);
        if (!d || d->kind != DeclKind::Variable) return;

        if (declared_const(declared_type_of(*d))) {
            diag.error(loc_of(*name),
                       "cannot " + std::string(verb) + " const variable '"
                           + std::string(name->text) + "'");
            return;
        }
        if (in_const_method && is_data_member(*d)) {
            diag.error(loc_of(*name),
                       "cannot " + std::string(verb) + " member '"
                           + std::string(name->text)
                           + "' from a const member function");
        }
    }

    // `T* p = &c;` and `T& r = c;` where `c` is a const variable and the
    // pointee / referent slot is not itself const. The declared type has
    // to be written out — an `auto` slot, a cast or a call in the
    // initializer all fail the shape test and are skipped.
    void check_binding(const Node& var, Scope* s) const {
        const Node* type = child_at(var, 0);
        const Node* init = child_at(var, 2);
        if (!type || !init) return;

        const Node* source = nullptr;
        const char* what = nullptr;
        if (type->kind == NodeKind::PointerType) {
            if (init->kind != NodeKind::UnaryOp
                || init->punct_id != PunctuatorId::Amp) {
                return;
            }
            source = child_at(*init, 0);
            what = "pointer to non-const";
        } else if (type->kind == NodeKind::ReferenceType) {
            source = init;
            what = "non-const reference";
        } else {
            return;
        }
        if (declared_const(type)) return;  // `int* const` / `const int&`
        // The pointee / referent slot: const there makes the binding the
        // legal one, and anything deduced or dependent is not judged.
        const Node* inner = child_at(*type, 0);
        if (declared_const(inner) || !concrete_builtin(inner)) return;
        if (!source || source->kind != NodeKind::NameRef
            || source->text.empty()) {
            return;
        }
        const Declaration* d = sole(source->text, s);
        if (!d || d->kind != DeclKind::Variable) return;
        if (!declared_const(declared_type_of(*d))) return;

        diag.error(loc_of(*source),
                   "cannot bind " + std::string(what)
                       + " to const variable '" + std::string(source->text)
                       + "'");
    }

    void walk(Node& n, Scope* outer, bool in_const_method) const {
        Scope* s = st.scope_for(&n);
        if (!s) s = outer;
        bool inner_const = in_const_method;
        switch (n.kind) {
            // A nested class body starts a fresh context: its members are
            // not the enclosing const method's members.
            case NodeKind::ClassDecl:
                inner_const = false;
                break;
            case NodeKind::FuncDef:
            case NodeKind::CtorDef:
            case NodeKind::DtorDef:
                inner_const = n.keyword_id == KeywordId::Const;
                break;
            case NodeKind::VarDecl:
                check_binding(n, s);
                break;
            default:
                if (is_assignment(n)) {
                    check_mutation(n, s, in_const_method, "assign to");
                } else if (is_inc_dec(n)) {
                    check_mutation(n, s, in_const_method, "modify");
                }
                break;
        }
        for (auto& c : n.children) {
            if (c) walk(*c, s, inner_const);
        }
    }
};

}  // namespace

void validate_const_correctness(SymbolTable& st, Diagnostics& diag,
                                Node& root) {
    Checker ck{st, diag};
    ck.walk(root, &st.root(), false);
}
