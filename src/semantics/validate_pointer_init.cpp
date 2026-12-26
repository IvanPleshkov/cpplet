#include "semantics/validate_pointer_init.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/builtin_kinds.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"
#include "semantics/lookup.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

using ast_helpers::child_at;   // #1052 D1 — one definition

// A fully pinned-down object-pointer spelling: `depth` levels of `*`
// over either a builtin type (`kw` + `mods`) or a class *definition*
// (`cls`). cv-qualifiers are peeled and deliberately ignored — adding a
// `const` never makes a conversion ill-formed in the direction this
// pass judges, and dropping one is a laxness the pass leaves alone.
struct PtrSpell {
    int depth = 0;
    const Declaration* cls = nullptr;
    KeywordId kw = KeywordId::Invalid;
    std::uint8_t mods = 0;
    bool is_void = false;
    // #2498 — the cv written on the BASE type (behind the last pointer
    // level): `const S*` reads kCvConst. 0 for a string literal, whose
    // array-to-pointer conversion to `char*` compilers still accept.
    unsigned base_cv = 0;
};

constexpr unsigned kCvConst = 1;
constexpr unsigned kCvVolatile = 2;

// Exactly one declaration for `path` as seen from `s`, or null.
// Ambiguity and overload sets both mean "not pinned down".
// `at` — the asking node's `tu_order`: a block-scope declaration made
// after it is not visible there (#2612, lookup.h `lookup_declared_before`).
const Declaration* sole(SymbolTable& st, const std::vector<std::string>& path,
                        Scope* s, std::uint32_t at = 0) {
    if (path.empty()) return nullptr;
    LookupRequest req;
    req.path.reserve(path.size());
    for (const std::string& c : path) req.path.push_back(c);
    req.from_scope = s;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup_declared_before(st, req, at);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    return res.candidates[0];
}

// The class definition a bare identifier stands for. Templates,
// specializations, aliases, enums and forward declarations all fail —
// only a non-template class whose body is present gets through.
const Declaration* class_definition(SymbolTable& st, std::string_view name,
                                    Scope* from, std::uint32_t at = 0) {
    if (name.empty()) return nullptr;
    const Declaration* cls =
        sole(st, std::vector<std::string>{std::string(name)}, from, at);
    if (!cls || cls->kind != DeclKind::Type) return nullptr;
    if (cls->is_dependent || cls->is_template) return nullptr;
    if (!cls->introduced_scope
        || cls->introduced_scope->kind != ScopeKind::Class) {
        return nullptr;
    }
    if (!cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) {
        return nullptr;
    }
    return cls;
}

// The class definition a written NameRef names: `class_definition`
// from `from`, or from the global scope for a `::S` (#3164 — inside
// `namespace n { struct S; }` the bare-name lookup of `::S`'s `S`
// found `n::S`, and `::S* p = &gobj;` was refused "cannot convert
// 'S*' to 'S*'").
const Declaration* class_definition_of(SymbolTable& st, const Node& name,
                                       Scope* from) {
    return class_definition(st, name.text,
                            name.is_global_qualified ? &st.root() : from,
                            name.tu_order);
}

// Peel a written type slot into a `PtrSpell`. Returns false for every
// shape the pass refuses to reason about: references, arrays, function
// and member-pointer types, template-ids, qualified names, aliases,
// enums, `auto`, and any name that does not pin down.
bool spell_type(SymbolTable& st, const Node* type, Scope* from,
                PtrSpell& out) {
    const Node* t = type;
    unsigned cv = 0;
    for (int guard = 0; guard < 32; ++guard) {
        if (!t) return false;
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Const) cv |= kCvConst;
            if (t->keyword_id == KeywordId::Volatile) cv |= kCvVolatile;
            t = child_at(*t, 0);
            continue;
        }
        if (t->kind == NodeKind::PointerType) {
            ++out.depth;
            cv = 0;
            t = child_at(*t, 0);
            continue;
        }
        break;
    }
    if (!t) return false;
    out.base_cv = cv;
    if (t->kind == NodeKind::BuiltinType) {
        if (t->keyword_id == KeywordId::Auto) return false;
        out.kw = t->keyword_id;
        out.mods = t->type_modifiers;
        out.is_void = (t->keyword_id == KeywordId::Void);
        return true;
    }
    if (t->kind == NodeKind::NameRef) {
        out.cls = class_definition_of(st, *t, from);
        return out.cls != nullptr;
    }
    return false;
}

// `cls` and every class reachable through its base list. Returns false
// when any base spec fails to resolve — an unresolved base could be the
// missing link that makes the conversion legal, so the caller must stay
// silent.
bool collect_bases(SymbolTable& st, const Declaration& cls,
                   std::vector<const Declaration*>& out, int depth) {
    if (depth > 8) return false;
    out.push_back(&cls);
    const Node* decl = cls.ast_node;
    if (!decl) return false;
    for (const auto& c : decl->children) {
        if (!c) continue;
        const Node* spec = nullptr;
        if (c->kind == NodeKind::BaseSpec) {
            spec = c.get();
        } else if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) {
                if (!b) continue;
                if (b->kind != NodeKind::BaseSpec) return false;
                const Node* nm = child_at(*b, b->children.size() - 1);
                if (!nm || nm->kind != NodeKind::NameRef) return false;
                const Declaration* base =
                    class_definition_of(st, *nm, cls.owning_scope);
                if (!base) return false;
                if (!collect_bases(st, *base, out, depth + 1)) return false;
            }
            continue;
        } else {
            continue;
        }
        const Node* nm = child_at(*spec, spec->children.size() - 1);
        if (!nm || nm->kind != NodeKind::NameRef) return false;
        const Declaration* base =
            class_definition_of(st, *nm, cls.owning_scope);
        if (!base) return false;
        if (!collect_bases(st, *base, out, depth + 1)) return false;
    }
    return true;
}

bool related_by_inheritance(SymbolTable& st, const Declaration& a,
                            const Declaration& b) {
    std::vector<const Declaration*> chain;
    if (!collect_bases(st, a, chain, 0)) return true;   // unknown → related
    for (const Declaration* d : chain) {
        if (d == &b) return true;
    }
    chain.clear();
    if (!collect_bases(st, b, chain, 0)) return true;
    for (const Declaration* d : chain) {
        if (d == &a) return true;
    }
    return false;
}

// The two spellings are PROVABLY not inter-convertible.
bool provably_unrelated(SymbolTable& st, const PtrSpell& a,
                        const PtrSpell& b) {
    if (a.depth < 1 || b.depth < 1) return false;
    if (a.is_void || b.is_void) return false;
    if (a.depth != b.depth) return true;
    if (a.cls && b.cls) {
        if (a.cls == b.cls) return false;
        return !related_by_inheritance(st, *a.cls, *b.cls);
    }
    if (a.cls || b.cls) return true;   // class vs. builtin
    // `signed` is type-significant only for `char` ([basic.fundamental]:
    // `signed int` IS `int`, `signed long` IS `long` — one type, two
    // spellings). Drop the redundant bit before comparing, or the pass
    // rejects the legal `signed int* q = p;` (review find, 2026-08-14).
    return a.kw != b.kw
           || builtin_identity_modifiers(a.kw, a.mods)
                  != builtin_identity_modifiers(b.kw, b.mods);
}

// #2498 — `want` and `got` are one-level pointers to the same or
// related types (provably_unrelated said no) or `want` is `void*`, and
// `got`'s pointee is more cv-qualified: [conv.qual] has no conversion
// that DROPS a qualifier (`const S*` -> `S*`, `const int*` -> `void*`),
// and [conv.ptr]/2-3 keep the pointee's cv. Deeper pointers (whose rules
// are [conv.qual]/3's) and a `void*` source are not judged.
bool drops_pointee_cv(const PtrSpell& want, const PtrSpell& got) {
    if (want.depth != 1 || got.depth != 1 || got.is_void) return false;
    return (got.base_cv & ~want.base_cv) != 0;
}

std::string spell_cv_text(const PtrSpell& s);

std::string spell_text(const PtrSpell& s) {
    std::string base;
    if (s.cls) {
        // #3164 — qualified by its enclosing namespaces and classes, so
        // `::S` and `n::S` do not both read `S`. A local class stays bare.
        base = std::string(s.cls->name);
        for (const Scope* sc = s.cls->owning_scope; sc; sc = sc->parent) {
            if (sc->kind == ScopeKind::Namespace && !sc->name.empty()) {
                base = std::string(sc->name) + "::" + base;
            } else if (sc->kind == ScopeKind::Class && sc->owning_decl
                       && !sc->owning_decl->name.empty()) {
                base = std::string(sc->owning_decl->name) + "::" + base;
            } else if (sc->kind != ScopeKind::Namespace) {
                break;
            }
        }
    } else {
        if (s.mods & kTypeModUnsigned) base += "unsigned ";
        else if (s.mods & kTypeModSigned) base += "signed ";
        if (s.mods & kTypeModLongLong) base += "long long ";
        else if (s.mods & kTypeModLong) base += "long ";
        else if (s.mods & kTypeModShort) base += "short ";
        base += keyword_spelling(s.kw);
    }
    for (int i = 0; i < s.depth; ++i) base += '*';
    return base;
}

// spell_text with the base's cv in front: `const S*`.
std::string spell_cv_text(const PtrSpell& s) {
    std::string cv;
    if (s.base_cv & kCvConst) cv += "const ";
    if (s.base_cv & kCvVolatile) cv += "volatile ";
    return cv + spell_text(s);
}

// The declared type of a bare identifier, spelled from the scope the
// identifier was DECLARED in (a different `C` may be visible at the
// use site).
bool spell_var(SymbolTable& st, const Node& name, Scope* s, PtrSpell& out) {
    if (name.kind != NodeKind::NameRef || name.text.empty()) return false;
    const Declaration* var =
        sole(st, std::vector<std::string>{std::string(name.text)}, s,
             name.tu_order);
    if (!var || var->kind != DeclKind::Variable) return false;
    if (var->is_dependent) return false;
    const Node* decl = var->ast_node;
    if (!decl) return false;
    if (decl->kind != NodeKind::VarDecl
        && decl->kind != NodeKind::ParamDecl) {
        return false;
    }
    Scope* type_scope = var->owning_scope ? var->owning_scope : s;
    return spell_type(st, child_at(*decl, 0), type_scope, out);
}

// A pinned-down operand: an identifier, its address, or an ordinary
// string literal after array-to-pointer conversion (#2327).
// `this_cls` — the class `this` points to where `this` may be read
// (#2498), with `this_cv` its cv; null where it may not.
bool spell_pinned_operand(SymbolTable& st, const Node& e, Scope* s,
                          PtrSpell& out, const Declaration* this_cls = nullptr,
                          unsigned this_cv = 0) {
    if (e.kind == NodeKind::ParenExpr && e.children.size() == 1
        && e.children[0]) {
        return spell_pinned_operand(st, *e.children[0], s, out, this_cls,
                                    this_cv);
    }
    if (e.kind == NodeKind::StringLit && e.ud_suffix.empty()) {
        NodePtr element = semantics::int_kind_type_node(
            semantics::character_literal_kind_of(e), e);
        out.depth = 1;
        out.kw = element->keyword_id;
        out.mods = element->type_modifiers;
        return true;
    }
    if (e.kind == NodeKind::NameRef) return spell_var(st, e, s, out);
    if (this_cls && e.kind == NodeKind::ThisExpr && e.children.empty()) {
        out.depth = 1;
        out.cls = this_cls;
        out.base_cv = this_cv;
        return true;
    }
    // #2498 — a lambda's `this` in its closure's call operator
    // (bind_capture_types gives it the captured object as a child)
    // denotes the ENCLOSING object's pointer, typed by `infer_type`:
    // `const S*` in a non-mutable `[*this]` closure (#2300 T7d-4), `S*` for
    // `[this]` in a non-const member function. Read where `this` may be.
    if (this_cls && e.kind == NodeKind::ThisExpr && !e.children.empty()) {
        NodePtr t = infer_type(e, st, s, st.instance_registry());
        return t && spell_type(st, t.get(), s, out) && out.depth == 1;
    }
    if (e.kind == NodeKind::UnaryOp && e.punct_id == PunctuatorId::Amp
        && e.children.size() == 1 && e.children[0]) {
        if (!spell_var(st, *e.children[0], s, out)) return false;
        // `&obj` on a class that overloads `operator&` is a user
        // call, not an address-of — its result type is unknown here.
        // `__builtin_addressof`'s fold (#2714) never is.
        if (out.depth == 0 && out.cls && out.cls->introduced_scope
            && !e.is_builtin_addressof) {
            const auto* ovl =
                out.cls->introduced_scope->find_direct("operator&");
            if (ovl && !ovl->empty()) return false;
            if (tu_may_declare_nonmember_operator(st, "operator&", 1)) return false;
        }
        ++out.depth;
        return true;
    }
    return false;
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    // #2498 — the class and cv of `this` where the walk knows them: the
    // body of a member function DEFINED in its class (not a lambda's, not
    // a nested class's). Null elsewhere.
    mutable const Declaration* this_cls_ = nullptr;
    mutable unsigned this_cv_ = 0;

    // `allow_this` — `this` (#2498) is read for an initialization and an
    // assignment only: a call's candidate set may grow by ADL through the
    // class `this` points to.
    bool spell_operand(const Node& e, Scope* s, PtrSpell& out,
                       bool allow_this = false) const {
        return spell_pinned_operand(st, e, s, out,
                                    allow_this ? this_cls_ : nullptr, this_cv_);
    }

    // `target_type` is written in `type_scope` (the same scope as the
    // use site for a local declaration, the function's scope for a
    // parameter); `source` is read from the use site `s`.
    // `qualification` — also reject a conversion that drops the
    // pointee's cv (#2498); a call argument is not judged for it (a
    // candidate ADL adds may take the more qualified pointer).
    void check(const Node& target_type, const Node& source, Scope* s,
               const Node& at, Scope* type_scope, bool qualification = false) const {
        PtrSpell want;
        PtrSpell got;
        if (!spell_type(st, &target_type, type_scope, want)) return;
        if (want.depth < 1) return;
        if (!spell_operand(source, s, got, qualification)) return;
        // `T* p = &c;` with a built-in `T` and a const `c` is the const
        // validator's (`check_binding`, the next STEP): one report.
        if (qualification && want.kw != KeywordId::Invalid
            && source.kind == NodeKind::UnaryOp && (got.base_cv & kCvConst)) {
            qualification = false;
        }
        report(want, got, at, qualification);
    }

    void report(const PtrSpell& want, const PtrSpell& got, const Node& at,
                bool qualification) const {
        if (provably_unrelated(st, want, got)) {
            diag.error(loc_of(at),
                       "cannot convert '" + spell_text(got) + "' to '"
                           + spell_text(want) + "'");
        } else if (qualification && drops_pointee_cv(want, got)) {
            diag.error(loc_of(at),
                       "cannot convert '" + spell_cv_text(got) + "' to '"
                           + spell_cv_text(want) + "': it drops the pointee's qualifiers");
        }
    }

    void check_var_decl(const Node& n, Scope* s) const {
        if (n.children.size() != 3) return;
        const Node* type = child_at(n, 0);
        const Node* name = child_at(n, 1);
        const Node* init = child_at(n, 2);
        if (!type || !name || !init) return;
        if (name->kind != NodeKind::NameRef) return;
        if (init->kind == NodeKind::InitList) {
            if (init->children.size() != 1 || !init->children[0]) return;
            init = init->children[0].get();
        }
        check(*type, *init, s, *init, s, /*qualification=*/true);
    }

    void check_assign(const Node& n, Scope* s) const {
        if (n.punct_id != PunctuatorId::Assign) return;
        if (n.children.size() != 2) return;
        const Node* lhs = child_at(n, 0);
        const Node* rhs = child_at(n, 1);
        if (!lhs || !rhs) return;
        if (lhs->kind != NodeKind::NameRef || lhs->text.empty()) return;
        const Declaration* var =
            sole(st, std::vector<std::string>{std::string(lhs->text)}, s,
                 lhs->tu_order);
        if (!var || var->kind != DeclKind::Variable || var->is_dependent) return;
        const Node* decl = var->ast_node;
        if (!decl) return;
        if (decl->kind != NodeKind::VarDecl
            && decl->kind != NodeKind::ParamDecl) {
            return;
        }
        const Node* type = child_at(*decl, 0);
        if (!type) return;
        Scope* type_scope = var->owning_scope ? var->owning_scope : s;
        PtrSpell want;
        PtrSpell got;
        if (!spell_type(st, type, type_scope, want)) return;
        if (want.depth < 1) return;
        if (!spell_operand(*rhs, s, got, /*allow_this=*/true)) return;
        report(want, got, *rhs, /*qualification=*/true);
    }

    // `f(a, b)` where `f` is a bare identifier that ordinary lookup pins
    // to exactly one non-template free/member function whose parameter
    // list is a plain, defaulted-argument-free, non-variadic match for
    // the argument count. Overload sets, function pointers, functors,
    // member-access callees and default arguments all fail this.
    void check_call(const Node& n, Scope* s) const {
        const Node* callee = child_at(n, 0);
        const Node* args = child_at(n, 1);
        if (!callee || !args) return;
        if (callee->kind != NodeKind::NameRef || callee->text.empty()) return;
        if (args->kind != NodeKind::ArgList) return;
        // #2327 review: ordinary lookup has not selected the overload.
        // Before extending the early proof to literals/parenthesized
        // operands, rule out ADL contributions from EVERY argument.
        // Unknown means defer. The existing bare-operand proof is unchanged.
        bool extended_operand = false;
        for (const auto& a : args->children) {
            if (a && (a->kind == NodeKind::StringLit
                      || a->kind == NodeKind::ParenExpr)) extended_operand = true;
        }
        if (extended_operand) {
            for (const auto& a : args->children) {
                if (!a || !argument_cannot_add_adl(st, *a, s)) return;
            }
        }
        const Declaration* fn =
            sole(st, std::vector<std::string>{std::string(callee->text)}, s,
                 callee->tu_order);
        if (!fn || fn->kind != DeclKind::Function) return;
        if (fn->is_dependent || fn->is_template) return;
        const Node* def = fn->ast_node;
        if (!def) return;
        if (def->kind != NodeKind::FuncDef && def->kind != NodeKind::FuncDecl) {
            return;
        }
        const Node* params = nullptr;
        for (const auto& c : def->children) {
            if (c && c->kind == NodeKind::ParamList) {
                if (params) return;   // two — not pinned down
                params = c.get();
            }
        }
        if (!params) return;
        if (params->children.size() != args->children.size()) return;
        Scope* param_scope = fn->owning_scope ? fn->owning_scope : s;
        for (std::size_t i = 0; i < params->children.size(); ++i) {
            const Node* p = params->children[i].get();
            const Node* a = args->children[i].get();
            if (!p || !a) return;
            // Exactly `type name` — a default argument, a pack, an
            // unnamed or abbreviated parameter all bail out.
            if (p->kind != NodeKind::ParamDecl) return;
            if (p->children.size() != 2) return;
            if (p->is_pack) return;
            const Node* ptype = child_at(*p, 0);
            const Node* pname = child_at(*p, 1);
            if (!ptype || !pname || pname->kind != NodeKind::NameRef) return;
        }
        for (std::size_t i = 0; i < params->children.size(); ++i) {
            const Node* ptype = child_at(*params->children[i], 0);
            const Node* a = args->children[i].get();
            if (ptype && a) check(*ptype, *a, s, *a, param_scope);
        }
    }

    void walk(Node& n, Scope* outer) const {
        // No dependent context is judged.
        if (n.kind == NodeKind::TemplateDecl) return;
        Scope* s = st.scope_for(&n);
        if (!s) s = outer;
        const Declaration* saved_cls = this_cls_;
        const unsigned saved_cv = this_cv_;
        if (n.kind == NodeKind::ClassDecl || n.kind == NodeKind::LambdaExpr) {
            this_cls_ = nullptr;
        } else if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::CtorDef
                   || n.kind == NodeKind::DtorDef) {
            this_cls_ = nullptr;
            const Scope* owner = s ? s->parent : nullptr;
            if (s && s->kind == ScopeKind::Function && owner
                && owner->kind == ScopeKind::Class && owner->owning_decl
                && !ast_helpers::has_explicit_object_parameter(n)) {
                this_cls_ = owner->owning_decl;
                this_cv_ = (n.kind == NodeKind::FuncDef
                            && n.keyword_id == KeywordId::Const) ? kCvConst : 0;
            }
        }
        switch (n.kind) {
            case NodeKind::VarDecl:
                check_var_decl(n, s);
                break;
            case NodeKind::BinaryOp:
                check_assign(n, s);
                break;
            case NodeKind::CallExpr:
                check_call(n, s);
                break;
            default:
                break;
        }
        for (auto& c : n.children) {
            if (c) walk(*c, s);
        }
        this_cls_ = saved_cls;
        this_cv_ = saved_cv;
    }
};

}  // namespace

bool argument_cannot_add_adl(SymbolTable& st, const Node& n, Scope* s) {
    const Node* e = &n;
    while (e->kind == NodeKind::ParenExpr && e->children.size() == 1
           && e->children[0]) e = e->children[0].get();
    if (!e->ud_suffix.empty()) return false;
    if (e->kind == NodeKind::IntegerLit || e->kind == NodeKind::FloatLit
        || e->kind == NodeKind::CharLit || e->kind == NodeKind::BoolLit
        || e->kind == NodeKind::NullPtrLit) return true;
    PtrSpell type;
    return spell_pinned_operand(st, *e, s, type) && !type.cls
        && type.kw != KeywordId::Invalid;
}

void validate_pointer_init(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker ck{st, diag};
    ck.walk(root, &st.root());
}
