#include "ir/callable_select.h"

#include "ir/arith_conv.h"

#include "parser/ast.h"
#include "semantics/abbreviated_templates.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/scope.h"
#include "semantics/fold_constants.h"
#include "semantics/specialize.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>
#include <functional>

// Implementation notes live with the API docs in callable_select.h;
// the named policies [P1]–[P9] referenced below are defined there.
// The function bodies were moved verbatim from their pre-#471 homes
// (pick_constructor* and ctor_trailing_defaults from
// lower_class_init.cpp, ctor_param_score from lower_stmt.cpp, the
// rvalue-ref peek from lower_collect.cpp, ctor_has_runtime_body from
// synthesize_implicit_constructors' `effective` lambda) — the CB-NNN
// comments carried over with them.

namespace ir {
namespace detail {
namespace callable_select {

std::optional<ArityWindow> arity_window(const Node* fn_ast) {
    if (!fn_ast) return std::nullopt;
    const Node* pl = nullptr;
    if ((fn_ast->kind == NodeKind::FuncDef
          || fn_ast->kind == NodeKind::FuncDecl)
        && fn_ast->children.size() >= 3
        && fn_ast->children[2]
        && fn_ast->children[2]->kind == NodeKind::ParamList) {
        pl = fn_ast->children[2].get();
    } else if ((fn_ast->kind == NodeKind::CtorDef
                 || fn_ast->kind == NodeKind::CtorDecl)
               && fn_ast->children.size() >= 2
               && fn_ast->children[1]
               && fn_ast->children[1]->kind == NodeKind::ParamList) {
        pl = fn_ast->children[1].get();
    }
    if (!pl) return std::nullopt;
    ArityWindow w;
    for (const auto& pd : pl->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        ++w.total;
        if (pd->is_pack) w.has_pack = true;
        const bool has_default = pd->children.size() >= 3
                                  && pd->children[2];
        if (!has_default) ++w.required;
    }
    return w;
}

// Count the trailing user-params (i.e. excluding the implicit
// `this` at slot 0) that carry default-init expressions in the
// ctor's source AST. CtorDef shape: [NameRef, ParamList, …]; each
// ParamDecl has 3 children when a default is present, 2
// otherwise. Returns 0 for synthesised ctors without an
// accessible AST (defaulted / implicit copy / move) — those
// require exact arity ([P1] EXACT_ARITY).
namespace {
const Node* param_decl_in(const Node* ast, std::size_t index);
const Node* default_of(const Node* pd);
const Node* own_default_arg(const Function& ctor, std::size_t index) {
    const Node* own = default_of(param_decl_in(ctor.ast_back, index));
    if (!own) own = default_of(param_decl_in(ctor.out_of_line_definition, index));
    // #3223 — an INHERITED constructor (the `using B::B;` forwarder,
    // #2927) has the parameters of the base constructor it names, and
    // its default arguments ([namespace.udecl]/1, [over.match.funcs]/9:
    // lookup finds the base constructor itself). The forwarder's own
    // `ast_back` is the derived class's anchor, which spells none, so
    // `B3(int a) : B2(a) {}` over `B1(int, D x = D(7))` found no viable
    // `B2(int)` and dropped the mem-initializer.
    for (const Function* from = ctor.inherited_from; !own && from;
         from = from->inherited_from) {
        own = default_of(param_decl_in(from->ast_back, index));
        if (!own) own = default_of(param_decl_in(from->out_of_line_definition, index));
    }
    return own;
}
}

std::size_t ctor_trailing_defaults(const Function& ctor) {
    std::size_t trailing = 0;
    const std::size_t count = ctor.params.empty() ? 0 : ctor.params.size() - 1;
    for (std::size_t i = count; i > 0 && own_default_arg(ctor, i - 1); --i) {
        ++trailing;
    }
    return trailing;
}

// The forwarder of an inherited `B(...)`: no parameter can name what it is
// passed, so nothing is forwarded.
static bool forwards_ellipsis_only(const Function& ctor) {
    return ctor.is_constructor && ctor.inherited_from && ctor.params.size() == 1;
}

bool ctor_ellipsis_takes_one_of(const Function* ctor, std::size_t count) {
    return ctor && count + 1 > ctor->params.size() && ctor_has_c_ellipsis(*ctor);
}

bool ctor_has_c_ellipsis(const Function& ctor) {
    if (forwards_ellipsis_only(ctor)) return true;
    const Node* ast = ctor.ast_back;
    if (!ast || (ast->kind != NodeKind::CtorDef && ast->kind != NodeKind::CtorDecl)
        || ast->children.size() < 2 || !ast->children[1]) return false;
    for (const auto& p : ast->children[1]->children) {
        if (!p) continue;
        if (p->kind == NodeKind::VariadicEllipsis) return true;
        if (p->kind == NodeKind::ParamDecl && p->is_pack
            && !ctor.is_template_instance) return true;
    }
    return false;
}

bool ctor_accepts_arity(const Function& ctor, std::size_t count) {
    const std::size_t fixed = ctor.params.empty() ? 0 : ctor.params.size() - 1;
    // `B(...)` is a default constructor of B, and those are not inherited.
    if (count == 0 && forwards_ellipsis_only(ctor)) return false;
    return count > fixed ? ctor_has_c_ellipsis(ctor)
                         : fixed - count <= ctor_trailing_defaults(ctor);
}

CopyMoveCtor copy_move_ctor(const Function& ctor, const Class* cls) {
    if (!cls || !ctor.is_constructor || ctor.owning_class != cls || ctor.is_template_instance
        || ctor.params.size() < 2 || !ctor.params[1] || !ctor_accepts_arity(ctor, 1))
        return CopyMoveCtor::No;
    const TypePtr t = ctor.params[1]->type;
    if (!t) return CopyMoveCtor::Unlowered;
    if (t->kind != TypeKind::Reference) return CopyMoveCtor::No;
    if (!t->pointee) return CopyMoveCtor::Unlowered;
    if (t->pointee->kind != TypeKind::Struct || t->pointee->class_def != cls) return CopyMoveCtor::No;
    return t->ref_is_rvalue ? CopyMoveCtor::Move : CopyMoveCtor::Copy;
}

// Does this parameter have rvalue-reference type (`T&&`) rather than
// lvalue-reference type (`T&` / `const T&`)?
//
// The IR type answers it directly now. This used to be a two-headed
// AST peek-back — `Variable::is_rvalue_ref_param` for SYNTHESIZED
// params (which have no ParamDecl AST to read) and the ParamDecl's
// `ReferenceType.punct_id` for the rest — because the IR collapsed
// both reference forms into one `TypeKind::Reference`.
//
// The AST fallback survives for ONE case, and only that one: a
// parameter whose type failed to lower (`pv.type` null — the
// self-referential `const vector&` inside `vector`'s own definition
// is the standing example, see `ctor_param_score`'s null-`pt` arm).
bool param_is_rvalue_ref(const Variable& pv) {
    if (pv.type) {
        return pv.type->kind == TypeKind::Reference && pv.type->ref_is_rvalue;
    }
    return pv.ast_back && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]
        && pv.ast_back->children[0]->kind == NodeKind::ReferenceType
        && pv.ast_back->children[0]->punct_id == PunctuatorId::LogicalAnd;
}

bool is_definition(const Function& fn) {
    if (fn.body) return true;
    if (!fn.ast_back) return false;
    switch (fn.ast_back->kind) {
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
            return true;
        default:
            return false;
    }
}

// #1411 — do two `Function::home_scope` tokens denote the same
// namespace? Pointer equality is the rule (a namespace REOPENED, in
// another block or another TU, is ONE `Scope`), with one standard
// exception: [namespace.def]/8 makes a name declared in an INLINE
// namespace a member of the enclosing namespace as well, so
// `namespace a { inline namespace v1 { int g(int); } }` is legally
// defined as `int a::g(int) { … }` — the declaration's home is `v1`'s
// scope and the definition's is `a`'s, and they are one entity. A null
// on either side means "not known" and answers YES, which is what
// keeps every pre-#1411 caller behaving exactly as it did.
bool same_home_namespace(const Scope* a, const Scope* b) {
    if (!a || !b || a == b) return true;
    for (const Scope* s = a; s && s->is_inline_namespace; ) {
        s = s->parent;
        if (s == b) return true;
    }
    for (const Scope* s = b; s && s->is_inline_namespace; ) {
        s = s->parent;
        if (s == a) return true;
    }
    return false;
}

bool same_signature(const Function& a, const Function& b) {
    if (a.name != b.name) return false;
    if (a.owning_class != b.owning_class) return false;
    // #1411 — `Function::name` is the BARE identifier, so `a::g` and
    // `b::g` used to answer "same function" here and CB-167's
    // definition/declaration reunion linked a never-defined `::g()` to
    // an unrelated `b::g()`'s body. Two free functions whose home
    // namespaces are both KNOWN and different are two entities. A null
    // on either side is "not known" and keeps the pre-#1411 answer.
    // #1734 — except two functions with external C language linkage:
    // [dcl.link]/6 makes them ONE function whatever their namespaces.
    if (!(a.c_language_linkage && b.c_language_linkage)
        && !same_home_namespace(a.home_scope, b.home_scope)) {
        return false;
    }
    if (a.is_constructor != b.is_constructor) return false;
    if (a.is_destructor != b.is_destructor) return false;
    if (a.params.size() != b.params.size()) return false;
    for (std::size_t i = 0; i < a.params.size(); ++i) {
        const Variable* pa = a.params[i].get();
        const Variable* pb = b.params[i].get();
        // Arena-interned TypePtrs compare by identity.
        if (!pa || !pb || pa->type != pb->type) return false;
    }
    return true;
}

namespace {
// The `index`-th ParamDecl of `fn`'s parameter list, or null.
// `index` counts USER parameters, so it lines up with the AST rather
// than with `Function::params` (which carries the implicit `this` at
// slot 0 for members).
const Node* param_decl_in(const Node* ast, std::size_t index) {
    if (!ast) return nullptr;
    const Node& n = *ast;
    std::size_t pl_idx = 0;
    if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl) {
        pl_idx = 2;
    } else if (n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl) {
        pl_idx = 1;
    } else {
        return nullptr;
    }
    if (n.children.size() <= pl_idx || !n.children[pl_idx]) return nullptr;
    const Node& pl = *n.children[pl_idx];
    if (pl.kind != NodeKind::ParamList) return nullptr;
    std::size_t seen = 0;
    for (const auto& c : pl.children) {
        if (!c || c->kind != NodeKind::ParamDecl) continue;
        if (seen == index) return c.get();
        ++seen;
    }
    return nullptr;
}

// ParamDecl shape is (Type, Name[, DefaultArg]).
const Node* default_of(const Node* pd) {
    if (!pd || pd->children.size() < 3) return nullptr;
    return pd->children[2].get();
}
}  // namespace

const Node* default_arg_for_param(const Module& module, const Function& fn,
                                  std::size_t index, const ::Scope* scope) {
    // #1734 — the defaults of ONE scope's declarations only
    // ([dcl.fct.default]/4); see the header note.
    const ::Scope* home = scope ? scope : fn.home_scope;
    if (same_home_namespace(fn.home_scope, home)) {
        if (const Node* own = own_default_arg(fn, index)) return own;
    }
    for (const Function* f : module.functions_named(fn.owning_class, fn.name)) {
        if (f == &fn) continue;
        if (!same_signature(*f, fn)) continue;
        if (!same_home_namespace(f->home_scope, home)) continue;
        if (const Node* d = own_default_arg(*f, index)) return d;
    }
    return nullptr;
}

// Pick a constructor of `cls` whose declared params match
// `arg_count`. Exact arity only — no default-arg window ([P1]
// EXACT_ARITY). Returns nullptr when no unique ctor matches.
Function* pick_constructor_by_arity(Class* cls, std::size_t arg_count) {
    Function* match = nullptr;
    for (Function* m : cls->methods) {
        if (!m->is_constructor) continue;
        if (m->owning_class != cls) continue;
        // Param count excludes the synth `this` (first param).
        const std::size_t user_params = m->params.size() >= 1
                                          ? m->params.size() - 1
                                          : 0;
        if (user_params != arg_count) continue;
        if (match) return nullptr;  // ambiguous; bail
        match = m;
    }
    return match;
}

// #776 — does `cls`'s definition declare at least one CONSTRUCTOR
// TEMPLATE? Such a ctor has no `Function` on the class until something
// instantiates it, so the type-aware pickers (which scan `cls->methods`)
// cannot see it. This is the cheap gate in front of the much more
// expensive `try_instantiate_ctor_template` deduce-and-instantiate
// attempt: the overwhelming majority of classes declare none.
// A `TemplateDecl` may wrap the ctor directly or through the
// `DeclModifierList` layer a `constexpr` / `explicit` ctor gets.
bool member_is_ctor_template(const Node& member, const Node** ctor_out,
                             const Node** tparams_out) {
    auto is_ctor = [](const Node& n) {
        return n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl;
    };
    // The constructor under `n`, through a `DeclModifierList`.
    auto ctor_in = [&](const Node& n) -> const Node* {
        if (is_ctor(n)) return &n;
        if (n.kind != NodeKind::DeclModifierList) return nullptr;
        for (const auto& mc : n.children)
            if (mc && is_ctor(*mc)) return mc.get();
        return nullptr;
    };
    const Node* ctor = nullptr;
    const Node* tparams = nullptr;
    if (is_constructor_specialization(member)) return false;
    if (member.kind == NodeKind::TemplateDecl) {
        for (const auto& tc : member.children) {
            if (!tc) continue;
            if (tc->kind == NodeKind::TemplateParamList) tparams = tc.get();
            else if (const Node* c = ctor_in(*tc)) ctor = c;
        }
        if (!ctor) return false;
    } else {
        ctor = ctor_in(member);
        if (!ctor) return false;
        bool abbreviated = false;
        for (const auto& part : ctor->children) {
            if (part && part->kind == NodeKind::ParamList
                && has_placeholder_parameters(*part)) {
                abbreviated = true;
                break;
            }
        }
        if (!abbreviated) return false;
    }
    if (ctor_out) *ctor_out = ctor;
    if (tparams_out) *tparams_out = tparams;
    return true;
}

bool class_declares_ctor_template(const Class* cls) {
    if (!cls || !cls->ast_back) return false;
    const Node* class_body = nullptr;
    for (const auto& c : cls->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return false;
    for (const auto& member : class_body->children) {
        if (member && member_is_ctor_template(*member)) return true;
    }
    return false;
}

bool ctor_template_provably_unguarded(const Node& member, bool but_clause) {
    auto is_ctor = [](const Node& n) {
        return n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl;
    };
    // Does `t` name one of the template's own parameters?
    std::function<bool(const Node&, const std::vector<std::string_view>&)>
        mentions = [&](const Node& t, const std::vector<std::string_view>& names) {
            if (t.kind == NodeKind::NameRef) {
                for (std::string_view n : names) {
                    if (t.text == n) return true;
                }
            }
            for (const auto& c : t.children) {
                if (c && mentions(*c, names)) return true;
            }
            return false;
        };
    auto ctor_unguarded = [&](const Node& ctor,
                              const std::vector<std::string_view>& names) {
        for (const auto& part : ctor.children) {
            if (!part) continue;
            switch (part->kind) {
            case NodeKind::NameRef:
            case NodeKind::MemInitList:
            case NodeKind::Block:
                continue;
            case NodeKind::ParamList:
                for (const auto& pd : part->children) {
                    if (!pd) continue;
                    if (pd->kind == NodeKind::VariadicEllipsis) continue;
                    if (pd->kind != NodeKind::ParamDecl) return false;
                    // type [name] [default]: a default argument whose
                    // parameter TYPE is dependent is a SFINAE guard
                    // (`enable_if_t<…>* = nullptr`); `int = 0` is not.
                    const bool has_default = pd->children.size() > 2
                        || (pd->children.size() == 2 && pd->children[1]
                            && pd->children[1]->kind != NodeKind::NameRef);
                    if (has_default && (!pd->children[0]
                                        || mentions(*pd->children[0], names))) {
                        return false;
                    }
                }
                continue;
            default:
                return false;   // a requires-clause, noexcept, … : unread
            }
        }
        return true;
    };
    const Node* ctor = nullptr;
    bool params_plain = true;
    bool other = false;
    std::vector<std::string_view> names;
    for (const auto& tc : member.children) {
        if (!tc) continue;
        if (tc->kind == NodeKind::TemplateParamList) {
            for (const auto& tp : tc->children) {
                if (!tp) continue;
                // An unconstrained type parameter (a pack too) with
                // no default; anything else may be a guard.
                if (tp->kind != NodeKind::TemplateTypeParam
                    || tp->children.size() != 1 || !tp->children[0]
                    || tp->children[0]->kind != NodeKind::NameRef) {
                    params_plain = false;
                    continue;
                }
                names.push_back(tp->children[0]->text);
            }
            continue;
        }
        if (is_ctor(*tc)) { ctor = tc.get(); continue; }
        if (tc->kind == NodeKind::DeclModifierList) {
            for (const auto& mc : tc->children) {
                if (mc && is_ctor(*mc)) ctor = mc.get();
            }
            continue;
        }
        if (but_clause && tc->kind == NodeKind::RequiresClause) continue;
        other = true;
    }
    return !ctor || (params_plain && !other && ctor_unguarded(*ctor, names));
}

bool ctor_templates_provably_unguarded(const Class* cls) {
    if (!cls || !cls->ast_back) return false;
    const Node* class_body = nullptr;
    for (const auto& c : cls->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return false;
    for (const auto& member : class_body->children) {
        if (!member) continue;
        // A requires-clause the parser left unfolded at class-body level
        // (`TemplateParamList` + `requires` loose in the body): unread.
        if (member->kind == NodeKind::TemplateParamList) return false;
        if (member->kind != NodeKind::TemplateDecl || is_constructor_specialization(*member)) continue;
        if (!ctor_template_provably_unguarded(*member)) return false;
    }
    return true;
}

bool ctor_template_is_explicit(const Node& member, const target::TargetInfo& ti, bool* conditional) {
    for (const auto& tc : member.children) {
        if (!tc || tc->kind != NodeKind::DeclModifierList) continue;
        for (std::size_t k = 0; k < tc->children.size(); ++k) {
            const Node* m = tc->children[k].get();
            if (!m || m->kind != NodeKind::TokenKw || m->keyword_id != KeywordId::Explicit)
                continue;
            // The declaration itself is the last child.
            const Node* cond = k + 2 < tc->children.size() && tc->children[k + 1]
                    && tc->children[k + 1]->kind != NodeKind::TokenKw ? tc->children[k + 1].get() : nullptr;
            if (conditional) *conditional = cond != nullptr;
            if (!cond || !semantics::explicit_condition_is_false(*cond, ti)) return true;
        }
    }
    return false;
}

void count_ctor_templates_by_explicitness(const Class* cls,
                                          std::size_t& explicit_n,
                                          std::size_t& plain_n, const target::TargetInfo& ti) {
    explicit_n = plain_n = 0;
    if (!cls || !cls->ast_back) return;
    const Node* class_body = nullptr;
    for (const auto& c : cls->ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { class_body = c.get(); break; }
    }
    if (!class_body) return;
    auto is_ctor = [](const Node& n) {
        return n.kind == NodeKind::CtorDef || n.kind == NodeKind::CtorDecl;
    };
    for (const auto& member : class_body->children) {
        if (!member || member->kind != NodeKind::TemplateDecl || is_constructor_specialization(*member)) continue;
        for (const auto& tc : member->children) {
            if (!tc) continue;
            if (is_ctor(*tc)) { ++plain_n; continue; }
            if (tc->kind != NodeKind::DeclModifierList) continue;
            for (const auto& mc : tc->children) {
                if (!mc || !is_ctor(*mc)) continue;
                if (ctor_template_is_explicit(*member, ti)) ++explicit_n;
                else ++plain_n;
            }
        }
    }
}

// #544 — is a one-step user-defined conversion from `at` to class
// `cls` available? Mirrors the shapes `Lowerer::convert_arg_via_ctor`
// is willing to actually emit (scalar / pointer / array-decay source,
// a ctor with a runtime body, exact pointer type), so a candidate the
// picker crowns here is always one the lowerer can then convert for.
// The depth gate implements [over.best.ics]/4: the argument of a
// user-defined conversion never gets a second one, and it also keeps
// a mutually-convertible pair (`A(const B&)` / `B(const A&)`) from
// recursing.
namespace {
thread_local int g_udc_probe_depth = 0;

// Is `base` a (direct or indirect, virtual or not) base class of
// `derived`?  Deliberately a local BFS rather than the Lowerer's
// `path_to_subobject`: the scorer only needs the yes/no, and a
// scoring header has no business depending on subobject LAYOUT.
// Ambiguity is not consulted for the same reason — an ambiguous base
// is ill-formed either way, and the argument-emitting side (which
// does use `path_to_subobject`) is where that has to be decided.
bool class_has_base(const Class* derived, const Class* base) {
    if (!derived || !base || derived == base) return false;
    std::vector<const Class*> work{derived};
    std::vector<const Class*> seen;
    while (!work.empty()) {
        const Class* c = work.back();
        work.pop_back();
        if (!c) continue;
        if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
        seen.push_back(c);
        if (seen.size() > 256) return false;  // malformed-graph backstop
        for (const Class* b : c->bases) {
            if (b == base) return true;
            work.push_back(b);
        }
        for (const Class* vb : c->virtual_subobjects) {
            if (vb == base) return true;
            work.push_back(vb);
        }
    }
    return false;
}

// #2716 — is `from` -> `to` (both pointer types) the [conv.ptr]/3
// conversion of a pointer to a class into a pointer to one of its
// bases? Yes/no only, like `class_has_base`: ambiguity is decided by
// the emitting side (`convert_arg_via_ctor`, `path_to_subobject`).
bool pointer_converts_derived_to_base(const Type* from, const Type* to) {
    if (!from || !to || from->kind != TypeKind::Pointer
        || to->kind != TypeKind::Pointer) return false;
    const Type* fp = from->pointee;
    const Type* tp = to->pointee;
    return fp && tp && fp->kind == TypeKind::Struct
        && tp->kind == TypeKind::Struct
        && class_has_base(fp->class_def, tp->class_def);
}
}  // namespace

bool ctor_param_takes_pointer_as_bool(TypePtr param_t) {
    if (param_t && param_t->kind == TypeKind::Reference) {
        param_t = param_t->pointee;
    }
    return param_t && param_t->kind == TypeKind::Bool;
}

static bool has_converting_ctor(const ::target::TargetInfo& ti, Class* cls,
                                const TypePtr& at) {
    if (!cls || !at || g_udc_probe_depth > 0) return false;
    TypePtr probe = at;
    switch (probe->kind) {
        case TypeKind::Int:
        case TypeKind::Bool:
        case TypeKind::Float:
        case TypeKind::Pointer:
            break;
        case TypeKind::Array: {
            // #3114 — [conv.array]: an array argument reaches the class
            // through a converting constructor taking a pointer to its
            // element (`string_view(const char*)` for a forwarded
            // `const char (&)[N]`, `SV(const char*)` for `char buf[5]`).
            // The arena interns, so such a parameter's type IS the
            // decayed argument type; probe with it.
            TypePtr decayed = nullptr;
            for (Function* m : cls->methods) {
                if (!m || !m->is_constructor || m->params.size() < 2
                    || !m->params[1] || !m->params[1]->type) continue;
                TypePtr p = m->params[1]->type;
                if (p->kind == TypeKind::Reference) p = p->pointee;
                if (p && p->kind == TypeKind::Pointer
                    && p->pointee == probe->array.elem) {
                    decayed = p;
                    break;
                }
            }
            if (!decayed) return false;
            probe = decayed;
            break;
        }
        default:
            // Everything else stays rejected.
            return false;
    }
    ++g_udc_probe_depth;
    // #1062 — this probe answers "is there an IMPLICIT conversion from
    // `at` to `cls`" for the argument scorer, i.e. a copy-init
    // context; an `explicit` ctor is not a candidate there, and
    // crowning an outer ctor on the strength of one only to have
    // `convert_arg_via_ctor` refuse it later would leave the argument
    // raw. Keep the mirror exact.
    Function* c = pick_constructor_by_types(ti, cls, {probe}, /*allow_udc=*/false,
                                            /*allow_explicit=*/false);
    --g_udc_probe_depth;
    if (!c || !ctor_has_runtime_body(c)) return false;
    TypePtr cp = c->params.size() > 1 && c->params[1]
                     ? c->params[1]->type : TypePtr{};
    // Same exactness rule `convert_arg_via_ctor` enforces: a pointer
    // argument only feeds a ctor taking that EXACT pointer type, so a
    // catch-all `C(void*)` can't swallow every unrelated pointer.
    // #2716 — and the [conv.ptr]/3 derived-to-base pointer conversion
    // `convert_arg_via_ctor` accepts in front of a converting ctor
    // taking a pointer to a base by value.
    if (probe->kind == TypeKind::Pointer && cp != probe
        && !(cp && cp->kind == TypeKind::Pointer
             && function_pointer_type_compatible(probe->pointee, cp->pointee))
        && !(cp && cp->kind == TypeKind::Pointer
             && pointer_converts_derived_to_base(probe, cp))
        && !(c->params.size() == 1 && ctor_has_c_ellipsis(*c))
        && !ctor_param_takes_pointer_as_bool(cp)) return false;
    return true;
}

// #1920 — could a NON-explicit constructor TEMPLATE of `cls` take a
// single argument of an arbitrary CLASS type? Read from the declared
// pattern (the specialisation does not exist until something deduces
// it): the first parameter must BE one of the template's own type
// parameters (`F`, `F&&`, `const F&`), which [temp.deduct.call]/2-3
// deduces from any class argument, and every later parameter must be
// defaulted or a pack. A template-id, pointer or non-dependent first
// parameter answers "no" — deducing it from an unrelated class needs
// more than this reader knows, and "no" only keeps the pre-#1920
// verdict. A requires-clause is NOT read: the emitter's deduce-and-
// instantiate rescue (`convert_arg_via_ctor`) decides it and refuses
// the conversion loudly when it does not hold.
static bool ctor_template_deduces_from_class_arg(const ::target::TargetInfo& ti,
                                                 const Node& tmpl) {
    std::vector<std::string_view> type_params;
    const Node* inner = nullptr;
    for (const auto& c : tmpl.children) {
        if (!c) continue;
        if (c->kind == NodeKind::TemplateParamList) {
            for (const auto& tp : c->children) {
                if (tp && tp->kind == NodeKind::TemplateTypeParam
                    && !tp->children.empty() && tp->children[0]
                    && tp->children[0]->kind == NodeKind::NameRef) {
                    type_params.push_back(tp->children[0]->text);
                }
            }
            continue;
        }
        inner = c.get();
    }
    if (!inner) return false;
    if (inner->kind == NodeKind::DeclModifierList) {
        // `explicit` (but not `explicit(false)`) takes the template out
        // of a copy-initialisation's candidate set ([over.match.copy]/1).
        const Node& dml = *inner;
        for (std::size_t k = 0; k < dml.children.size(); ++k) {
            const Node* m = dml.children[k].get();
            if (!m || m->kind != NodeKind::TokenKw
                || m->keyword_id != KeywordId::Explicit) {
                continue;
            }
            if (k + 1 < dml.children.size() && dml.children[k + 1]
                && semantics::explicit_condition_is_false(
                       *dml.children[k + 1], ti)) {
                continue;
            }
            return false;
        }
        inner = dml.children.empty() ? nullptr : dml.children.back().get();
        if (!inner) return false;
    }
    if (inner->kind != NodeKind::CtorDef && inner->kind != NodeKind::CtorDecl) {
        return false;
    }
    if (inner->children.size() < 2 || !inner->children[1]
        || inner->children[1]->kind != NodeKind::ParamList) {
        return false;
    }
    const Node* first = nullptr;
    std::size_t k = 0;
    for (const auto& pd : inner->children[1]->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (k++ == 0) {
            first = pd.get();
            continue;
        }
        const bool has_default = pd->children.size() >= 3 && pd->children[2];
        if (!has_default && !pd->is_pack) return false;
    }
    if (!first || first->is_pack || first->children.empty()) return false;
    const Node* t = first->children[0].get();
    while (t && (t->kind == NodeKind::ReferenceType
                 || t->kind == NodeKind::QualifiedType)
           && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->kind != NodeKind::NameRef) return false;
    for (std::string_view name : type_params) {
        if (t->text == name) return true;
    }
    return false;
}

// #1920 — [over.ics.user] / [class.conv.ctor]: is an argument of CLASS
// type `arg_type` converted to the UNRELATED class `cls` by one of
// `cls`'s own converting constructors? The class-argument twin of
// `has_converting_ctor` above (which takes only scalar / pointer
// sources): a concrete non-explicit ctor whose parameter names the
// argument's class (or a base of it — the exactness rule
// `convert_arg_via_ctor` enforces, #516), or a non-explicit ctor
// template whose parameter is deduced from the argument itself
// (`template<class F> function(F)`). Related classes (same, base,
// derived) are a copy or a slice, never this conversion.
static bool class_arg_has_converting_ctor(const ::target::TargetInfo& ti,
                                          Class* cls,
                                          const TypePtr& arg_type) {
    if (!cls || !arg_type || g_udc_probe_depth > 0) return false;
    TypePtr at = arg_type;
    if (at->kind == TypeKind::Reference) at = at->pointee;
    if (!at || at->kind != TypeKind::Struct || !at->class_def) return false;
    Class* acls = at->class_def;
    if (acls == cls || class_has_base(acls, cls) || class_has_base(cls, acls)) {
        return false;
    }
    ++g_udc_probe_depth;
    Function* c = pick_constructor_by_types(ti, cls, {arg_type}, /*allow_udc=*/false,
                                            /*allow_explicit=*/false);
    --g_udc_probe_depth;
    if (c && ctor_has_runtime_body(c) && c->params.size() > 1 && c->params[1]) {
        TypePtr cp = c->params[1]->type;
        if (cp && cp->kind == TypeKind::Reference) cp = cp->pointee;
        if (cp && cp->kind == TypeKind::Struct && cp->class_def
            && (cp->class_def == acls || class_has_base(acls, cp->class_def))) {
            return true;
        }
    }
    if (!cls->ast_back) return false;
    for (const auto& bc : cls->ast_back->children) {
        if (!bc || bc->kind != NodeKind::ClassBody) continue;
        for (const auto& mc : bc->children) {
            if (mc && mc->kind == NodeKind::TemplateDecl && !is_constructor_specialization(*mc)
                && ctor_template_deduces_from_class_arg(ti, *mc)) {
                return true;
            }
        }
    }
    return false;
}

// Is `param` a `T&`? Such a reference binds no temporary that a conversion
// makes ([dcl.init.ref]/5.3). The IR type carries no cv, so the spelling is read.
static bool is_nonconst_lvalue_ref_param(const Variable& param) {
    if (!param.type || param.type->kind != TypeKind::Reference || param.type->ref_is_rvalue
        || !param.ast_back || param.ast_back->children.empty() || !param.ast_back->children[0]) return false;
    const Node& r = *param.ast_back->children[0];
    return r.kind == NodeKind::ReferenceType && r.punct_id == PunctuatorId::Amp
        && !r.children.empty() && r.children[0]
        && !value_category::is_const_qualified_type(r.children[0].get());
}

// The parameter's declared type AST, with `const` / `&` / `&&`
// peeled — the spelling, as opposed to the lowered `Variable::type`.
// #1314 hoisted it out of `ctor_param_score`'s `!pt` fallback block:
// the `nullptr_t` arm below needs it whether or not the type lowered.
static const Node* param_type_ast_peeled(const Variable& pv) {
    if (!pv.ast_back || pv.ast_back->children.empty()
        || !pv.ast_back->children[0]) {
        return nullptr;
    }
    const Node* pty = pv.ast_back->children[0].get();
    // Peel QualifiedType (const / volatile) + ReferenceType.
    while (pty && (pty->kind == NodeKind::QualifiedType
                   || pty->kind == NodeKind::ReferenceType)) {
        if (pty->children.empty()) break;
        pty = pty->children[0].get();
    }
    return pty;
}

// A type-id node with its alias names resolved (`using BP = B*;` → the
// `B*` node). Null when a name does not resolve (a dependent name, an
// unresolved one): the caller then answers "unknown".
const Node* peel_type_alias_node(const Node* t) {
    for (int hop = 0; t && hop < 32; ++hop) {
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName)
            return t;
        if (t->is_dependent) return nullptr;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back())
            d = t->children.back()->resolved_decl;
        if (!d || !d->ast_node) return nullptr;
        t = ast_helpers::alias_target_of(*d->ast_node);
    }
    return nullptr;
}

// #2511 — does a declared type name `std::nullptr_t` (`cv
// std::nullptr_t`, a reference to it, `decltype(nullptr)`, an alias of
// any of them)? Its lowered type is the `void*` carrier (#1314), so the
// question is read off the declaration, aliases resolved.
bool names_nullptr_t(const Node* t) {
    for (int hop = 0; t && hop < 64; ++hop) {
        t = peel_type_alias_node(t);
        if (!t) return false;
        if (t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::ReferenceType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::BuiltinType)
            return t->keyword_id == KeywordId::Nullptr;
        return t->kind == NodeKind::DecltypeExpr && !t->children.empty()
            && t->children[0] && t->children[0]->kind == NodeKind::NullPtrLit;
    }
    return false;
}

// Does an object of type `t`, declared with the type `decl`, hold a
// `std::nullptr_t`, or an array of them?
bool stores_nullptr_t(TypePtr t, const Node* decl) {
    for (; t && t->kind == TypeKind::Array; t = t->array.elem) {
        decl = peel_type_alias_node(decl);
        while (decl && decl->kind == NodeKind::QualifiedType && !decl->children.empty())
            decl = peel_type_alias_node(decl->children[0].get());
        if (!decl || decl->kind != NodeKind::ArrayType || decl->children.empty()) return false;
        decl = decl->children[0].get();
    }
    return t && t->kind == TypeKind::Pointer && !t->member_of && t->pointee
        && t->pointee->kind == TypeKind::Void && names_nullptr_t(decl);
}

// Does `pty` spell `std::nullptr_t`? CB-130 residual / #1314.
//
// `nullptr_t` is a DISTINCT type ([basic.fundamental]/16), but cpplet's
// IR has no kind for it: since #1314 it lowers to the `Pointer(Void)`
// carrier the `nullptr` literal itself already used, so the structural
// `pt->kind == at->kind` comparison further down cannot tell a
// `nullptr_t` parameter from a `void*` one — and [conv.ptr] converts a
// null pointer CONSTANT to `nullptr_t`, never an arbitrary `T*`. The
// type identity therefore has to be read off the SPELLING, which is
// what this does; before #1314 the same test lived inside the `!pt`
// AST-fallback block and was reachable only because `nullptr_t` had no
// IR type at all. Leaving it there once the type lowered let
// `basic_string(nullptr_t) = delete` (std/string:367) score the same 60
// as `basic_string(const char*)` for a `const char*` argument, and
// `string r(p)` inside `to_string` was rejected as a call to a deleted
// constructor.
//
// Three spellings reach here: the `<cstddef>` alias (a NameRef, or the
// last component of a `std::nullptr_t` QualifiedName, resolving to a
// `using nullptr_t = decltype(nullptr);`), the inline `decltype(nullptr)`,
// and the `BuiltinType(Nullptr)` sentinel the semantic side substitutes
// (deduce_expressions.cpp `infer_type`, overload_types.cpp `nullptr_t_builtin_node`).
static bool is_nullptr_t_type_ast(const Node* pty) {
    if (!pty) return false;
    if (pty->kind == NodeKind::BuiltinType) {
        return pty->keyword_id == KeywordId::Nullptr;
    }
    auto is_decltype_nullptr = [](const Node* t) {
        return t && t->kind == NodeKind::DecltypeExpr
            && !t->children.empty() && t->children[0]
            && t->children[0]->kind == NodeKind::NullPtrLit;
    };
    if (is_decltype_nullptr(pty)) return true;
    const Node* nr = pty;
    if (nr->kind == NodeKind::QualifiedName && !nr->children.empty()
        && nr->children.back()) {
        nr = nr->children.back().get();
    }
    if (!nr || nr->kind != NodeKind::NameRef) return false;
    const Declaration* d = nr->resolved_decl;
    // A qualified spelling (`std::nullptr_t`) is pinned on the
    // QualifiedName itself, not on its last component: unread, the
    // parameter was a plain `void*` that every decayed string literal
    // reached (`C(std::nullptr_t)` beside `C(std::string)` took
    // `C("ab")`).
    if (!d && pty != nr) d = pty->resolved_decl;
    if (!d || !d->ast_node) return false;
    if (d->ast_node->kind != NodeKind::UsingAliasDecl) return false;
    if (d->ast_node->children.size() < 2) return false;
    // Strip aliases / qualifiers conservatively — at most one level
    // here. The pattern we care about is exactly `decltype(nullptr)`
    // as the alias target.
    return is_decltype_nullptr(d->ast_node->children[1].get());
}

Function* closure_call_operator_of_type(const Class* cls, const Type* fnt);

// #2160 r2 — the ONE answer to "which conversion function converts an
// object of class `cls` to the scalar type `dst`" (see the header).
// Asked by BOTH the viability question (`ctor_param_score`'s UDC tier)
// and the emitter (`Lowerer::apply_user_conversion`'s scalar arm), so
// a constructor is never selected through a conversion the emitter
// cannot run (#1052).
static bool conversion_fn_name(std::string_view n) {
    return n.size() > 9 && n.substr(0, 9) == "operator "
           && n != "operator()" && n != "operator="
           && n.rfind("operator new", 0) != 0
           && n.rfind("operator delete", 0) != 0;
}

// Does the class body declare a conversion function template that yields any type: `operator T()`,
// `operator const T&()`?
static bool template_has_plain_explicit(const Node& template_decl);
static bool class_converts_to_any_type(const Class& cls) {
    if (!cls.ast_back) return false;
    const auto yields_a_parameter = [](const Node& member) {
        const Node* const fn = template_wrapped_decl(member);
        if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl) || fn->children.size() < 2
            || !fn->children[1] || fn->children[1]->kind != NodeKind::OperatorName
            || fn->children[1]->children.empty() || template_has_plain_explicit(member)) return false;
        const Node* t = fn->children[1]->children[0].get();
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType) && !t->children.empty())
            t = t->children[0].get();
        const Node* const params = member.children.empty() ? nullptr : member.children[0].get();
        return t && t->kind == NodeKind::NameRef && params
            && std::any_of(params->children.begin(), params->children.end(), [&](const NodePtr& p) {
                   return p && p->kind == NodeKind::TemplateTypeParam && !p->is_pack && !p->children.empty()
                       && p->children[0] && p->children[0]->text == t->text; });
    };
    for (const NodePtr& c : cls.ast_back->children)
        if (c && c->kind == NodeKind::ClassBody)
            for (const NodePtr& m : c->children)
                if (m && m->kind == NodeKind::TemplateDecl && yields_a_parameter(*m)) return true;
    return false;
}

// #2421 — does an object of class `src` (or of a base) convert to class
// `dst` through a non-explicit conversion function returning
// `dst` or a reference to it ([over.match.copy]/1.2)?
bool class_converts_to_class(const Class* src, const Class* dst) {
    if (!src || !dst) return false;
    if (class_converts_to_any_type(*src)) return true;
    for (const Function* m : src->methods) {
        if (!m || m->is_explicit || !m->return_type || !conversion_fn_name(m->name))
            continue;
        TypePtr rt = m->return_type;
        if (rt->kind == TypeKind::Reference && rt->pointee) rt = rt->pointee;
        // A result of a class derived from `dst` initialises it as well.
        if (rt->kind == TypeKind::Struct && rt->class_def
            && (rt->class_def == dst || class_is_base_of(dst, rt->class_def))) return true;
    }
    for (std::size_t i = 0; i < src->fields.size() && i < src->field_origin.size(); ++i) {
        const Class* b = src->field_origin[i];
        if (b && b != src && src->fields[i].type
            && src->fields[i].type->kind == TypeKind::Struct
            && src->fields[i].type->class_def == b
            && class_converts_to_class(b, dst))
            return true;
    }
    return false;
}

static bool scalar_type_kind(const TypePtr& t) {
    return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool
                 || t->kind == TypeKind::Float
                 || t->kind == TypeKind::Pointer);
}

// Destination IDENTITY (interned types; `Int` by KIND — #2300 T3: `long`
// and `long long` are two destinations on every target — a bit-field's
// width not counted, a pointer by its pointee's identity) —
// `contextual_convert`'s `same_destination`, plus pointers.
static bool same_scalar_destination(const TypePtr& a, const TypePtr& b) {
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind || a->member_of != b->member_of) return false;
    if (a->kind == TypeKind::Int) return same_int_kind_identity(a, b);
    if (a->kind == TypeKind::Float) return a->float_.kind == b->float_.kind;
    if (a->kind == TypeKind::Bool) return true;
    if (a->kind == TypeKind::Pointer) {
        return a->pointee && b->pointee
               && same_scalar_destination(a->pointee, b->pointee);
    }
    return false;
}

bool is_unscoped_enumeration(const TypePtr& t) {
    return t->enum_of && static_cast<const Node*>(t->enum_of)->keyword_id != KeywordId::Class;
}

// Not provably two enumerations: the tags are the declarations, and one
// enumeration may have several (an opaque one, the member of an instance).
static bool maybe_same_enumeration(TypePtr a, TypePtr b) {
    if (a->enum_of == b->enum_of) return true;
    if (!a->enum_of || !b->enum_of) return false;
    const Node* an = ast_helpers::enum_decl_parts(*static_cast<const Node*>(a->enum_of)).name;
    const Node* bn = ast_helpers::enum_decl_parts(*static_cast<const Node*>(b->enum_of)).name;
    return !an || !bn || an->text == bn->text;
}

int second_standard_conversion_rank(const ::target::TargetInfo& ti,
                                    const TypePtr& from, const TypePtr& to) {
    if (!scalar_type_kind(from) || !scalar_type_kind(to)) return 0;
    // A scoped enumeration converts to itself only (#2591).
    if (from->enum_of && !is_unscoped_enumeration(from) && !maybe_same_enumeration(from, to))
        return 0;
    if (same_scalar_destination(from, to)) return kScalarConvExact;
    // A pointer to member (an `Int` or a function pointer here) converts to
    // `bool` and to no other scalar, and none converts to it ([conv.bool],
    // [conv.mem]).
    if ((from->member_of == nullptr) != (to->member_of == nullptr)) {
        return from->member_of && to->kind == TypeKind::Bool ? kScalarConvPointerToBool : 0;
    }
    const bool fa = from->kind != TypeKind::Pointer;
    const bool ta = to->kind != TypeKind::Pointer;
    if (fa && ta) {
        // [conv.prom]: an integer type to ITS promoted type — the ONE
        // rule (arith_conv.h `promoted_int_kind_of` → semantics'
        // `promoted_int_kind` / `promoted_bit_field_kind`, an unfixed
        // enumeration by its range) on the module's target, never "a
        // width below 32 to a 32-bit int" (#2300 T3); [conv.fpprom]:
        // `float` to `double`.
        if (to->kind == TypeKind::Int && !to->int_.field_bits
            && !to->int_.has_enum_promotion) {
            const std::optional<::target::IntKind> p =
                promoted_int_kind_of(ti, from);
            if (p && *p == to->int_.kind) return kScalarConvPromotion;
        }
        if (from->kind == TypeKind::Float && to->kind == TypeKind::Float
            && from->float_.kind == ::target::FloatKind::Float
            && to->float_.kind == ::target::FloatKind::Double) {
            return kScalarConvPromotion;
        }
        return kScalarConvConversion;
    }
    // [conv.bool] — a pointer to `bool`, ranked below every other
    // conversion ([over.ics.rank]/4.1).
    if (!fa && to->kind == TypeKind::Bool) return kScalarConvPointerToBool;
    // H5 r1 — [conv.ptr]/2-3: an object pointer to `void*`, a pointer
    // to a derived class to a pointer to its base. Any other pointer
    // pair, or an arithmetic value to a pointer, is no conversion here.
    if (!fa && !ta && from->pointee && to->pointee) {
        const TypePtr& fp = from->pointee;
        const TypePtr& tp = to->pointee;
        if (tp->kind == TypeKind::Void && fp->kind != TypeKind::Function) {
            return kScalarConvConversion;
        }
        if (fp->kind == TypeKind::Struct && tp->kind == TypeKind::Struct
            && fp->class_def && tp->class_def
            && class_has_base(fp->class_def, tp->class_def)) {
            return kScalarConvConversion;
        }
    }
    return 0;
}

// #2534 — the ENUMERATION a conversion function's declared return type
// names (through cv, a reference and pinned type aliases), or null. The
// IR lowers an enumeration onto its underlying integer / `bool` type, so
// `operator E()` of an `enum E : bool` and `operator bool()` share ONE
// IR return type while naming two different conversion functions
// ([class.conv.fct]/1: the conversion-function-id is `operator` +
// the type): a nearer class's `operator E` must not hide a base's
// `operator bool` ([class.member.lookup] hides by NAME).
static const Node* conversion_declared_enum(const Function* m) {
    const Node* t = m ? m->ret_type_ast : nullptr;
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::ReferenceType) {
            t = t->children.empty() ? nullptr : t->children.back().get();
            continue;
        }
        if (t->kind != NodeKind::NameRef
            && t->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty()
            && t->children.back()) {
            d = t->children.back()->resolved_decl;
        }
        if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
            return d->ast_node;
        }
        const Node* next = value_category::alias_hop_through_pin(t);
        if (!next) return nullptr;
        t = next;
    }
    return nullptr;
}

// #2770 — the cv-qualifiers a conversion function's declared return
// type carries at EVERY level, outermost first: one entry per pointer
// level plus the final pointee / referent (`const A&` -> {const},
// `A&` -> {}, `int* const` -> {const, -}, `const int*` -> {-, const}).
// The IR `Type` has no const bit (#1435), so `operator const A&()`
// and `operator A&()` share ONE IR return type while naming two
// different conversion functions ([class.conv.fct]/1: the
// conversion-type-ids denote different types) — a nearer class's one
// must not hide a base's, and overload resolution then decides by the
// implicit object parameter. Type aliases are peeled through their
// pinned declaration; a cv applied to a reference is ignored
// ([dcl.ref]/1), so the reference itself contributes no entry (the IR
// type already tells `A&` from `A&&` from `A`).
static std::vector<unsigned> conversion_declared_cv(const Function* m) {
    return declared_cv_levels(m ? m->ret_type_ast : nullptr);
}

std::vector<unsigned> declared_cv_levels(const Node* t) {
    std::vector<unsigned> out;
    unsigned cur = 0;
    for (int hop = 0; t && hop < 32; ++hop) {
        if (t->kind == NodeKind::QualifiedType) {
            if (t->keyword_id == KeywordId::Const) cur |= 1u;
            if (t->keyword_id == KeywordId::Volatile) cur |= 2u;
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::ReferenceType) {
            cur = 0;
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::PointerType || t->kind == NodeKind::ArrayType) {
            out.push_back(cur);
            cur = 0;
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (const Node* next = value_category::alias_hop_through_pin(t)) {
            t = next;
            continue;
        }
        break;
    }
    out.push_back(cur);
    return out;
}

// One hiding key of a conversion function: its IR return type plus the
// enumeration it names (see `conversion_declared_enum`) plus the cv it
// declares at every level (see `conversion_declared_cv`).
struct ConvDestKey {
    TypePtr type;
    const Node* enum_decl = nullptr;
    std::vector<unsigned> cv;
};
static ConvDestKey conversion_dest_key(const Function* m) {
    return {m->return_type, conversion_declared_enum(m),
            conversion_declared_cv(m)};
}
static bool same_conversion_name(const ConvDestKey& k, const Function* m) {
    return (k.type == m->return_type
            || same_scalar_destination(k.type, m->return_type))
           && k.enum_decl == conversion_declared_enum(m)
           && k.cv == conversion_declared_cv(m);
}

std::vector<Function*> conversion_functions_in_hierarchy(const Class* cls) {
    std::vector<Function*> out;
    std::vector<const Class*> tier{cls};
    std::vector<const Class*> visited{cls};
    std::vector<ConvDestKey> seen;
    for (int guard = 0; cls && !tier.empty() && guard < 32; ++guard) {
        std::vector<const Class*> next;
        std::vector<ConvDestKey> tier_dests;
        for (const Class* c : tier) {
            for (Function* m : c->methods) {
                if (!m || m->owning_class != c || !m->return_type
                    || !conversion_fn_name(m->name)) {
                    continue;
                }
                bool hidden = false;
                for (const ConvDestKey& d : seen) {
                    if (same_conversion_name(d, m)) {
                        hidden = true;
                        break;
                    }
                }
                if (hidden) continue;
                tier_dests.push_back(conversion_dest_key(m));
                out.push_back(m);
            }
            for (const Class* b : c->bases) {
                if (!b) continue;
                if (std::find(visited.begin(), visited.end(), b)
                    != visited.end()) {
                    continue;
                }
                visited.push_back(b);
                next.push_back(b);
            }
        }
        for (const ConvDestKey& d : tier_dests) seen.push_back(d);
        tier = std::move(next);
    }
    return out;
}

ScalarConversionPick pick_scalar_conversion(const ::target::TargetInfo& ti,
                                            const Class* cls,
                                            const TypePtr& dst,
                                            bool allow_explicit,
                                            bool src_const) {
    ScalarConversionQuery q(ti);
    q.cls = cls;
    q.dst = dst;
    q.allow_explicit = allow_explicit;
    q.src_const = src_const;
    return pick_scalar_conversion(q);
}

// One viable candidate of `pick_scalar_conversion`.
struct ScalarConvCand {
    Function* fn = nullptr;
    int rank = 0;
    bool is_template = false;
    TypePtr yields;
};

// [over.match.best]/2.1 on the IMPLICIT OBJECT argument alone: +1 when
// `a` binds the source better than `b`, -1 worse, 0 indistinguishable.
// [over.ics.rank]/3.2.3 first — only between two REF-QUALIFIED
// functions, the one whose qualifier matches the source's category
// (`&&` for an rvalue, `&` for an lvalue) — then /3.2.6: on a
// non-const source the less cv-qualified binding (`S&` over `const
// S&`).
static int implicit_object_compare(const Function* a, const Function* b,
                                   int src_category) {
    using RQ = Function::RefQualifier;
    // H5 r2 — an UNKNOWN category (0) decides nothing here: the pair
    // stays a tie (`unproven` when both yield one type), never ranked
    // as if the source were an lvalue.
    if (src_category != 0 && a->ref_qualifier != RQ::None
        && b->ref_qualifier != RQ::None
        && a->ref_qualifier != b->ref_qualifier) {
        const RQ want = src_category == 2 ? RQ::Rvalue : RQ::Lvalue;
        if (a->ref_qualifier == want) return 1;
        if (b->ref_qualifier == want) return -1;
    }
    const unsigned acv = (a->is_const_method ? 1u : 0u)
        | (a->ast_back && a->ast_back->is_volatile_method ? 2u : 0u);
    const unsigned bcv = (b->is_const_method ? 1u : 0u)
        | (b->ast_back && b->ast_back->is_volatile_method ? 2u : 0u);
    if (acv != bcv) {
        if ((acv & bcv) == acv) return 1;
        if ((acv & bcv) == bcv) return -1;
    }
    return 0;
}

static bool scalar_conv_better(const ScalarConvCand& a,
                               const ScalarConvCand& b,
                               const ScalarConversionQuery& q) {
    const int o = implicit_object_compare(a.fn, b.fn, q.src_category);
    if (o != 0) return o > 0;
    if (a.rank != b.rank) return a.rank > b.rank;
    // [over.ics.rank]/4.3 (C++23, #2571), the conversion-function
    // direction: to a floating `dst`, a function yielding the floating
    // type of `dst`'s own conversion rank (`operator double` at a
    // `_Float64`) is better than one yielding any other arithmetic type
    // (`operator float`).
    if (a.rank == kScalarConvConversion && q.dst
        && q.dst->kind == TypeKind::Float) {
        const auto equal_rank = [&](const TypePtr& y) {
            return y && y->kind == TypeKind::Float
                   && semantics::equal_floating_conversion_rank(
                          y->float_.kind, q.dst->float_.kind, q.ti);
        };
        const bool ae = equal_rank(a.yields), be = equal_rank(b.yields);
        if (ae != be) return ae;
    }
    return !a.is_template && b.is_template;
}

ScalarConversionPick pick_scalar_conversion(const ScalarConversionQuery& q) {
    ScalarConversionPick out;
    const Class* cls = q.cls;
    const TypePtr& dst = q.dst;
    if (!cls || !scalar_type_kind(dst)) return out;
    using RQ = Function::RefQualifier;
    // [over.match.conv]/1: the conversion functions of the class AND
    // its bases that name lookup does not hide — nearest tier first; a
    // nearer class's conversion function to the SAME destination hides
    // a base's ([class.member.lookup]), the rule `contextual_convert`
    // walks too. An `explicit` one is a candidate only for
    // direct-initialisation and then only when it yields `dst` itself.
    std::vector<ScalarConvCand> cands;
    auto consider = [&](Function* m, bool is_template) {
        // [over.match.funcs]/4-5: the implicit object parameter is
        // `cv S&` (no ref-qualifier or `&`) or `cv S&&` (`&&`). A const
        // source binds no non-const one; an rvalue binds no non-const
        // `&` one; an lvalue binds no `&&` one. A function declared
        // without a ref-qualifier binds an rvalue too (/5).
        const bool method_volatile = m->ast_back && m->ast_back->is_volatile_method;
        if (std::find(q.not_viable.begin(), q.not_viable.end(), m)
            != q.not_viable.end()) {
            return;
        }
        if (q.src_const && !m->is_const_method) return;
        if (q.src_volatile && !method_volatile) return;
        if (m->ref_qualifier == RQ::Lvalue && (!m->is_const_method || method_volatile)
            && q.src_category == 2) {
            return;
        }
        if (m->ref_qualifier == RQ::Rvalue && q.src_category == 1) return;
        // A reference-returning `operator const int&()` yields an
        // lvalue of its referent ([over.match.conv]/1: "and those that
        // yield lvalue reference to such types"): the standard
        // conversion starts from the referent.
        TypePtr yt = m->return_type;
        if (yt->kind == TypeKind::Reference && yt->pointee) {
            yt = yt->pointee;
        }
        // Nothing converts to an enumeration but itself.
        if (dst->enum_of && yt->enum_of != dst->enum_of) return;
        int r = second_standard_conversion_rank(q.ti, yt, dst);
        // An lvalue of an array or a function decays ([conv.array], [conv.func]).
        if (yt->kind == TypeKind::Array || yt->kind == TypeKind::Function) {
            if (dst->kind == TypeKind::Bool) r = kScalarConvPointerToBool;
            else if (dst->kind == TypeKind::Pointer
                     && dst->pointee == (yt->kind == TypeKind::Array ? yt->array.elem : yt)) r = kScalarConvExact;
        }
        // `std::nullptr_t` lowers to the type of `void*`, but converts to every pointer
        // ([conv.ptr]/1).
        if (r <= 0 && dst->kind == TypeKind::Pointer) {
            const Node* t = m->ret_type_ast;
            while (t && (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType)
                   && !t->children.empty()) {
                t = t->children[0].get();
            }
            if (is_nullptr_t_type_ast(t)) r = kScalarConvConversion;
        }
        if (r <= 0) return;
        if (r == kScalarConvExact
            && std::find(q.not_exact.begin(), q.not_exact.end(), m)
                   != q.not_exact.end()) {
            r = std::find(q.not_exact_promotion.begin(),
                          q.not_exact_promotion.end(), m)
                        != q.not_exact_promotion.end()
                ? kScalarConvPromotion
                : kScalarConvConversion;
        }
        // wave-d10 r2 — a qualification conversion (`q.qualification`)
        // after an `explicit` function is a direct-initialisation
        // candidate too ([over.match.conv]/1.1).
        bool qualification = false;
        if (r == kScalarConvExact
            && std::find(q.qualification.begin(), q.qualification.end(), m)
                   != q.qualification.end()) {
            r = kScalarConvPromotion;
            qualification = true;
        }
        if (m->is_explicit
            && !(q.allow_explicit && (r == kScalarConvExact || qualification))) {
            return;
        }
        ScalarConvCand c;
        c.fn = m;
        c.rank = r;
        c.is_template = is_template;
        c.yields = yt;
        cands.push_back(c);
    };
    std::vector<const Class*> tier{cls};
    std::vector<const Class*> visited{cls};
    std::vector<ConvDestKey> seen;
    for (int guard = 0; !tier.empty() && guard < 32; ++guard) {
        std::vector<ConvDestKey> tier_dests;
        for (const Class* c : tier) {
            for (Function* m : c->methods) {
                if (!m || m->owning_class != c || !m->return_type) continue;
                if (!conversion_fn_name(m->name)) continue;
                // #2124 r3 — a specialisation a conversion-function
                // TEMPLATE filed for ANOTHER destination is no member
                // of this candidate set (the template contributes the
                // one deduced for `dst`: `q.template_specs`).
                if (m->is_template_instance) continue;
                bool hidden = false;
                for (const ConvDestKey& d : seen) {
                    if (same_conversion_name(d, m)) {
                        hidden = true;
                        break;
                    }
                }
                if (hidden) continue;
                tier_dests.push_back(conversion_dest_key(m));
                consider(m, /*is_template=*/false);
            }
        }
        for (const ConvDestKey& d : tier_dests) seen.push_back(d);
        std::vector<const Class*> next;
        for (const Class* c : tier) {
            for (const Class* b : c->bases) {
                if (!b) continue;
                if (std::find(visited.begin(), visited.end(), b)
                    != visited.end()) {
                    continue;
                }
                visited.push_back(b);
                next.push_back(b);
            }
        }
        tier = std::move(next);
    }
    for (Function* spec : q.template_specs) {
        if (spec && spec->return_type) consider(spec, /*is_template=*/true);
    }
    if (cands.empty()) return out;
    // [over.match.best]/2: the best viable function is better than
    // EVERY other; none such = ambiguous — never "the first declared".
    for (std::size_t i = 0; i < cands.size(); ++i) {
        bool best = true;
        for (std::size_t j = 0; j < cands.size() && best; ++j) {
            if (i != j && !scalar_conv_better(cands[i], cands[j], q)) {
                best = false;
            }
        }
        if (best) {
            out.fn = cands[i].fn;
            out.rank = cands[i].rank;
            return out;
        }
    }
    out.ambiguous = true;
    // The candidates no other one beats are the tie. When they all
    // yield ONE IR type the tie is not proven (see the header).
    std::vector<const ScalarConvCand*> tied;
    for (std::size_t i = 0; i < cands.size(); ++i) {
        bool beaten = false;
        for (std::size_t j = 0; j < cands.size() && !beaten; ++j) {
            if (i != j && scalar_conv_better(cands[j], cands[i], q)) {
                beaten = true;
            }
        }
        if (!beaten) tied.push_back(&cands[i]);
    }
    bool one_type = !tied.empty();
    bool ref_quals_differ = false;
    for (const ScalarConvCand* c : tied) {
        if (!same_scalar_destination(c->yields, tied.front()->yields)) {
            one_type = false;
        }
        if (c->fn->ref_qualifier != tied.front()->fn->ref_qualifier) {
            ref_quals_differ = true;
        }
    }
    // H5 r2 — the IR type can hide an identity only where it decides
    // the rank: an EXACT tie (`long` + `long long` at a `long long`
    // whose spelling the asker lacked), or an undecided category
    // between a `&` and a `&&` function. Two functions of one IR type
    // that both need a CONVERSION to `dst` (`long` + `long long` at
    // `int`) are ambiguous whatever their spelling — loud.
    // H5 r3 — an undecided `&` / `&&` pair is NOT such a tie: they are
    // two different functions, and keeping the first declared ran the
    // wrong body silently (`c ? a : S{1}` with `&` declared first). It
    // stays AMBIGUOUS, flagged so the asker can say why (loud).
    if (q.src_category == 0 && ref_quals_differ) {
        out.category_undecided = true;
        return out;
    }
    if (one_type && tied.front()->rank == kScalarConvExact) {
        out.unproven = true;
        out.first = tied.front()->fn;
        for (const ScalarConvCand* c : tied) out.tied.push_back(c->fn);
    }
    return out;
}

// #1245 review (moved here from lower_class_init.cpp by #2160 r2 — ONE
// answer, asked by the base-slot carve-out and by the constructor
// scorer's UDC tier) — a conversion-function TEMPLATE (`template <class T>
// operator T() const`) is never in `methods`: it lands there only once
// an instance is materialised for a concrete target, which nothing at
// a base slot has asked for yet. `try_instantiate_conversion_template`
// (#783) reads it from the class's own AST (`ast_back`), so the
// carve-out reads the same datum: any member template whose name is
// an OperatorName, in the class or in a base, is a legal path the
// lowerer has yet to apply — decline, never refuse. `explicit` on a
// template is not read here (a declined refusal is the safe side).
// A plain `explicit` on the template's modifier list ([over.match.copy]/1
// keeps an explicit conversion function out of copy-initialisation, so
// it is not a path). A conditional `explicit(cond)` is NOT read as
// explicit here — declining is the safe side for a shape whose
// condition this arm does not fold.
static bool template_has_plain_explicit(const Node& template_decl) {
    for (const auto& ch : template_decl.children) {
        if (!ch || ch->kind != NodeKind::DeclModifierList) continue;
        const auto& mods = ch->children;
        for (std::size_t i = 0; i < mods.size(); ++i) {
            if (!mods[i] || mods[i]->kind != NodeKind::TokenKw
                || mods[i]->keyword_id != KeywordId::Explicit) {
                continue;
            }
            const Node* next = i + 1 < mods.size() ? mods[i + 1].get() : nullptr;
            const bool plain = !next || next->kind == NodeKind::TokenKw
                               || next->kind == NodeKind::FuncDef
                               || next->kind == NodeKind::FuncDecl;
            return plain;
        }
    }
    return false;
}

bool class_declares_conversion_template(const Class* cls, int depth,
                                        bool class_yielding_only,
                                        bool explicit_too) {
    if (!cls || depth > 16) return false;
    if (cls->ast_back) {
        for (const auto& c : cls->ast_back->children) {
            if (!c || c->kind != NodeKind::ClassBody) continue;
            for (const auto& member : c->children) {
                if (!member || member->kind != NodeKind::TemplateDecl) continue;
                const Node* w = template_wrapped_decl(*member);
                if (!w || (w->kind != NodeKind::FuncDef
                           && w->kind != NodeKind::FuncDecl)
                    || w->children.size() < 2 || !w->children[1]) {
                    continue;
                }
                // A conversion-function-id is the OperatorName whose
                // operand is a TYPE: the operator-name rule stamps
                // `punct_id` for a punctuator / `()` / `[]` and
                // `keyword_id` for `new` / `delete` / `co_await`, and
                // leaves both clear for `operator T` — the same shape
                // `try_instantiate_conversion_template` (#783) reads
                // the target from. An `operator==` / `operator()`
                // template is not a conversion and does not decline.
                const Node& nm = *w->children[1];
                if (nm.kind != NodeKind::OperatorName
                    || nm.punct_id != PunctuatorId{}
                    || nm.keyword_id == KeywordId::New
                    || nm.keyword_id == KeywordId::Delete
                    || nm.keyword_id == KeywordId::CoAwait) {
                    continue;
                }
                if (!explicit_too && template_has_plain_explicit(*member)) continue;
                if (class_yielding_only) {
                    const Node* t =
                        nm.children.empty() ? nullptr : nm.children[0].get();
                    while (t && t->kind == NodeKind::ReferenceType
                           && t->children.size() == 1) {
                        t = t->children[0].get();
                    }
                    if (t && t->kind == NodeKind::PointerType) continue;
                }
                return true;
            }
        }
    }
    for (const Class* b : cls->bases) {
        if (class_declares_conversion_template(b, depth + 1,
                                               class_yielding_only, explicit_too)) {
            return true;
        }
    }
    return false;
}

bool class_is_base_of(const Class* base, const Class* derived) {
    return class_has_base(derived, base);
}

// Contract in callable_select.h.
const Function& declared_constructor(const Function& ctor) {
    const Function* f = &ctor;
    while (f->inherited_from) f = f->inherited_from;
    return *f;
}

// [over.match.funcs.general]/9 — contract in callable_select.h.
bool inherited_ctor_excluded_for_one_argument(const Class* base,
                                              const Class* derived,
                                              TypePtr first_param) {
    if (!first_param || first_param->kind != TypeKind::Reference) {
        return false;
    }
    const TypePtr pt = first_param->pointee;
    const Class* p = pt && pt->kind == TypeKind::Struct
        ? pt->class_def : nullptr;
    if (!p) return false;
    return (p == base || class_is_base_of(base, p))
        && (p == derived || class_is_base_of(p, derived));
}

bool inherited_ctor_excluded_for_one_argument(const Function& ctor,
                                              const Class* derived) {
    const Function& d = declared_constructor(ctor);
    return d.owning_class && d.owning_class != derived && d.params.size() >= 2
        && d.params[1] && ctor_accepts_arity(d, 1)
        && inherited_ctor_excluded_for_one_argument(d.owning_class, derived,
                                                    d.params[1]->type);
}

// Is `from`, or what it refers to, the enumeration `to`? The IR type names the enumeration.
static bool same_enumeration(TypePtr from, const Type* to) {
    if (from && from->kind == TypeKind::Reference) from = from->pointee;
    return from && from->enum_of && from->enum_of == to->enum_of;
}

// #2631 review r1 — does the single clause `x` (of type `et`) provably
// initialise aggregate `p`? [dcl.init.aggr]/3-4: the first element (the
// first base, else the first member) is copy-initialised from `x`. The
// element is scored by the picker's own scorer (`ctor_param_score`,
// through a one-parameter probe), so an aggregate slot is viable exactly
// when the conversion the rest of the picker would accept for that
// element exists. Unknown is NOT viable: the slot then falls back to the
// plain element score it had before #2631. Brace elision (/16, `x` into
// the first element's OWN first element) is not claimed: the lowering
// cannot build it (`struct B2 { A a; int w; }; B2 b{13};` traps "a int
// value (not an object) stored into an object of type A" on main too),
// so claiming it would turn the old fallback into that trap.
static bool clause_initialises_aggregate(const ::target::TargetInfo& ti,
                                         const Class* p, TypePtr et,
                                         Brace1Elem elem_kind) {
    if (!p || !et || !p->is_aggregate() || !p->flattened) return false;
    if (et->kind == TypeKind::Reference) et = et->pointee;
    if (!et) return false;
    auto is_or_derives = [&](const Class* e) {
        return e && et->kind == TypeKind::Struct && et->class_def
            && (et->class_def == e || class_has_base(et->class_def, e));
    };
    if (!p->bases.empty()) return is_or_derives(p->bases[0]);
    if (p->fields.empty() || p->fields[0].anon_anchor) return false;
    const Field& first = p->fields[0];
    TypePtr ft = first.type;
    if (!ft || ft->kind == TypeKind::Reference
        || ft->kind == TypeKind::Array) {
        return false;
    }
    // Review r2 — an ALLOWLIST, never "the scorer did not say -1": the
    // scorer's catch-alls accept int -> enum, enum -> another enum,
    // int -> pointer and int -> member pointer (all of which lower to
    // `Int` / `Pointer` IR types), each ill-formed in `G{x}`. What the
    // IR cannot tell is read off the member's declared type (an enum, a
    // typedef or a member pointer is not a BuiltinType / PointerType
    // spelling, and is refused) and off `elem_kind` for the clause.
    // Narrowing is NOT a viability test: [over.ics.list] forms the
    // sequence for an aggregate whether or not an element narrows (clang
    // and gcc both call `S(const A&)` vs `S(const Dv&)` for `S s{{4.5}}`,
    // A{int}, Dv(double), ambiguous), so a narrowing clause stays viable.
    if (same_enumeration(et, ft)) return true;
    const Node* decl = first.type_ast;
    while (decl && decl->kind == NodeKind::QualifiedType
           && !decl->children.empty()) {
        decl = decl->children[0].get();
    }
    const bool clause_is_class = et->kind == TypeKind::Struct;
    const bool clause_is_arith =
        (et->kind == TypeKind::Int || et->kind == TypeKind::Float
         || et->kind == TypeKind::Bool)
        && (elem_kind == Brace1Elem::Arithmetic || is_unscoped_enumeration(et));
    const bool clause_is_pointer = et->kind == TypeKind::Pointer
        && elem_kind == Brace1Elem::PlainPointer;
    if (ft->kind == TypeKind::Struct) {
        if (!ft->class_def) return false;
        if (is_or_derives(ft->class_def)) return true;
        // A clause of another type converts to a NON-aggregate class
        // element through its constructors (scored below); an
        // aggregate element would need elision.
        if (ft->class_def->is_aggregate()) return false;
        if (!clause_is_class && !clause_is_arith && !clause_is_pointer) {
            return false;
        }
    } else if (ft->kind == TypeKind::Int || ft->kind == TypeKind::Float
               || ft->kind == TypeKind::Bool) {
        // Arithmetic / bool member, spelled as a builtin (not an enum).
        if (!decl || decl->kind != NodeKind::BuiltinType
            || decl->keyword_id == KeywordId::Void
            || is_nullptr_t_type_ast(decl)) {
            return false;
        }
        if (clause_is_arith) return true;
        if (!clause_is_class) return false;
    } else if (ft->kind == TypeKind::Pointer) {
        // Object pointer member: the same pointer (cv may be ADDED, which
        // the cv-free IR type cannot show and needs not), derived to
        // base, or any object pointer to `void*`.
        if (!decl || decl->kind != NodeKind::PointerType || !ft->pointee) {
            return false;
        }
        if (clause_is_pointer && et->pointee) {
            if (et == ft) return true;
            const Type* to = ft->pointee;
            const Type* from = et->pointee;
            if (to->kind == TypeKind::Struct && from->kind == TypeKind::Struct
                && to->class_def && from->class_def
                && class_has_base(from->class_def, to->class_def)) {
                return true;
            }
            if (to->kind == TypeKind::Void
                && from->kind != TypeKind::Function) {
                return true;
            }
            return false;
        }
        if (!clause_is_class) return false;
    } else {
        return false;
    }
    // Only a CLASS clause, or a proven clause into a non-aggregate class
    // member, reaches the scorer: conversion functions / converting
    // constructors are what it models.
    Function probe;
    probe.params.push_back(std::make_unique<Variable>());
    probe.params.push_back(std::make_unique<Variable>());
    probe.params[1]->type = ft;
    return ctor_param_score(ti, probe, 0, et, /*allow_udc=*/true,
                            /*arg_is_null_constant=*/false,
                            /*arg_is_const=*/false) >= 0;
}

// #2631 — see the header.
bool brace1_aggregate_initialises_param(const ::target::TargetInfo& ti,
                                        const Variable& pv,
                                        const TypePtr& elem_type,
                                        Brace1Elem elem_kind) {
    TypePtr pt = pv.type;
    if (!pt) return false;
    const bool is_ref = pt->kind == TypeKind::Reference;
    if (is_ref) pt = pt->pointee;
    if (!pt || pt->kind != TypeKind::Struct || !pt->class_def
        || !pt->class_def->is_aggregate()
        || is_initializer_list_type(pt)) {
        return false;
    }
    TypePtr et = elem_type;
    if (et && et->kind == TypeKind::Reference) et = et->pointee;
    if (et && et->kind == TypeKind::Struct && et->class_def
        && (et->class_def == pt->class_def
            || class_has_base(et->class_def, pt->class_def))) {
        return false;
    }
    // [over.ics.list]/9 → [dcl.init.ref]/5: the list builds a temporary,
    // which a non-const LVALUE reference does not bind. Read off the
    // spelling (the IR type carries no cv); an unreadable one accepts.
    if (is_ref && !pv.type->ref_is_rvalue && pv.ast_back
        && !pv.ast_back->children.empty() && pv.ast_back->children[0]) {
        const Node* r = pv.ast_back->children[0].get();
        if (r->kind == NodeKind::ReferenceType && r->punct_id == PunctuatorId::Amp
            && !r->children.empty() && r->children[0]
            && !value_category::is_const_qualified_type(r->children[0].get())) {
            return false;
        }
    }
    return clause_initialises_aggregate(ti, pt->class_def, et, elem_kind);
}

// Per-arg compatibility score against a ctor's user param at
// index `param_idx` (skipping the synth `this`). Higher = better.
// Returns -1 to reject (param's type is known and incompatible).
// Scales documented at [P7].
// Does `src` (or a base) declare a conversion function yielding a
// NON-const lvalue reference to `dst` (`operator Z&()`)? Its result
// binds a `Z&` parameter too, and [over.ics.rank]/3.3 + 3.2.6 then
// prefer `R(Z&)` over `R(const Z&)`; the score cannot rank that pair
// (both would read 0), so the `const Z&` admission below declines and
// the constructor stays with the routes it had. The referent's cv is
// read off the spelling: the IR type carries none.
static bool class_yields_nonconst_lvalue_ref_to(const Class* src,
                                               const Class* dst) {
    for (Function* m : conversion_functions_in_hierarchy(src)) {
        if (!m || !m->return_type
            || m->return_type->kind != TypeKind::Reference
            || m->return_type->ref_is_rvalue) {
            continue;
        }
        const TypePtr& rt = m->return_type->pointee;
        if (!rt || rt->kind != TypeKind::Struct || !rt->class_def
            || (rt->class_def != dst && !class_is_base_of(dst, rt->class_def))) continue;
        const Node* r = m->ret_type_ast;
        if (!r) return true;   // unreadable spelling: decline
        if (r->kind != NodeKind::ReferenceType || r->children.empty()
            || !r->children[0]) {
            return true;
        }
        const Node* q = r->children[0].get();
        if (!value_category::is_const_qualified_type(q)) {
            return true;
        }
    }
    return false;
}

// The conversion function that a class argument reaches a parameter of the
// scalar type `to` through: a copy-initialization, `explicit` ones are out.
static ScalarConversionPick pick_argument_conversion(const ::target::TargetInfo& ti, const Class* from,
                                                     const TypePtr& to, bool is_const, int category) {
    ScalarConversionQuery q(ti);
    q.cls = from;
    q.dst = to;
    q.src_const = is_const;
    q.src_category = category;
    return pick_scalar_conversion(q);
}

// `ScalarConversionQuery::src_category` of a constructor's argument, from the
// type the pickers are given (`Lowerer::ctor_pick_arg_type`): a reference for an
// rvalue, except a const one, which only a `const &&` function tells from an
// lvalue.
static int ctor_argument_category(const TypePtr& arg_type) {
    if (!arg_type) return 0;
    if (arg_type->kind == TypeKind::Reference) return arg_type->ref_is_rvalue ? 2 : 0;
    if (arg_type->kind != TypeKind::Struct || !arg_type->class_def) return 0;
    for (const Function* f : conversion_functions_in_hierarchy(arg_type->class_def))
        if (f->is_const_method && f->ref_qualifier == Function::RefQualifier::Rvalue) return 0;
    return 1;
}

int ctor_param_score(const ::target::TargetInfo& ti, const Function& ctor,
                     std::size_t param_idx,
                     const TypePtr& arg_type,
                     bool allow_udc,
                     bool arg_is_null_constant,
                     bool arg_is_const, int arg_category) {
    if (param_idx + 1 >= ctor.params.size()) {
        return ctor_has_c_ellipsis(ctor) ? 0 : -1;
    }
    const Variable& pv = *ctor.params[param_idx + 1];
    TypePtr pt = pv.type;
    // Peel one level of reference on BOTH sides: `const T&` /
    // `T&&` params bind to a T arg, and an arg coming from a
    // ref-returning expression (`static_cast<T&&>(x)`) carries
    // a `Reference` type slot that we likewise need to peel
    // before comparing.
    if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
    TypePtr at = arg_type;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    // #3114 — [conv.array]: an ARRAY argument (a string literal, which
    // `ctor_pick_arg_type` reports as its array; a forwarded `const
    // char (&)[N]`) meets a parameter that is not an array decayed to a
    // pointer to its first element, and is scored exactly as that
    // pointer would be. The arena interns, so a `Pointer(elem)`
    // parameter IS the decayed type; any other parameter compares
    // against a local pointer of the same pointee (nothing below keeps
    // `at`). A class parameter keeps the array: `has_converting_ctor`
    // decays it against the class's own constructors.
    // An array argument handed over BARE is an lvalue (the
    // `ctor_pick_arg_type` convention: an xvalue array arrives as a
    // `Reference`), and an rvalue reference never binds an lvalue
    // ([dcl.init.ref]/5.4.4): of `H(const char (&)[2])` and
    // `H(const char (&&)[2])`, `H h("a");` takes the first.
    if (arg_type && arg_type->kind == TypeKind::Array && pt
        && pt->kind == TypeKind::Array && param_is_rvalue_ref(pv)) {
        return -1;
    }
    Type decayed_arg;
    bool array_pointer_conversion = false;
    if (at && at->kind == TypeKind::Array && at->array.elem && pt
        && pt->kind != TypeKind::Array && pt->kind != TypeKind::Struct) {
        if (pt->kind == TypeKind::Pointer && pt->pointee == at->array.elem) {
            at = pt;
        } else {
            decayed_arg.kind = TypeKind::Pointer;
            decayed_arg.pointee = at->array.elem;
            at = &decayed_arg;
            array_pointer_conversion = pt->kind == TypeKind::Pointer;
        }
    }
    // [conv.func]: a function lvalue that is no name (`static_cast<F&>(f)`,
    // `*pf`) meets a pointer to its type as the pointer that it decays to.
    if (at && at->kind == TypeKind::Function && pt && pt->kind == TypeKind::Pointer && pt->pointee == at) at = pt;
    // #1314 — a `nullptr_t` parameter is decided by the SPELLING, ahead
    // of every IR-type comparison, because the carrier it lowers to
    // (`Pointer(Void)`) is also a real `void*`'s type. See
    // `is_nullptr_t_type_ast`. Only the `nullptr` literal binds.
    if (is_nullptr_t_type_ast(param_type_ast_peeled(pv))) {
        // The gate is `arg_is_null_constant`, NOT the type: the caller
        // saw an `IrKind::NullPtrConst` node. `Pointer(Void)` alone
        // would be wrong in the other direction — a real `void*` VALUE
        // carries exactly that type and does NOT bind to a `nullptr_t`
        // parameter, so `C c(vp)` with both `C(nullptr_t)` and
        // `C(void*)` must still take `C(void*)`.
        //
        // Scored at 70, i.e. ABOVE the pointer/pointer band (60),
        // because that is what [over.ics.rank] says: `nullptr` ->
        // `nullptr_t` is the identity conversion and `nullptr` -> `T*`
        // a pointer conversion, so a class with BOTH `C(nullptr_t)`
        // and `C(T*)` must take the former (scoring 60 instead ties
        // the two, `pick_constructor_by_types` bails as ambiguous, and
        // the argument reaches the callee raw). An arbitrary `T*`
        // argument still scores -1, so `unique_ptr(nullptr_t)` still
        // cannot swallow `new int[3]` — the CB-130 residual this arm
        // exists for — and `basic_string(nullptr_t) = delete` is not a
        // candidate for a `const char*` argument (#1314).
        //
        // #1157's second shape kept: the zero-bit `Int` a
        // `BuiltinType(Nullptr)` used to lower to is gone since #1314
        // (the sentinel now lowers to the same `Pointer(Void)`), so the
        // one accepting form is the null constant.
        if (arg_is_null_constant
            && at && at->kind == TypeKind::Pointer && at->pointee
            && at->pointee->kind == TypeKind::Void) {
            return 70;
        }
        // Any other arg type fails to bind to nullptr_t.
        return -1;
    }
    // [conv.ptr]/2: a pointer to a function converts to no object pointer,
    // `void*` among them; which function it is does not matter.
    if (at && pt && pt->kind == TypeKind::Pointer && !pt->member_of && pt->pointee
        && pt->pointee->kind != TypeKind::Function && !at->member_of
        && (at->kind == TypeKind::Function
            || (at->kind == TypeKind::Pointer && at->pointee
                && at->pointee->kind == TypeKind::Function))) {
        return -1;
    }
    // #3114 — the decayed array reaching a pointer to ANOTHER pointee
    // (`const void*`, a base class) is a pointer conversion
    // ([conv.ptr], Conversion rank), while the decay to a pointer to
    // its own element is an Exact Match ([over.ics.scs]/3: array-to-
    // pointer is an lvalue transformation). The pointer band below is
    // one number for both, and the tie-breaker that orders two pointer
    // parameters (`BindingVeto::standard_rank`) cannot rank an array
    // glvalue such as the `static_cast<A&&>(a)` of a forwarded literal,
    // so `VC(const void*)` and `VC(const char*)` tied and `new
    // VC(static_cast<A&&>(a))` was "ambiguous" ([over.ics.rank]/4).
    // One below the band: still viable, never level with the exact
    // decay. (The decay and a reference to the array itself stay level:
    // the lvalue transformation is not counted, /3.2.1.) Any other
    // pointee is no conversion at all ([conv.ptr]/2-3: only to `void*`
    // or to a base class): `SC(const signed char*)` is not a candidate
    // for a `const char[3]`, and `SC(std::string)` is taken.
    if (array_pointer_conversion) {
        const TypePtr to = pt->pointee;
        const TypePtr from = at->pointee;
        if (to && to->kind == TypeKind::Void) return 59;
        if (to && from && to->kind == TypeKind::Struct
            && from->kind == TypeKind::Struct && to->class_def
            && from->class_def
            && class_has_base(from->class_def, to->class_def)) {
            return 59;
        }
        return -1;
    }
    // The param type didn't lower (carries the class instance's
    // own self-reference, e.g. `const vector&` inside `vector`,
    // where lower_type returns `Reference(nullptr)`). Fall back
    // to AST inspection: read the param-decl's type AST and look
    // for a NameRef matching the arg's class / BuiltinType
    // matching the arg's builtin kind.
    if (!pt && pv.ast_back
        && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]) {
        const Node* pty = param_type_ast_peeled(pv);
        if (!pty) return 1;
        if (pty->kind == NodeKind::NameRef && at
            && at->kind == TypeKind::Struct
            && at->class_def) {
            // #1037 — `pty->text` is the parameter type as the SOURCE
            // spelled it (bare); `Class::name` carries the #657/#989
            // owner prefix since A6, so match on the leaf.
            std::string_view cn = at->class_def->leaf;
            // Same leaf identifier or matching full-instance
            // name prefix (`vector<int, allocator<int>>` vs
            // `vector`). NameRef text is the unsubstituted
            // primary's identifier; compare its prefix.
            if (cn.size() >= pty->text.size()
                && cn.substr(0, pty->text.size()) == pty->text) {
                return 90;
            }
            return -1;
        }
        // CB-180 — param is the SELF-class type. Inside `class T {
        // T(const T&); }`, the param's NameRef text matches the
        // owning class's name AND its lowered type comes back as
        // `Reference(nullptr)` (self-class not lowered yet at ctor-
        // decl time). When the call-site arg is anything other than
        // a Struct, no implicit conversion exists — reject so the
        // overload picker doesn't fall through to "conservative
        // accept = 1" and crown the deleted copy ctor over a sibling
        // template ctor. Without this, `std::thread t(&worker)`
        // picks `thread(const thread&) = delete` over the templated
        // `thread(F&&)`.
        if (pty->kind == NodeKind::NameRef
            && ctor.owning_class) {
            // #1037 — bare source text vs the qualified class name.
            std::string_view cn = ctor.owning_class->leaf;
            if (cn.size() >= pty->text.size()
                && cn.substr(0, pty->text.size()) == pty->text) {
                return -1;
            }
        }
        if (pty->kind == NodeKind::BuiltinType && at
            && (at->kind == TypeKind::Int
                || at->kind == TypeKind::Float
                || at->kind == TypeKind::Bool)) {
            return 50;
        }
        // Conservative: param-type AST in a shape we don't yet
        // analyze (PointerType, TemplateId, etc.). Accept with
        // low score so unambiguous matches still win.
        return 1;
    }
    if (!pt) return 1;
    if (!at) return 1;
    // Both lowered. Compare structurally.
    if (pt->kind == TypeKind::Struct
        && at->kind == TypeKind::Struct
        && pt->class_def
        && pt->class_def == at->class_def) {
        // Disambiguate copy vs move ctor. BOTH sides are read off
        // the IR types now that a reference type carries its form:
        // the parameter's `T&` vs `T&&`, and the argument's value
        // category as encoded by whoever built the arg type.
        //
        // The argument convention (unchanged in meaning, sharper in
        // spelling): a bare `Struct` arg is an lvalue; a
        // `Reference(Struct)` arg reproduces the category of what
        // produced it — RVALUE for `static_cast<T&&>(x)`, a
        // `T&&`-returning call or a materialised prvalue, LVALUE for
        // a named object or a `T&`-returning call. Before the form was
        // carried, EVERY reference-typed arg read as an rvalue here —
        // which was LATENT, not live: the `is_lvalue_expr_shape` gate
        // at the callers compensated, so a `T&`-returning call already
        // selected the copy ctor. What changes is that the two signals
        // now agree instead of one covering for the other.
        const bool is_rvalue_ref = param_is_rvalue_ref(pv);
        const bool arg_is_rref = arg_type
            && arg_type->kind == TypeKind::Reference
            && arg_type->ref_is_rvalue;
        if (is_rvalue_ref) {
            // #2938 — [over.ics.rank]/3.2.6: `C&&` and `const C&&`
            // binding the same rvalue differ only in the referent's cv,
            // and the less qualified one is better, so `C(const C&&)`
            // ranks below `C(C&&)` (they tied, and the tie picked no
            // constructor at all) and still above every `const C&`
            // binding of an rvalue (/3.2.3).
            if (arg_is_rref) {
                const Node* pta = pv.ast_back && !pv.ast_back->children.empty()
                    ? pv.ast_back->children[0].get() : nullptr;
                return pta && value_category::is_cv_qualified_type(
                                  pta, KeywordId::Const, {})
                    ? 105 : 110;
            }
            return 80;
        }
        return arg_is_rref ? 90 : 100;
    }
    if (pt->kind == TypeKind::Struct
        && at->kind != TypeKind::Struct) {
        // #544 — the class-typed parameter may still be reachable
        // through the parameter class's converting ctor
        // (`istringstream(const string&)` called with a `const
        // char*`). Rank it below every direct match.
        if (allow_udc && has_converting_ctor(ti, pt->class_def, at)) {
            return 0;
        }
        return -1;
    }
    // #1873 — [expr.prim.lambda.closure]/8: a captureless closure
    // converts to a pointer to the function type of its `operator()`,
    // through a non-explicit conversion function. The member-call
    // scorer (`closure_matches_function_type` below, #591) already
    // takes that conversion; this scorer rejected every class argument
    // at a non-class parameter, so `Oracle o([](void*, const Node&) {
    // ... }, &ctx)` matched no constructor and fell into the P0960
    // paren-aggregate route. Same predicate, a conversion rank (below
    // every exact / promotion tier).
    //
    // That conversion function makes it a USER-DEFINED conversion
    // sequence ([over.best.ics]/2, [over.ics.user]), which
    // [over.ics.rank]/2 ranks below every standard one — in
    // particular below the identity / reference binding a constructor
    // TEMPLATE `template<class F> T(F)` / `T(F&&)` deduces for the
    // same closure argument ([temp.deduct.call] never considers a
    // conversion function, so a deduced parameter at that position is
    // the closure type itself). The deduced candidates are not in
    // `cls->methods` until `try_instantiate_ctor_template` runs, which
    // every route asks only once this concrete pick found nothing; so
    // for a class that declares a ctor template the conversion is the
    // user-defined tier like #544's converting-ctor arm above — scored
    // only in the `allow_udc` retry that runs AFTER the template leg.
    // A class without one has nothing to outrank it.
    if (at->kind == TypeKind::Struct && at->class_def
        && pt->kind == TypeKind::Pointer && pt->pointee
        && pt->pointee->kind == TypeKind::Function
        && closure_call_operator_of_type(at->class_def, pt->pointee)) {
        return allow_udc ? 40 : -1;
    }
    // #2160 — a class argument at a SCALAR parameter (`X(long)` called
    // with an `S` that has `operator long()`) is a user-defined
    // conversion sequence through the class's conversion function
    // ([over.ics.user]). Rejecting it here left `X x(s)` / `X{s}` /
    // `new X(s)` / `X(s)` with no constructor, and the P0960
    // paren-aggregate fallback stored the raw `S` into `X::m`. Scored
    // at the user-defined tier, in the `allow_udc` retry only — below
    // every standard match, like #544's arm above; the conversion
    // itself runs in `pass_arg`, the one argument funnel.
    if (at->kind == TypeKind::Struct && at->class_def
        && pt->kind != TypeKind::Struct) {
        // r2 — VIABILITY IS THE PICK (#1052): the conversion function
        // `pick_scalar_conversion` names is the one the emitter
        // (`apply_user_conversion`, through `pass_arg`) runs, so no
        // constructor is crowned through a conversion that cannot be
        // run (a pointer result at another pointer type, a base's
        // function a derived one hides, two equally good functions).
        // Copy-initialisation of the PARAMETER: `explicit` ones are
        // out. The score is the SECOND standard conversion's rank
        // ([over.ics.rank]/3.3: `X(int)` beats `X(long)` from `operator
        // int`), 0..3 — every one below the direct bands; two
        // constructors reached by the same rank through DIFFERENT
        // functions tie, and a tie is no pick. A conversion-function
        // TEMPLATE is deduced by the emitter against `pt` (exact).
        // r3 — asked with the argument's REAL constness, the one the
        // emitter reads (`ast_receiver_is_const`): a const source
        // whose only const conversion is `operator int` must rank
        // `X(int)` above `X(long)`, never tie them on a non-const
        // `operator long` the emitter cannot call.
        if (!allow_udc) return -1;
        const ScalarConversionPick p = pick_argument_conversion(ti, at->class_def, pt, arg_is_const, arg_category);
        if (p.fn) return p.rank - 1;
        if (!p.ambiguous
            && class_declares_conversion_template(at->class_def)) {
            return kScalarConvExact - 1;
        }
        return -1;
    }
    // [dcl.init.ref]/5 — a reference to a BASE binds directly to a
    // derived-class argument. #940: without this the CB-49 rejection
    // just below swallowed it, `pick_constructor` found nothing, and
    // `A a(d);` fell through to the P0960 paren-AGGREGATE fallback in
    // `lower_var_decl` — which assigns the args to the first N members
    // positionally. So the ctor body never ran and the object came out
    // holding the arguments in whatever slots they landed in, with no
    // diagnostic. That is what kept `Preprocessor pp(fs, d, path, src)`
    // (a `VirtualFileSystem&` param taking a derived filesystem) from
    // ever being constructed under self-interpretation.
    //
    // Ranked at 85: below an exact same-class lvalue bind (100) and
    // below the AST-fallback name match (90), because a derived-to-
    // base bind is a worse conversion than either; well above the
    // builtin (30) and user-defined-conversion (0) tiers.
    //
    // Reference params only. A by-value `Base` parameter taking a
    // `Derived` argument is legal too (it slices), but letting it
    // score here would also make an unrelated-class by-value candidate
    // look viable to callers that never emit the slice; the by-value
    // path is `slice_to_base_subobject`'s and is left alone.
    if (pt->kind == TypeKind::Struct
        && at->kind == TypeKind::Struct
        && pv.type && pv.type->kind == TypeKind::Reference
        && class_has_base(at->class_def, pt->class_def)) {
        // #1129 — the band, not a single number. `B(const B&)` and
        // `B(B&&)` both bind a `D` glvalue, so a flat 85 made every
        // copy/move PAIR ambiguous: `pick_constructor_by_types`
        // answered null, and at a mem-init (`struct Holder { B b;
        // Holder(D& d) : b(d) {} }`) the ctor-call route then found no
        // constructor, the bitwise fallback rejected the argument as a
        // different class, and the member was left ZERO-FILLED with no
        // diagnostic. [over.ics.rank] ranks the two the same way it
        // does for a same-class argument — an lvalue prefers
        // `const B&`, an rvalue prefers `B&&` — so this mirrors the
        // same-class row above, shifted into the derived band so the
        // relative order against the AST-fallback (90) and the builtin
        // tiers is unchanged, and 85 stays the score of the lvalue →
        // `const B&` bind that every existing golden was measured on.
        const bool is_rvalue_ref = param_is_rvalue_ref(pv);
        const bool arg_is_rref = arg_type
            && arg_type->kind == TypeKind::Reference
            && arg_type->ref_is_rvalue;
        if (is_rvalue_ref) return arg_is_rref ? 86 : 82;
        return arg_is_rref ? 84 : 85;
    }
    // refbind S5 (#2275) — a BY-VALUE base-class parameter from a
    // derived-class argument: the parameter is copy-initialised from
    // it, and its copy / move constructor binds the derived object
    // through the reference arm above (a slice). [over.best.ics]/6
    // makes that a derived-to-base CONVERSION sequence — the same rank
    // as the reference bind, so scored in the same band, one below the
    // lvalue `const B&` bind (85) that every existing golden was
    // measured on: a `T(B)` / `T(const B&)` pair keeps the reference
    // pick it always had rather than turning into a tie. This used to
    // be rejected as "different classes" below, and a NON-viable
    // `T(P&)` sibling winning in its place hid that (`T(P)` + `T(P&)`
    // from a `const D`, corpus ctor-00283); once the reference veto
    // removes the sibling, the slice is the one candidate left. The
    // emitter is `pass_arg`'s by-value class arm, which constructs the
    // parameter object from the argument with the base's own
    // constructor — the path a free function `f(B)` called with a `D`
    // already takes.
    if (pt->kind == TypeKind::Struct
        && at->kind == TypeKind::Struct
        && pv.type && pv.type->kind == TypeKind::Struct
        && pt->class_def && at->class_def
        && class_has_base(at->class_def, pt->class_def)) {
        return 83;
    }
    // #2421 — a class argument at a parameter of ANOTHER class reached
    // through the ARGUMENT class's conversion function ([over.ics.user],
    // [over.match.copy]/1.2: `C(int&, std::string_view)` called with a
    // `std::string`, through `operator basic_string_view()`). Rejected
    // below before, so no constructor matched and every route fell back
    // to constructing nothing (a bare `New`, or P0960's positional
    // member stores) — silently. The user-defined tier, in the
    // `allow_udc` retry only (below every standard match, like #544's
    // converting-constructor arm above); the conversion itself runs where
    // every by-value argument's user conversion does
    // (`Lowerer::convert_argument_via_user_function`, lower_byval.cpp →
    // `apply_user_conversion`'s class arm) — no second emitter.
    // A BY-VALUE parameter only: a reference parameter reached through a
    // conversion function has its own routes ([dcl.init.ref]/5 — the
    // class-conversion binding legs and their refusals), untouched here.
    if (allow_udc && pt->kind == TypeKind::Struct && at->kind == TypeKind::Struct
        && pv.type && pv.type->kind == TypeKind::Struct
        && pt->class_def && at->class_def && pt->class_def != at->class_def
        && class_converts_to_class(at->class_def, pt->class_def)) {
        return 0;
    }
    // #1920 — the other half of [over.ics.user] for a class argument at a
    // parameter of ANOTHER class: the PARAMETER class's own converting
    // constructor (`F(std::function<int(int)>)` called with a closure,
    // through `template<class F> function(F)`; `F1(const Fun&)` with an
    // `Obj` through `Fun(const Obj&)`). Only scalar / pointer sources had
    // that leg (#544's `has_converting_ctor` arm above), so no
    // constructor of `F` matched a class argument it reaches only this
    // way and the declaration fell into the aggregate route's refusal.
    // The user-defined tier, `allow_udc` retry only, like #544 / #2421;
    // the conversion itself is `convert_arg_via_ctor`'s class → class
    // leg, run by the crowning route's argument loop. A by-value or
    // `const T&` / `T&&` parameter: a NON-const lvalue reference does not
    // bind the converted temporary ([dcl.init.ref]/5.3), read off the
    // spelling since the IR type carries no cv (an unreadable spelling
    // accepts, the #2631 reading).
    if (allow_udc && pt->kind == TypeKind::Struct && at->kind == TypeKind::Struct
        && pt->class_def && at->class_def && pt->class_def != at->class_def) {
        const bool nonconst_lvalue_ref = is_nonconst_lvalue_ref_param(pv);
        if (!nonconst_lvalue_ref
            && class_arg_has_converting_ctor(ti, pt->class_def, arg_type)) {
            return 0;
        }
        // The #2421 half at a `const T&` / `T&&` parameter: the
        // reference binds the materialised result of the ARGUMENT
        // class's conversion function ([dcl.init.ref]/5.3.2 — `R(const
        // Z&)` called with an `A` through `A::operator Z()`). No route
        // took it: `R r(a);` reached the aggregate route's refusal and
        // the prvalue `R(a)` its silent positional store of the `A`
        // object as the `Z`. The emitter is `convert_arg_for_udc_ctor`'s
        // #3124 r3 leg, which every constructor route's argument loop
        // runs with the callee (`convert_argument_via_user_function`).
        // Not at the class's OWN copy / move constructor: `D d(b);`
        // through `B::operator D()` is the direct-init conversion-
        // function leg's (#1488), which initialises from the result
        // without a copy.
        if (!nonconst_lvalue_ref && pv.type
            && pv.type->kind == TypeKind::Reference
            && pt->class_def != ctor.owning_class
            && class_converts_to_class(at->class_def, pt->class_def)
            && !class_yields_nonconst_lvalue_ref_to(at->class_def,
                                                    pt->class_def)) {
            return 0;
        }
    }
    // Both Struct but DIFFERENT classes — no concrete ctor takes
    // `array<int,4>&` and binds via `const span&` etc. Reject so
    // the template-ctor fallback (`try_instantiate_ctor_template`)
    // gets a chance. CB-49 — `span<int> s(a)` where `a: array<int,
    // 4>` previously picked the copy ctor here, leaving the
    // matching `template<class U, size_t N> span(array<U,N>&)`
    // ctor uninstantiated.
    if (pt->kind == TypeKind::Struct
        && at->kind == TypeKind::Struct) {
        // The earlier same-class branch above already returned
        // for matching classes; reaching here means
        // pt->class_def != at->class_def.
        return -1;
    }
    // Both builtin / pointer — trust the builtin conversion path.
    // Tie-break by param's `&&` form so a dual-ctor primitive shape
    // `H(const T&) + H(T&&)` instantiated as `H<int> h(42);` doesn't
    // score-tie and fall through to the broken "stuff IntConst into
    // struct slot" fallback. Both bodies are observationally
    // equivalent for primitives — `T&& v ; s = static_cast<T&&>(v)`
    // and `const T& v ; s = v` both copy the int value — so picking
    // the `&&` form deterministically lands a working ctor. CB-88.
    // #2300 T3 review B2 — [over.ics.rank]/4: an exact match beats a
    // promotion beats a conversion. The arithmetic ranks come from the
    // ONE rule (`second_standard_conversion_rank`: identity by kind, a
    // promotion by semantics' [conv.prom] / [conv.fpprom] on the
    // target). Before T3 a `wchar_t` / `char32_t` / non-negative
    // unfixed-enum argument "matched exactly" the `int` / `unsigned`
    // constructor of its width, and nothing ranked `short -> int` above
    // `short -> unsigned`; without this tier every such argument scored
    // the conversion band against every integer constructor.
    // A pointer to member converts to `bool` alone, with the rank and the
    // one-sidedness of a pointer's (the end of this function).
    if (at->member_of && !pt->member_of) {
        return pt->kind == TypeKind::Bool && !class_declares_ctor_template(ctor.owning_class)
                   ? 20 : -1;
    }
    const bool arith_pair =
        (pt->kind == TypeKind::Int || pt->kind == TypeKind::Float
         || pt->kind == TypeKind::Bool)
        && (at->kind == TypeKind::Int || at->kind == TypeKind::Float
            || at->kind == TypeKind::Bool);
    if (arith_pair) {
        const int r = second_standard_conversion_rank(ti, at, pt);
        if (r == kScalarConvExact) return param_is_rvalue_ref(pv) ? 66 : 65;
        if (r == kScalarConvPromotion) {
            return param_is_rvalue_ref(pv) ? 64 : 63;
        }
        // Every other one is a conversion, of one rank: `unsigned` to
        // `double` is no worse than to `long` ([over.ics.scs]/3).
        return param_is_rvalue_ref(pv) ? 61 : 60;
    }
    if (pt->kind == at->kind) {
        // Tie-break by exact integer/float-width match — for a
        // partial-spec ctor pair `V(const T0&)` / `V(const T1&)`
        // with `T0=int, T1=long`, an `int` arg must prefer the T0
        // overload (exact width) over the T1 one (would require a
        // widening conversion). Without this both score 60 and
        // `pick_constructor_by_types` bails as ambiguous, leaving
        // the var-decl on the bare-init fallback. CB-115.
        // #2300 T3 — "exact" is the KIND (`long` and `long long` are two
        // types on every target, so a `long long` arg prefers the
        // `const long long&` ctor), a bit-field's width not counted.
        const bool exact_width =
            (pt->kind == TypeKind::Int && same_int_kind_identity(pt, at))
            || (pt->kind == TypeKind::Float
                && pt->float_.kind == at->float_.kind);
        if (exact_width) {
            // Within the exact-width band the existing CB-88
            // tiebreak still applies: prefer the `&&` form when a
            // dual-ctor primitive shape `H(const T&) + H(T&&)`
            // lands here with both same-width matches.
            return param_is_rvalue_ref(pv) ? 66 : 65;
        }
        if (param_is_rvalue_ref(pv)) return 61;
        return 60;
    }
    // A pointer argument can't implicitly convert to an arithmetic
    // parameter (C++ has no pointer→integer/float conversion without
    // an explicit cast). Reject so a non-template `(size_type, const
    // T&)` ctor loses to an exact-match `template<class It>(It, It)`
    // for a `(ptr, ptr)` call. CB-165.
    if (at->kind == TypeKind::Pointer
        && (pt->kind == TypeKind::Int
            || pt->kind == TypeKind::Float)) {
        return -1;
    }
    // #2715 — nor the other way: [conv.ptr]/1 converts to a pointer
    // only a NULL POINTER CONSTANT (an integer literal zero, or a
    // prvalue of `std::nullptr_t` — the arm above). A floating or
    // `bool` value is never one, so `C(int*)` is not a candidate for
    // `C c(1.0)`; scoring it 30 below crowned it over a constructor
    // template the deduce-and-instantiate rescue would have found
    // (`template<flt U> C(U)`), and the call passed the double to the
    // pointer parameter, silently. An INTEGER argument keeps the old
    // acceptance: this scorer cannot tell the literal `0` from any
    // other `int`.
    if (pt->kind == TypeKind::Pointer
        && (at->kind == TypeKind::Float || at->kind == TypeKind::Bool)) {
        return -1;
    }
    // #2020 — except to `bool`: [conv.bool] is a standard conversion
    // from a pointer, so `B(bool)` IS a converting constructor for an
    // `int*` (`std::vector<B> v{ip, ip}`, `B b = ip;`). Ranked below
    // every other builtin conversion ([over.ics.rank]/4.1: a sequence
    // that does not convert a pointer to bool is better than one that
    // does), so a pointer-typed candidate still wins against it.
    //
    // One-sided: a class that declares a constructor TEMPLATE keeps
    // the old rejection. The template (`template<class T> X(T*)`) is an
    // exact match that only the deduce-and-instantiate rescue can see,
    // and that rescue runs only when this concrete pick finds nothing —
    // crowning `X(bool)` here would hide the better candidate.
    if (at->kind == TypeKind::Pointer && pt->kind == TypeKind::Bool) {
        return class_declares_ctor_template(ctor.owning_class) ? -1 : 20;
    }
    return 30;
}

// #2532 — the user-defined conversion a REFERENCE parameter of `ctor`
// at `param_idx` is reached through, for [over.ics.rank]/3.3: `via`
// names the conversion (null = this position is not a user-defined
// conversion to a reference, or one this file cannot name), and
// `to_rvalue` says the conversion's result is a prvalue, which an
// rvalue reference binds ([over.ics.rank]/3.2.3). The two arms are
// exactly `ctor_param_score`'s user-defined tiers that can feed a
// reference: #544's converting constructor of the parameter's class
// (always a prvalue of that class — the same class and the same
// argument type name the same constructor, so the class IS its
// identity) and #2160's conversion function to a scalar (`p.fn`
// itself, a prvalue unless it returns a reference).
struct UdcRefBinding {
    const void* via = nullptr;
    const Type* target = nullptr;   // the referent, or the by-value type
    bool to_rvalue = false;
    bool is_ref = false;            // false: a by-value parameter
    bool rvalue_ref = false;
};

static UdcRefBinding udc_ref_binding(const ::target::TargetInfo& ti,
                                     const Function& ctor,
                                     std::size_t param_idx,
                                     const TypePtr& arg_type,
                                     bool arg_is_const, int arg_category) {
    UdcRefBinding out;
    if (param_idx + 1 >= ctor.params.size() || !ctor.params[param_idx + 1]) {
        return out;
    }
    const Variable& pv = *ctor.params[param_idx + 1];
    if (!pv.type) return out;
    out.is_ref = pv.type->kind == TypeKind::Reference;
    TypePtr pt = out.is_ref ? pv.type->pointee : pv.type;
    if (!pt) return out;
    TypePtr at = arg_type;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    if (!at) return out;
    out.target = pt;
    out.rvalue_ref = out.is_ref && pv.type->ref_is_rvalue;
    if (pt->kind == TypeKind::Struct && at->kind != TypeKind::Struct) {
        if (has_converting_ctor(ti, pt->class_def, at)) {
            out.via = pt->class_def;
            out.to_rvalue = true;
        }
        return out;
    }
    if (at->kind == TypeKind::Struct && at->class_def
        && pt->kind != TypeKind::Struct) {
        const ScalarConversionPick p = pick_argument_conversion(ti, at->class_def, pt, arg_is_const, arg_category);
        if (p.fn && p.fn->return_type) {
            out.via = p.fn;
            out.to_rvalue = p.fn->return_type->kind != TypeKind::Reference;
        }
    }
    return out;
}

// #2532 — [over.ics.rank]/3.3 with /3.2.3, for two candidates whose
// every argument scored the SAME: is `a` better than `b`? Per position,
// two user-defined conversion sequences through the SAME conversion
// (`udc_ref_binding`'s `via`) to the same referent are compared by
// their second standard conversion, where binding an rvalue reference
// to the conversion's prvalue beats binding an lvalue reference to it
// (`O(Str&&)` beats `O(const Str&)` from a `const char*`, both through
// `Str(const char*)` — std/optional's `optional(const T&)` /
// `optional(T&&)` pair). Every other position must declare the SAME
// parameter in both (`same_declared_param`) — an equal score there is
// no proof, the scorer being cv-blind — or the pair stays a tie; two
// DIFFERENT conversions never compare (/3.3 — `O(A&&)` vs
// `O(const B&)` stays ambiguous).
// Do `a` and `b` declare the SAME parameter at `param_idx`? The
// scorer cannot be trusted to have told two different ones apart: it
// peels the reference and the IR type carries no cv, so `int&` and
// `const int&` from an `int` lvalue score alike although
// [over.ics.rank]/3.2.6 orders them (#2532 review, b17). Same IR type
// (the reference form included) and the same cv on the declared
// referent (`is_cv_qualified_type`, read off the declaration's own
// type node); a parameter without one is not provably the same.
// The declared type node of `fn`'s parameter at `param_idx` (the AST
// spelling, cv included), or null.
static const Node* declared_param_type(const Function& fn,
                                       std::size_t param_idx) {
    const std::size_t k = param_idx + 1;
    if (k >= fn.params.size() || !fn.params[k]) return nullptr;
    const Variable& pv = *fn.params[k];
    return pv.ast_back && !pv.ast_back->children.empty()
               ? pv.ast_back->children[0].get() : nullptr;
}

// What the pointer or pointer-to-member type `t` spells points to (aliases
// and top-level cv peeled), or null when it spells neither.
static const Node* declared_pointee(const Node* t) {
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::PointerType || t->kind == NodeKind::MemberPointerType)
            return t->children.empty() ? nullptr : t->children[0].get();
        if (t->kind == NodeKind::QualifiedType)
            t = t->children.empty() ? nullptr : t->children[0].get();
        else
            t = value_category::alias_hop_through_pin(t);
    }
    return nullptr;
}

// The top-level cv of the type `t` spells, an array's being its element's
// ([basic.type.qualifier]/3): 1 = const, 2 = volatile.
static int declared_cv(const Node* t) {
    int cv = 0;
    for (int hop = 0; t && hop < 32; ++hop) {
        cv |= (value_category::is_cv_qualified_type(t, KeywordId::Const, {}) ? 1 : 0)
            | (value_category::is_cv_qualified_type(t, KeywordId::Volatile, {}) ? 2 : 0);
        if (t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ArrayType)
            t = t->children.empty() ? nullptr : t->children[0].get();
        else
            t = value_category::alias_hop_through_pin(t);
    }
    return cv;
}

static bool same_declared_param(const Function& a, const Function& b,
                                std::size_t param_idx) {
    const std::size_t k = param_idx + 1;
    const bool ha = k < a.params.size() && a.params[k];
    const bool hb = k < b.params.size() && b.params[k];
    if (!ha || !hb) return !ha && !hb;    // both in an ellipsis
    const Variable& pa = *a.params[k];
    const Variable& pb = *b.params[k];
    if (!pa.type || pa.type != pb.type) return false;
    if (pa.type->kind == TypeKind::Reference
        && pa.type->ref_is_rvalue != pb.type->ref_is_rvalue) {
        return false;
    }
    const Node* ta = declared_param_type(a, param_idx);
    const Node* tb = declared_param_type(b, param_idx);
    if (!ta || !tb) return false;
    for (KeywordId q : {KeywordId::Const, KeywordId::Volatile}) {
        if (value_category::is_cv_qualified_type(ta, q, {})
            != value_category::is_cv_qualified_type(tb, q, {})) {
            return false;
        }
    }
    // `int S::*` and `const int S::*` are one IR type as well.
    if (pa.type->member_of) {
        const Node* const ma = declared_pointee(ta);
        const Node* const mb = declared_pointee(tb);
        if (ma && mb && declared_cv(ma) != declared_cv(mb)) return false;
    }
    // #2593 — nor does it carry the cv of a POINTEE: `int*` and
    // `const int*` are one IR type, and two different parameters
    // ([over.ics.rank]/3.2.5 orders them). Every pointer level must be
    // read off both declarations and carry the same cv.
    TypePtr level = pa.type->kind == TypeKind::Reference ? pa.type->pointee
                                                         : pa.type;
    const auto to_pointer = [](const Node* t) -> const Node* {
        for (int hop = 0; t && hop < 16; ++hop) {
            if (t->kind == NodeKind::ReferenceType
                || t->kind == NodeKind::QualifiedType) {
                t = t->children.empty() ? nullptr : t->children[0].get();
                continue;
            }
            const Node* alias = value_category::alias_hop_through_pin(t);
            if (!alias) break;
            t = alias;
        }
        return t && t->kind == NodeKind::PointerType && !t->children.empty()
            ? t : nullptr;
    };
    while (level && level->kind == TypeKind::Pointer) {
        ta = to_pointer(ta);
        tb = to_pointer(tb);
        // Neither spelled as a pointer (`nullptr_t`, an array parameter):
        // nothing more to read, the historical answer stands.
        if (!ta && !tb) break;
        if (!ta || !tb) return false;
        ta = ta->children[0].get();
        tb = tb->children[0].get();
        if (declared_cv(ta) != declared_cv(tb)) return false;
        level = level->pointee;
    }
    return true;
}

// Does `fn` bind the user-defined conversion's prvalue `u` at
// `param_idx` to an lvalue reference that cannot take it — one that is
// not const, or is volatile ([dcl.init.ref]/5: only a `const`,
// non-`volatile` lvalue reference binds an rvalue)? Unknown cv (no
// declared type node) answers yes: not provably viable.
static bool udc_binds_nonconst_lvalue_ref(const UdcRefBinding& u,
                                          const Function& fn,
                                          std::size_t param_idx) {
    if (!u.via || !u.to_rvalue || !u.is_ref || u.rvalue_ref) return false;
    const Node* t = declared_param_type(fn, param_idx);
    return !t
        || !value_category::is_cv_qualified_type(t, KeywordId::Const, {})
        || value_category::is_cv_qualified_type(t, KeywordId::Volatile, {});
}

// #2283 — the cv-qualifiers the declared referent of `fn`'s reference
// parameter at `param_idx` carries, as a two-bit set (1 = const,
// 2 = volatile), or -1 when the parameter is no reference or its
// declaration is unreadable. Declared in callable_select.h (#1116).
int declared_referent_cv(const Function& fn, std::size_t param_idx) {
    const std::size_t k = param_idx + 1;
    if (k >= fn.params.size() || !fn.params[k] || !fn.params[k]->type
        || fn.params[k]->type->kind != TypeKind::Reference) {
        return -1;
    }
    const Node* t = declared_param_type(fn, param_idx);
    if (!t) return -1;
    int cv = 0;
    if (value_category::is_cv_qualified_type(t, KeywordId::Const, {})) cv |= 1;
    if (value_category::is_cv_qualified_type(t, KeywordId::Volatile, {})) cv |= 2;
    return cv;
}

// #2283 — does the [dcl.init.ref]/5 veto PROVE that `fn`'s parameter at
// `param_idx` binds argument `param_idx`? The two rules below order two
// bindings; they may only do so between two VIABLE ones, a fact the
// cv-blind scorer cannot supply (`int&` from a prvalue scores like
// `const int&`).
static bool veto_proves_binding(const BindingVeto* veto, const Function& fn,
                                std::size_t param_idx) {
    return veto
        && veto->answer(fn, param_idx, param_idx + 1) == BindingAnswer::Binds;
}

// [over.ics.rank]/3.2.5 — of two conversions to the same pointer (or data
// member pointer) type but for the cv of what it points to, the one that adds
// less cv: +1 `a`, -1 `b`, 0 when the declarations do not order them. Both
// are viable and rank alike (`BindingVeto::standard_rank`), as `int*` does to
// `void*` and `const void*`.
static int pointee_cv_order(const Function& a, const Function& b, std::size_t i) {
    const Node* ta = declared_pointee(declared_param_type(a, i));
    const Node* tb = declared_pointee(declared_param_type(b, i));
    // One level only: at more the cv of the levels between counts too.
    if (!ta || !tb || declared_pointee(ta) || declared_pointee(tb)) return 0;
    const int ca = declared_cv(ta), cb = declared_cv(tb);
    if (ca == cb) return 0;
    return (ca & cb) == ca ? 1 : (ca & cb) == cb ? -1 : 0;
}

// Do the IR types of a pointer, pointer-to-member, array or function argument
// and of a parameter (or its referent) allow a conversion, the cv of what
// they point to apart, which they do not carry ([conv.ptr], [conv.mem],
// [conv.fctptr])?
static bool pointer_types_convert(TypePtr from, TypePtr to) {
    if (from->member_of || to->member_of) {
        if (!from->member_of || !to->member_of) return false;
        if (from->member_of != to->member_of
            && !class_has_base(to->member_of, from->member_of)) {
            return false;
        }
        if (from->member_type || to->member_type)
            return from->member_type == to->member_type;
        const TypePtr f = from->pointee, t = to->pointee;
        // `this` comes first, and is a pointer to the class of each.
        return f && t && f->return_type == t->return_type
            && f->param_types.size() == t->param_types.size()
            && !f->param_types.empty()
            && std::equal(f->param_types.begin() + 1, f->param_types.end(),
                          t->param_types.begin() + 1)
            && (f->fn_quals == t->fn_quals
                || ((f->fn_quals & kFnQualNoexcept)
                    && (f->fn_quals & ~kFnQualNoexcept) == t->fn_quals));
    }
    if (to->kind == TypeKind::Array)
        return from->kind == TypeKind::Array && from->array.elem == to->array.elem
            && (from->array.size == to->array.size || !from->array.size || !to->array.size);
    const auto pointee = [](const TypePtr& t) -> TypePtr {
        return t->kind == TypeKind::Pointer ? t->pointee
             : t->kind == TypeKind::Array ? t->array.elem : t;
    };
    from = pointee(from);
    to = pointee(to);
    if (!from || !to || from == to) return true;
    if (from->kind == TypeKind::Function || to->kind == TypeKind::Function)
        return function_pointer_type_compatible(from, to);
    return to->kind == TypeKind::Void
        || (from->kind == TypeKind::Struct && to->kind == TypeKind::Struct
            && class_has_base(from->class_def, to->class_def));
}

// Are both of a pointer, pointer-to-member, array or function type (or a
// reference to one)? The scores of such a pair say nothing about a conversion.
static bool pointer_like_pair(TypePtr arg, TypePtr param) {
    for (TypePtr* t : {&arg, &param}) {
        if (*t && (*t)->kind == TypeKind::Reference) *t = (*t)->pointee;
        if (!*t || !((*t)->member_of || (*t)->kind == TypeKind::Pointer
                     || (*t)->kind == TypeKind::Array || (*t)->kind == TypeKind::Function))
            return false;
    }
    return true;
}

// Is `arg` of an integer type and `param` (or its referent) a pointer?
static bool integer_at_pointer(TypePtr arg, TypePtr param) {
    if (arg && arg->kind == TypeKind::Reference) arg = arg->pointee;
    if (param && param->kind == TypeKind::Reference) param = param->pointee;
    return arg && param && arg->kind == TypeKind::Int && !arg->member_of
        && (param->kind == TypeKind::Pointer || param->member_of);
}

// Is argument `i`, of the IR type `arg`, proven not to convert to the
// parameter of `fn` it initialises? The semantic rank alone is no proof for
// two pointer types: it answers "not convertible" for a class relation it
// does not find (a base that is a template's specialization) and a type it
// does not read (`f<long>`, an overloaded name). Where the IR types allow the
// conversion, only the cv may rule it out.
static bool proven_unconvertible(const BindingVeto& veto, const Function& fn,
                                 std::size_t i, TypePtr arg) {
    if (veto.standard_rank(fn, i, i + 1) != -1) return false;
    TypePtr to = fn.params[i + 1]->type;
    if (arg && arg->kind == TypeKind::Reference) arg = arg->pointee;
    if (to && to->kind == TypeKind::Reference) to = to->pointee;
    return !pointer_like_pair(arg, to) || !pointer_types_convert(arg, to)
        || veto.cv_rules_out(fn, i, i + 1);
}

// #2283 — one argument position of two tied candidates, ordered by the
// two [over.ics.rank] rules the scorer's bands cannot see: /3.2.6 (two
// reference bindings to the same type, the less cv-qualified referent
// is better — `P(int&)` over `P(const int&)` from a non-const `int`
// lvalue) and /4.4.4 (two derived-to-base conversions of the same
// argument class, the nearer base is better — `T(P)` over `T(B)` from
// a `D : P : B`, by value or by reference alike, never mixed). #2593
// adds two by-value NON-class parameters: the semantic rank a function
// call gives the argument (pointee cv, `B*` / `void*`, `nullptr_t`),
// then /4.4.3 for two base pointers. +1: `a` is better here, -1: `b`
// is, 0: neither rule decides (the caller then needs the two
// declarations to be identical).
static int ics_rank_position(const Function& a, const Function& b,
                             std::size_t i, const TypePtr& arg_type,
                             const BindingVeto* veto) {
    const std::size_t k = i + 1;
    if (k >= a.params.size() || k >= b.params.size() || !a.params[k]
        || !b.params[k] || !a.params[k]->type || !b.params[k]->type) {
        return 0;
    }
    const TypePtr ta = a.params[k]->type;
    const TypePtr tb = b.params[k]->type;
    const bool ra = ta->kind == TypeKind::Reference;
    const bool rb = tb->kind == TypeKind::Reference;
    const TypePtr pa = ra ? ta->pointee : ta;
    const TypePtr pb = rb ? tb->pointee : tb;
    if (!pa || !pb) return 0;
    // Of two derived-to-base pointer conversions of one argument, the one
    // to the nearer base is better (/4.4.3), whatever cv either adds.
    const auto nearer_base_pointer = [&]() -> int {
        TypePtr at = arg_type;
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        const auto pointee_class = [](const TypePtr& t) -> const Class* {
            return t && t->kind == TypeKind::Pointer && t->pointee
                    && t->pointee->kind == TypeKind::Struct
                ? t->pointee->class_def : nullptr;
        };
        const Class* ac = pointee_class(at);
        const Class* ca = pointee_class(pa);
        const Class* cb = pointee_class(pb);
        if (!ac || !ca || !cb || ca == cb || ac == ca || ac == cb
            || !class_has_base(ac, ca) || !class_has_base(ac, cb)) {
            return 0;
        }
        return class_has_base(ca, cb) ? 1 : class_has_base(cb, ca) ? -1 : 0;
    };
    const auto rank_of = [&](const Function& f) {
        const int r = veto->standard_rank(f, i, k);
        return r != -1 || proven_unconvertible(*veto, f, i, arg_type)
            ? r : BindingVeto::kRankUnknown;
    };
    // [over.ics.ref] — a reference converts its argument as its referent
    // taken by value would: `D(int* const&)` before `D(const void*)` from an
    // `int*` (/3.2.2), and before `D(const int*)` (/3.2.1: an identity
    // before any other conversion).
    if ((ra || rb) && veto && pa->kind != TypeKind::Struct
        && pb->kind != TypeKind::Struct) {
        const int sa = rank_of(a);
        const int sb = rank_of(b);
        const int la = veto->standard_tier(a, i, k);
        const int lb = veto->standard_tier(b, i, k);
        if (la >= 0 && sb == -1) return 1;
        if (lb >= 0 && sa == -1) return -1;
        if (la >= 0 && lb >= 0) {
            if (la != lb) return la < lb ? 1 : -1;
            if (const int near = nearer_base_pointer()) return near;
            // The cv that a reference to an array adds is no conversion.
            const bool one = (pa->kind == TypeKind::Array) != (pb->kind == TypeKind::Array);
            const bool ia = sa == 0 || (one && la == 0 && pa->kind == TypeKind::Array);
            const bool ib = sb == 0 || (one && lb == 0 && pb->kind == TypeKind::Array);
            if (ia != ib) return ia ? 1 : -1;
        }
    }
    if (ra != rb) return 0;
    if (ra && ta->ref_is_rvalue != tb->ref_is_rvalue) {
        // The pointer that a closure converts to is an rvalue, which `F&&` binds before
        // `const F&` (/3.2.3).
        TypePtr at = arg_type;
        if (at && at->kind == TypeKind::Reference) at = at->pointee;
        const bool closure = pa == pb && pa->kind == TypeKind::Pointer && at
            && at->kind == TypeKind::Struct && closure_has_function_pointer_conversion(at->class_def);
        // So is what is made of another pointer or of a function, and `T*&&` takes no lvalue `T*`.
        const bool pointer = pa == pb && pa->kind == TypeKind::Pointer && at
            && (at->kind == TypeKind::Pointer || at->kind == TypeKind::Function);
        return !closure && !pointer ? 0 : ta->ref_is_rvalue ? 1 : -1;
    }
    // #2593 — two BY-VALUE non-class parameters. The scorer's pointer
    // band is one number for every pointer conversion, so what orders
    // them is the rank a function call gives the same argument
    // (`BindingVeto::standard_rank`, overload_conversions.cpp's ranker): the pointee
    // cv /3.2.5 (`int* -> int*` over `int* -> const int*`), /4.4.2
    // (`D* -> B*` over `D* -> void*`), `nullptr -> nullptr_t` over
    // `nullptr -> T*`. A candidate that rank proves not viable (`int*`
    // from a `const int*`) loses to a viable one. Equal ranks leave
    // /4.4.3, which that additive rank cannot carry: of two derived-to-
    // base POINTER conversions of the same argument, the one to the
    // nearer base is better — the pointer twin of /4.4.4 below.
    if (!ra && !rb && pa->kind != TypeKind::Struct
        && pb->kind != TypeKind::Struct) {
        if (!veto) return 0;
        const int sa = rank_of(a);
        const int sb = rank_of(b);
        if (sa == BindingVeto::kRankUnknown || sb == BindingVeto::kRankUnknown
            || (sa < 0 && sb < 0)) {
            return 0;
        }
        if (sb < 0) return 1;
        if (sa < 0) return -1;
        if (const int near = nearer_base_pointer()) return near;
        if (sa != sb) return sa < sb ? 1 : -1;
        if (ta == tb) {
            // Not for a null pointer constant: it is no pointer to add cv
            // to, and `C(int*)` / `C(const int*)` tie from `nullptr`.
            TypePtr from = arg_type;
            if (from && from->kind == TypeKind::Reference) from = from->pointee;
            const bool pointer = from
                && (from->member_of
                    || (from->kind == TypeKind::Pointer && from->pointee
                        && from->pointee->kind != TypeKind::Void));
            return pointer ? pointee_cv_order(a, b, i) : 0;
        }
        return 0;
    }
    // A reference binding is ordered only between two PROVEN bindings.
    if (ra && (!veto_proves_binding(veto, a, i)
               || !veto_proves_binding(veto, b, i))) {
        return 0;
    }
    if (ra && pa == pb) {
        // /3.2.6 — same referent type, differing cv: the referent of
        // the better one is the strictly LESS qualified.
        const int ca = declared_referent_cv(a, i);
        const int cb = declared_referent_cv(b, i);
        if (ca < 0 || cb < 0 || ca == cb) return 0;
        if ((ca & cb) == ca) return 1;
        if ((ca & cb) == cb) return -1;
        return 0;
    }
    TypePtr at = arg_type;
    if (at && at->kind == TypeKind::Reference) at = at->pointee;
    if (!at || at->kind != TypeKind::Struct || !at->class_def
        || pa->kind != TypeKind::Struct || pb->kind != TypeKind::Struct
        || !pa->class_def || !pb->class_def || pa->class_def == pb->class_def
        || at->class_def == pa->class_def || at->class_def == pb->class_def
        || !class_has_base(at->class_def, pa->class_def)
        || !class_has_base(at->class_def, pb->class_def)) {
        return 0;
    }
    // /4.4.4 — both are derived-to-base conversions of the argument's
    // class; the one to the MORE derived base is better.
    if (class_has_base(pa->class_def, pb->class_def)) return 1;
    if (class_has_base(pb->class_def, pa->class_def)) return -1;
    return 0;
}

// #2283 r2 — may the /3.2.6 + /4.4.4 orderings below decide a tie at
// all? They compare the candidates `pick_constructor_by_types` scored,
// and those are the class's constructor `Function`s; the implicitly
// declared copy / move constructors are candidates too
// ([class.copy.ctor]/6-8) but have NO `Function` when the synthesis kept
// none (a trivial one). For a single argument of `cls` or of a class
// derived from it, that missing candidate binds `const cls&` / `cls&&`
// to the argument — an identity or the NEAREST base — and may beat
// every tied one (`T(B&)` vs `T(const B&)` for a `T` lvalue: the
// implicit `T(const T&)` wins). So the orderings are only allowed when
// the set is complete for that argument: the class has a copy
// constructor `Function` and either a move constructor `Function` or a
// USER-declared copy constructor (which suppresses the implicit move,
// [class.copy.ctor]/8). Otherwise the tie stays a tie (null), exactly as
// before #2283, and the copy route decides.
static bool special_ctor_may_be_missing(const Class* cls,
                                        const std::vector<TypePtr>& arg_types) {
    if (!cls || arg_types.size() != 1 || !arg_types[0]) return false;
    TypePtr at = arg_types[0];
    if (at->kind == TypeKind::Reference) at = at->pointee;
    if (!at || at->kind != TypeKind::Struct || !at->class_def) return false;
    if (at->class_def != cls && !class_has_base(at->class_def, cls)) return false;
    const Function* copy = nullptr;
    const Function* move = nullptr;
    for (const Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls) continue;
        // #1116 — [class.copy.ctor]/1, /3: a specialization of a
        // constructor TEMPLATE is never a copy or move constructor, so an
        // instance `V(V&)` [U = V] filed by an earlier pick does not stand
        // in for the implicit `V(const V&)`, which is still declared.
        if (m->is_template_instance) continue;
        if (!ctor_accepts_arity(*m, 1) || m->params.size() < 2 || !m->params[1]
            || !m->params[1]->type) {
            continue;
        }
        const TypePtr pt = m->params[1]->type;
        if (pt->kind != TypeKind::Reference || !pt->pointee
            || pt->pointee->kind != TypeKind::Struct
            || pt->pointee->class_def != cls) {
            continue;
        }
        if (pt->ref_is_rvalue) { if (!move) move = m; }
        else if (!copy) copy = m;
    }
    if (!copy) return true;
    return !move && copy->implicitly_declared;
}

// #2941 — the missing implicitly declared copy constructor as a
// CANDIDATE, not only as a tie-breaker's excuse. A trivial implicit copy
// / move constructor keeps no `Function` (the synthesis discards a
// call-free body, #1384), so the scorer never sees it — and a converting
// constructor that takes the argument through a derived-to-base
// conversion (`D(const B&)` for a `D` source, `struct D : B`) was then
// the only candidate and won outright: `D e(d)`, `new D(d)`, `D(d)` ran
// the converting constructor instead of copying. [over.ics.rank]/3.2.2
// and [over.best.ics]/6: the implicit `D(const D&)` binds a `D` by
// identity (Exact Match), which beats the Conversion rank of every
// derived-to-base binding, and for a source of a class derived from `D`
// /4.4.4 prefers the nearer base, `D` itself.
//
// Returns the sum (the same scale as `pick_constructor_by_types`, with
// its full-arity point) that missing candidate scores for the one
// argument, or -1 when there is no such candidate to speak for: more or
// fewer than one argument, an argument that is not `cls` or a class
// derived from it, a copy constructor `Function` that is scored itself,
// a user-declared move constructor (the implicit copy is then DELETED,
// [class.copy.ctor]/6 — the synthesis keeps no Function for it either,
// and deferring would copy a class the program may not copy), or a
// one-argument constructor whose parameter did not lower (the self-
// referential `const X&` inside X's own definition, which may BE the
// copy constructor). An rvalue is scored at the copy's binding (90 / 84)
// even when an implicit move would score higher: a lower bound only
// defers fewer picks. `arg_cls_out` receives the argument's class.
static int missing_implicit_copy_sum(const Class* cls,
                                     const std::vector<TypePtr>& arg_types,
                                     const Class** arg_cls_out) {
    if (!cls || arg_types.size() != 1 || !arg_types[0]) return -1;
    const TypePtr& raw = arg_types[0];
    const bool arg_is_rref = raw->kind == TypeKind::Reference
        && raw->ref_is_rvalue;
    TypePtr at = raw->kind == TypeKind::Reference ? raw->pointee : raw;
    if (!at || at->kind != TypeKind::Struct || !at->class_def) return -1;
    const Class* ac = at->class_def;
    if (ac != cls && !class_has_base(ac, cls)) return -1;
    for (const Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls) continue;
        if (m->is_template_instance) continue;   // never a copy/move ctor
        if (!ctor_accepts_arity(*m, 1) || m->params.size() < 2
            || !m->params[1]) {
            continue;
        }
        const TypePtr pt = m->params[1]->type;
        if (!pt || (pt->kind == TypeKind::Reference && !pt->pointee)) {
            return -1;
        }
        if (pt->kind != TypeKind::Reference
            || pt->pointee->kind != TypeKind::Struct
            || pt->pointee->class_def != cls) {
            continue;
        }
        if (!pt->ref_is_rvalue) return -1;            // a copy ctor exists
        if (!m->implicitly_declared) return -1;       // user move ctor
    }
    if (arg_cls_out) *arg_cls_out = ac;
    if (ac == cls) return (arg_is_rref ? 90 : 100) + 1;
    return (arg_is_rref ? 84 : 85) + 1;
}

// #2941 — does the missing implicit copy constructor (scored `sum` by
// `missing_implicit_copy_sum`) beat candidate `fn`, scored `fn_sum`?
// A higher score is enough; on an equal one, a source of a class
// DERIVED from `cls` binds `const cls&` through the nearer base than a
// parameter naming a proper base of `cls` ([over.ics.rank]/4.4.4: `E`
// → `const D&` over `E` → `const B&` for `E : D : B`).
static bool missing_implicit_copy_beats(const Class* cls, const Class* arg_cls,
                                        int sum, const Function& fn,
                                        int fn_sum) {
    if (sum > fn_sum) return true;
    if (sum < fn_sum || arg_cls == cls) return false;
    if (fn.params.size() < 2 || !fn.params[1] || !fn.params[1]->type) {
        return false;
    }
    TypePtr pt = fn.params[1]->type;
    if (pt->kind == TypeKind::Reference) pt = pt->pointee;
    return pt && pt->kind == TypeKind::Struct && pt->class_def
        && pt->class_def != cls && class_has_base(cls, pt->class_def);
}

static bool udc_ref_binding_better(const ::target::TargetInfo& ti,
                                   const Function& a, const Function& b,
                                   const std::vector<TypePtr>& arg_types,
                                   const std::vector<bool>* arg_is_const,
                                   const BindingVeto* veto,
                                   bool standard_orderings) {
    bool better = false;
    for (std::size_t i = 0; i < arg_types.size(); ++i) {
        const bool is_const =
            arg_is_const && i < arg_is_const->size() && (*arg_is_const)[i];
        const int category = ctor_argument_category(arg_types[i]);
        const UdcRefBinding ua = udc_ref_binding(ti, a, i, arg_types[i], is_const, category);
        const UdcRefBinding ub = udc_ref_binding(ti, b, i, arg_types[i], is_const, category);
        // A NON-const (or volatile) lvalue reference cannot bind the
        // conversion's prvalue ([dcl.init.ref]/5), so such a candidate is not
        // viable at all — a fact the scorer cannot see (it scores the
        // reference like `const T&`). Ordering against it would crown
        // or keep a candidate on a non-viable binding (review r2: e1,
        // e11 picked the wrong ctor), so the tie-break refuses and the
        // pair stays a loud tie. One-sided: `O(Str&)` + `O(Str&&)` is
        // loud too, where only `O(Str&&)` is viable.
        if (udc_binds_nonconst_lvalue_ref(ua, a, i)
            || udc_binds_nonconst_lvalue_ref(ub, b, i)) {
            return false;
        }
        const bool same_udc = ua.via && ua.via == ub.via
            && ua.target == ub.target && ua.to_rvalue && ub.to_rvalue;
        if (same_udc && ua.is_ref && ub.is_ref
            && ua.rvalue_ref != ub.rvalue_ref) {
            // The compared pair: /3.2.3.
            if (ua.rvalue_ref) better = true;
            else return false;
            continue;
        }
        if (same_declared_param(a, b, i)) continue;
        // #2283 — /3.2.6 and /4.4.4, the orderings of two STANDARD
        // conversion sequences the scorer's bands flatten.
        if (standard_orderings && !ua.via && !ub.via) {
            const int r = ics_rank_position(a, b, i, arg_types[i], veto);
            if (r > 0) { better = true; continue; }
            if (r < 0) return false;
        }
        // Any other position may decide nothing, which only two
        // identical declarations prove. An equal score is no proof —
        // the scorer is cv-blind (review r1: `O(const Str&, int&)` vs
        // `O(Str&&, const int&)` is ambiguous, never a pick).
        return false;
    }
    return better;
}

static const Type* il_element_type(const Type* t);

// #3034 — [over.ics.list]/5: a one-element braced list `{x}` at an
// `std::initializer_list<E>` parameter converts `x` to E, and
// [over.ics.rank]/3.1 ranks that sequence above every sequence to a
// parameter that is not an initializer_list (`U(initializer_list<int>)`
// beats `U(int)` for `U u({5})`). The argument slot carries the
// ELEMENT's type (the list's one element is lowered in its place),
// which against the initializer_list class scored as no conversion at
// all: `U u({5})` over `U(initializer_list<int>)` reached no
// constructor, and the caller wrote the class member by member.
// -2: not this arm's (the parameter is no initializer_list, or the
// element or E is not arithmetic); otherwise 67..69 by the element's
// conversion rank — above the 60..66 of every arithmetic match to a
// parameter that is not a list. An element that is itself a braced
// list (`m({{1, 2}})` over `unordered_map(initializer_list<value_type>)`)
// has no type: at an initializer_list of a CLASS E it list-initialises
// the E, and scores 67 — above the conservative 1 an untyped argument
// gets at every other parameter. The argument itself is built as an
// initializer_list of one E by `build_deferred_brace_args`. A list of
// several braced lists (`j({{1, 2}, {3, 4}})`) or of several arithmetic
// elements (`v({1, 2})`) is the same case, with no type in its slot.
// An element that is an object of the class E or of one derived from it
// (`V v({w})` over `V(initializer_list<W>)` beside `V(const W&)`) needs no
// user-defined conversion, and the list still ranks above the reference
// bound to it: 120, over every score of an exact class match.
// Is `pv` spelled `[cv] [std::]initializer_list<E> [&|&&]` with E a
// fundamental arithmetic type spelled as such (`int`, `unsigned char`,
// `const double`) — never an enumeration, a class or an alias whose
// target this does not chase?
static bool il_param_elem_spelled_arithmetic(const Variable& pv) {
    const Node* pty = param_type_ast_peeled(pv);
    if (!pty || pty->kind != NodeKind::TemplateId || pty->children.size() < 2
        || !pty->children[1]
        || pty->children[1]->kind != NodeKind::TemplateArgList
        || pty->children[1]->children.size() != 1)
        return false;
    const Node* a = pty->children[1]->children[0].get();
    while (a && a->kind == NodeKind::QualifiedType && !a->children.empty())
        a = a->children[0].get();
    return a && a->kind == NodeKind::BuiltinType
        && a->keyword_id != KeywordId::Void
        && a->keyword_id != KeywordId::Nullptr
        && a->keyword_id != KeywordId::Auto;
}

// `{}` against a parameter ([over.ics.list]): a scalar takes it by the
// identity conversion (/10.2) and so does an `initializer_list<X>` (/6.1),
// which goes before the scalar ([over.ics.rank]/3.1), a class by a user-defined
// one (/7, /8), and of those the parameter of the copy or move constructor of `cls` is no
// candidate for `S x{{}}` at all ([over.best.ics.general]/4): `S(int = 7)`
// is `S(0)` there. -2: not this case.
static int empty_list_score(const Class* cls, const Variable& pv,
                            bool only_argument) {
    TypePtr t = pv.type;
    if (t && t->kind == TypeKind::Reference) t = t->pointee;
    if (!t) return -2;
    if (t->kind != TypeKind::Struct) return 3;
    if (is_initializer_list_type(t)) return 4;
    return only_argument && t->class_def == cls ? 1 : 2;
}

static int brace1_initializer_list_score(const ::target::TargetInfo& ti,
                                         const Variable& pv,
                                         TypePtr elem_type,
                                         Brace1Elem elem_kind) {
    if (!pv.type || !is_initializer_list_type(pv.type)) return -2;
    const Type* et = il_element_type(pv.type);
    if (elem_kind == Brace1Elem::BracedList && !elem_type) {
        return et && et->kind == TypeKind::Struct && et->class_def ? 67 : -2;
    }
    if (et && et->kind == TypeKind::Struct && et->class_def) {
        const Type* a = elem_type;
        if (a && a->kind == TypeKind::Reference) a = a->pointee;
        if (a && a->kind == TypeKind::Struct && a->class_def
            && (a->class_def == et->class_def
                || class_has_base(a->class_def, et->class_def)))
            return 120;
    }
    // `Role({Read})` over `Role(std::initializer_list<Permission>)`: the element's own enumeration.
    if (et && same_enumeration(elem_type, et)) return 69;
    // The IR types an enumeration as an Int, but no implicit conversion
    // takes an `int` to an enumeration or a scoped enumeration to an
    // `int` ([conv.integral], [dcl.enum]/10): `std::vector<Color>
    // v({3})` is `vector(size_type)`, never the list. So the arithmetic
    // arm needs both sides PROVEN non-enumeration arithmetic on the
    // AST: the element by `brace1_elem_kind` (a literal, or a clause
    // whose type spells a fundamental type), E by the parameter's
    // spelling. Anything else is left to the other arms, as before.
    // An enumerator of an UNSCOPED enumeration promotes or converts to
    // an arithmetic E ([conv.prom]/3, [conv.integral]) — never exactly.
    if ((elem_kind != Brace1Elem::Arithmetic
         && elem_kind != Brace1Elem::UnscopedEnum)
        || !il_param_elem_spelled_arithmetic(pv))
        return -2;
    if (!elem_type && elem_kind == Brace1Elem::Arithmetic)
        return 67;   // several elements: `std::vector<int> v({1, 2})`
    if (elem_type && elem_type->kind == TypeKind::Reference)
        elem_type = elem_type->pointee;
    auto arithmetic = [](const Type* t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float
                     || t->kind == TypeKind::Bool);
    };
    if (!arithmetic(et) || !arithmetic(elem_type)) return -2;
    const int r = second_standard_conversion_rank(ti, elem_type, et);
    if (elem_kind == Brace1Elem::UnscopedEnum)
        return r == kScalarConvConversion ? 67 : 68;
    if (r == kScalarConvExact) return 69;
    if (r == kScalarConvPromotion) return 68;
    return 67;
}

// Is user parameter `i` of `ctor` a class, or a reference to one, and the
// argument of a type that is no class?
static bool takes_class_from_non_class(const Function& ctor, std::size_t i,
                                       const TypePtr& arg) {
    if (!arg || i + 1 >= ctor.params.size() || !ctor.params[i + 1]) return false;
    TypePtr p = ctor.params[i + 1]->type;
    if (p && p->kind == TypeKind::Reference) p = p->pointee;
    const TypePtr a = arg->kind == TypeKind::Reference ? arg->pointee : arg;
    return p && p->kind == TypeKind::Struct && a && a->kind != TypeKind::Struct;
}

// `T(e)`, `e` of another class: is there a conversion function that makes a `T`? Then no
// constructor is reached by a second one, and the `T` it makes is the object (CWG2327).
static bool conversion_function_makes(const Class* cls, TypePtr from, bool is_const) {
    if (from && from->kind == TypeKind::Reference) from = from->pointee;
    if (!from || from->kind != TypeKind::Struct || !from->class_def || from->class_def == cls
        || class_is_base_of(cls, from->class_def)) return false;
    for (const Function* m : conversion_functions_in_hierarchy(from->class_def)) {
        if (m && m->return_type && m->return_type->kind == TypeKind::Struct && m->return_type->class_def == cls
            && m->ref_qualifier == Function::RefQualifier::None && (!is_const || m->is_const_method)) return true;
    }
    return false;
}

// Is user parameter `i` of `ctor` a class, or a reference to one that binds a
// temporary, and the argument an object of another class, not derived from it?
static bool takes_class_from_other_class(const Function& ctor, std::size_t i, const TypePtr& arg) {
    if (!arg || i + 1 >= ctor.params.size() || !ctor.params[i + 1]) return false;
    TypePtr p = ctor.params[i + 1]->type;
    if (p && p->kind == TypeKind::Reference) p = p->pointee;
    const TypePtr a = arg->kind == TypeKind::Reference ? arg->pointee : arg;
    return p && a && p->kind == TypeKind::Struct && a->kind == TypeKind::Struct
        && p->class_def && a->class_def && p->class_def != a->class_def
        && !class_has_base(a->class_def, p->class_def)
        && !is_nonconst_lvalue_ref_param(*ctor.params[i + 1]);
}

// Does argument `i` of the constructor convert from a pointer, or a pointer to member, to `bool` ([conv.bool])?
static bool pointer_to_bool(const Function& ctor, std::size_t i, TypePtr arg) {
    const auto referent = [](TypePtr t) { return t && t->kind == TypeKind::Reference ? t->pointee : t; };
    const TypePtr to = i + 1 < ctor.params.size() && ctor.params[i + 1] ? referent(ctor.params[i + 1]->type) : nullptr;
    const TypePtr from = referent(arg);
    return to && from && to->kind == TypeKind::Bool && (from->kind == TypeKind::Pointer || from->member_of);
}

// Type-aware ctor pick. Filters by arg count (with the
// `ctor_trailing_defaults` window) then scores each candidate
// against the supplied arg types; picks the strict best.
Function* pick_constructor_by_types(const ::target::TargetInfo& ti, Class* cls,
                            const std::vector<TypePtr>& arg_types,
                            bool allow_udc, bool allow_explicit,
                            const std::vector<bool>* arg_is_null,
                            const std::vector<std::size_t>* arg_brace_elems,
                            const std::vector<bool>* arg_is_const,
                            const BindingVeto* veto,
                            bool* ambiguous_out,
                            const std::vector<Brace1Elem>* brace1_elems,
                            bool list_of_one_list) {
    if (ambiguous_out) *ambiguous_out = false;
    if (allow_udc && allow_explicit && arg_types.size() == 1
        && conversion_function_makes(cls, arg_types[0], !arg_is_const || arg_is_const->empty() || arg_is_const->front()))
        allow_udc = false;
    Function* best = nullptr;
    int best_score = -1;
    bool ambiguous = false;
    // #2532 — every viable candidate's per-argument scores, for the
    // [over.ics.rank]/3.3 tie-break below.
    struct Scored { Function* fn; int sum; std::vector<int> per_arg; };
    std::vector<Scored> viable;
    // #2930 — [over.ics.rank]/4.4.4 (and /4 ranks): for ONE argument of
    // `cls` or of a class derived from it, the implicitly declared copy /
    // move constructor binds `const cls&` / `cls&&` to it — an identity
    // or the nearest base — so it beats every constructor whose parameter
    // is (a reference to) a PROPER base of `cls`, a farther derived-to-
    // base conversion. That candidate has no `Function` when the
    // synthesis kept none (a trivial one), so the scorer below would
    // crown `D(const B&)` for `D e(d)`. Drop such candidates here; when
    // nothing is left the caller's copy route — the implicit constructor
    // itself — decides.
    const bool implicit_copy_missing =
        special_ctor_may_be_missing(cls, arg_types);
    for (Function* m : cls->methods) {
        if (!m->is_constructor) continue;
        if (m->owning_class != cls) continue;
        if (implicit_copy_missing && m->params.size() >= 2 && m->params[1]
            && m->params[1]->type) {
            TypePtr pt = m->params[1]->type;
            if (pt->kind == TypeKind::Reference) pt = pt->pointee;
            if (pt && pt->kind == TypeKind::Struct && pt->class_def
                && pt->class_def != cls
                && class_has_base(cls, pt->class_def)) {
                continue;
            }
        }
        // #1062 — [over.match.copy]/1: in a copy-initialisation
        // context an `explicit` constructor is not a candidate at all.
        if (!allow_explicit && m->is_explicit) continue;
        // #544 — the UDC rank (0) collides with CB-155's "exact
        // match" sentinel below, which no direct scoring band ever
        // produces (so that rule reads today as "never crown a
        // template-ctor instance here"). Keep template instances out
        // of the UDC retry entirely rather than let rank 0 become
        // their loophole.
        if (allow_udc && m->is_template_instance) continue;
        const std::size_t user_params = m->params.size() >= 1
                                          ? m->params.size() - 1
                                          : 0;
        // Accept calls with fewer args than the ctor has if the
        // missing trailing positions all carry default-init
        // expressions in the source. `complex<T>(T r = 0, T i = 0)`
        // invoked as `complex<double>(5.0)` matches via `defaults`
        // filling slot 1. Without this the picker rejected
        // the only viable ctor, var-decl lowering fell through to
        // a non-ctor path, and the local was stored as a scalar
        // FloatConst (CB-46).
        if (!ctor_accepts_arity(*m, arg_types.size())) continue;
        if (list_of_one_list && m->params.size() >= 2 && m->params[1]
            && m->params[1]->type) {
            TypePtr pt = m->params[1]->type;
            if (pt->kind == TypeKind::Reference) pt = pt->pointee;
            if (pt && pt->class_def == cls) continue;
        }
        if (arg_types.size() == 1 && m->inherited_from
            && inherited_ctor_excluded_for_one_argument(*m, cls)) {
            continue;
        }
        int sum = 0;
        bool reject = false;
        std::vector<int> per_arg(arg_types.size(), 0);
        for (std::size_t i = 0; i < arg_types.size(); ++i) {
            // Ellipsis arguments rank below every fixed-parameter match.
            if (i >= user_params) continue;
            const bool is_null_arg =
                arg_is_null && i < arg_is_null->size() && (*arg_is_null)[i];
            // #1731 — [over.ics.list]/10: a braced-init-list of two or
            // more elements has NO implicit conversion sequence to a
            // non-class, non-array parameter (only `{}` and `{x}` do),
            // so such a candidate is not viable. The braced argument
            // carries no type (it is built once the ctor is picked),
            // which `ctor_param_score` reads as an accept — without
            // this, `C(int, int)` tied `C(int, std::vector<int>)` for
            // `C c(1, {2, 3})` and the tie dropped the ctor route.
            if (arg_brace_elems && i < arg_brace_elems->size()
                && (*arg_brace_elems)[i] >= 2 && i + 1 < m->params.size()
                && m->params[i + 1] && m->params[i + 1]->type) {
                const Type* pty = m->params[i + 1]->type;
                if (pty->kind == TypeKind::Reference && pty->pointee) {
                    pty = pty->pointee;
                }
                if (pty->kind == TypeKind::Int || pty->kind == TypeKind::Float
                    || pty->kind == TypeKind::Bool
                    || pty->kind == TypeKind::Pointer
                    || pty->kind == TypeKind::Function) {
                    reject = true; break;
                }
            }
            const bool is_const_arg =
                arg_is_const && i < arg_is_const->size() && (*arg_is_const)[i];
            // #2631 — [over.ics.list]/7: `{x}` at an aggregate class
            // parameter is aggregate initialisation, a user-defined
            // conversion sequence. The slot carries the ELEMENT's type,
            // which against the class scores as "no conversion"; so
            // `S(const A&)` was not viable for `S s{{4}}` and the
            // whole ctor route fell to aggregate-initialising `S`
            // itself (or to a ctor TEMPLATE no deduction supports).
            // Ranked like the #544 UDC: below every direct accept, 0
            // in the UDC pass — and, at 1, never an exact match for a
            // template instance (CB-155). [over.ics.rank]/3.3 + 3.2.3:
            // two such sequences initialising the same aggregate are
            // ordered by their second standard conversion, so binding
            // the list's temporary to `P&&` beats `const P&`
            // (`optional(T&&)` over `optional(const T&)` for
            // `optional<A> o{{7}}`).
            const bool brace1_aggr =
                arg_brace_elems && i < arg_brace_elems->size()
                && (*arg_brace_elems)[i] == 1 && i + 1 < m->params.size()
                && m->params[i + 1]
                && brace1_aggregate_initialises_param(
                       ti, *m->params[i + 1], arg_types[i],
                       brace1_elems && i < brace1_elems->size()
                           ? (*brace1_elems)[i] : Brace1Elem::Unknown);
            const int il1 =
                arg_brace_elems && i < arg_brace_elems->size()
                        && ((*arg_brace_elems)[i] == 1
                            || ((*arg_brace_elems)[i] > 1 && brace1_elems
                                && i < brace1_elems->size()
                                && (*brace1_elems)[i] != Brace1Elem::Unknown))
                        && i + 1 < m->params.size()
                        && m->params[i + 1]
                    ? brace1_initializer_list_score(
                          ti, *m->params[i + 1], arg_types[i],
                          brace1_elems && i < brace1_elems->size()
                              ? (*brace1_elems)[i] : Brace1Elem::Unknown)
                    : -2;
            const int empty =
                !arg_types[i] && brace1_elems && i < brace1_elems->size()
                        && (*brace1_elems)[i] == Brace1Elem::NoElement
                        && i + 1 < m->params.size() && m->params[i + 1]
                    ? empty_list_score(cls, *m->params[i + 1],
                                       arg_types.size() == 1)
                    : -2;
            int s = il1 != -2 ? il1
                : empty != -2 ? empty
                : brace1_aggr
                ? (allow_udc ? 0 : 1)
                      + (param_is_rvalue_ref(*m->params[i + 1]) ? 1 : 0)
                : ctor_param_score(ti, *m, i, arg_types[i], allow_udc,
                                   is_null_arg, is_const_arg,
                                   allow_udc ? ctor_argument_category(arg_types[i]) : 0);
            if (allow_udc && veto && takes_class_from_non_class(*m, i, arg_types[i])) {
                const BindingAnswer made = veto->class_converts_from(*m, i);
                if (made == BindingAnswer::Refuses) s = -1;
                else if (made == BindingAnswer::Binds && s < 0) s = 0;
            }
            // Its constructor templates are deduced on the semantic side:
            // `template <class U> shared_ptr(const shared_ptr<U>&)`.
            if (allow_udc && veto && s <= 0 && takes_class_from_other_class(*m, i, arg_types[i])) {
                const BindingAnswer made = veto->class_converts_from(*m, i);
                if (made == BindingAnswer::Binds) s = 0;
                else if (made == BindingAnswer::Refuses && veto->class_without_conversions(i)) s = -1;
            }
            // `0` converts to `std::nullptr_t` as it does to a pointer ([conv.ptr]/1).
            if (s < 0 && veto && veto->zero_literal(i) && m->params[i + 1]
                && is_nullptr_t_type_ast(param_type_ast_peeled(*m->params[i + 1])))
                s = 30;
            // A class with a constructor template: `ctor_param_score` leaves the conversion of a pointer
            // to `bool` out for its sake, and here is asked whether the template is the better one.
            if (s < 0 && veto && pointer_to_bool(*m, i, arg_types[i]) && veto->selects(*m, allow_explicit)) s = 20;
            if (s < 0) { reject = true; break; }
            // Of two references to pointers the conversion decides first ([over.ics.rank]/3.2.1-2), in
            // the tie-break below, and only then `&&`.
            if (s == 61 && veto && pointer_like_pair(arg_types[i], m->params[i + 1]->type)) s = 60;
            // refbind S5 — a reference parameter [dcl.init.ref]/5
            // forbids from binding this argument is not viable.
            if (veto && veto->refuses(*m, i)) { reject = true; break; }
            // An rvalue of a const class type is told from an lvalue here alone: no `S&&`
            // binds it, but `const S&&` does, better than `const S&` ([over.ics.rank]/3.2.3).
            if ((s == 80 || s == 82) && veto && param_is_rvalue_ref(*m->params[i + 1])
                && veto->answer(*m, i, i + 1) == BindingAnswer::Binds) s = s == 80 ? 105 : 86;
            if (veto && m->params[i + 1]
                && integer_at_pointer(arg_types[i], m->params[i + 1]->type)
                && veto->never_null(i)) {
                reject = true; break;
            }
            // Nor is one of a pointer (array, function) type that this
            // argument does not convert to, nor `bool` from `nullptr`
            // ([conv.bool]: in direct-initialization alone).
            if (veto && m->params[i + 1]
                && (pointer_like_pair(arg_types[i], m->params[i + 1]->type)
                    || (is_null_arg && m->params[i + 1]->type
                        && (m->params[i + 1]->type->kind == TypeKind::Bool
                            || (m->params[i + 1]->type->kind == TypeKind::Reference && m->params[i + 1]->type->pointee
                                && m->params[i + 1]->type->pointee->kind == TypeKind::Bool))))
                && proven_unconvertible(*veto, *m, i, arg_types[i])) {
                reject = true; break;
            }
            // CB-155 — when the candidate is a previously-
            // materialised template-ctor instance, require an
            // exact-type match (score 0 with no conversion
            // penalty). Otherwise an `any::any<int>` instance
            // would silently accept a `double` arg via a numeric
            // user-defined conversion, baking the wrong
            // `sizeof(T)` into the constructed object. Caller
            // falls through to `try_instantiate_ctor_template`
            // which builds a fresh per-T instance.
            if (m->is_template_instance && s != 0) {
                reject = true; break;
            }
            per_arg[i] = s;
            sum += s;
        }
        // The scorer takes a scoped enumeration for a number and a number for an
        // enumeration ([conv.integral], [conv.prom] do not): the semantic side is asked.
        for (std::size_t i = 0; veto && !reject && i < arg_types.size() && i + 1 < m->params.size(); ++i) {
            const auto value = [](TypePtr t) { return t && t->kind == TypeKind::Reference ? t->pointee : t; };
            const TypePtr from = value(arg_types[i]);
            const TypePtr to = m->params[i + 1] ? value(m->params[i + 1]->type) : nullptr;
            reject = from && to && from->kind != TypeKind::Struct && to->kind != TypeKind::Struct
                && from->enum_of != to->enum_of
                && proven_unconvertible(*veto, *m, i, arg_types[i]);
        }
        if (reject) continue;
        // [over.ics.rank]/2: an ellipsis conversion sequence is worse
        // than every standard and user-defined one. An argument matched
        // by `...` scores nothing above, which is also the UDC rank (0),
        // so a candidate that matches EVERY argument by a parameter takes
        // one point over one that reaches the ellipsis.
        //
        // #2593 — this used to be an exact-arity bonus (`==`), which also
        // ranked a candidate whose trailing parameters are default-filled
        // below one that takes exactly the arguments. Arity is no
        // [over.match.best] criterion: only the parameters that HAVE
        // arguments take part in ranking ([over.match.viable]/2.3), so
        // `O(Str&&, int = 0)` vs `O(const Str&)` from a `const char*` is
        // decided by /3.3 in the tie-break below, and a true tie between
        // `X(T)` and `X(T, T = 0)` is ambiguous, never an arity pick.
        if (arg_types.size() <= user_params) sum += 1;
        viable.push_back({m, sum, std::move(per_arg)});
        if (sum > best_score) {
            best = m;
            best_score = sum;
            ambiguous = false;
        } else if (sum == best_score) {
            ambiguous = true;
        }
    }
    // #2941 — a candidate the missing implicit copy constructor beats
    // is never the pick: answer null, which every caller already reads
    // as "the copy route decides" (the trivial copy is the bitwise one).
    if (!viable.empty()) {
        const Class* arg_cls = nullptr;
        const int implicit_sum =
            missing_implicit_copy_sum(cls, arg_types, &arg_cls);
        if (implicit_sum >= 0) {
            bool beats_all = true;
            for (const Scored& c : viable) {
                if (!missing_implicit_copy_beats(cls, arg_cls, implicit_sum,
                                                 *c.fn, c.sum)) {
                    beats_all = false;
                    break;
                }
            }
            if (beats_all) return nullptr;
        }
    }
    if (ambiguous) {
        // #2532 — [over.ics.rank]/3.3: the tie may be two user-defined
        // conversion sequences through the SAME conversion, which their
        // second standard conversion orders (`O(Str&&)` over
        // `O(const Str&)` from a `const char*`). #2283 — or two standard
        // sequences that /3.2.6 (cv of the referent) or /4.4.4 (the
        // nearer base) orders, in either pass: `P(int&)` over
        // `P(const int&)` from an `int` lvalue, `T(P)` over `T(B)` from
        // a `D : P : B`. Only candidates whose
        // every argument scored identically are compared — a tie the
        // sum reached by compensation stays a tie — and the winner must
        // beat EVERY other tied candidate ([over.match.best]/2).
        std::vector<const Scored*> tied;
        for (const Scored& c : viable) {
            if (c.sum == best_score) tied.push_back(&c);
        }
        const bool standard_orderings =
            !special_ctor_may_be_missing(cls, arg_types);
        // #3223 r2 — [over.match.best.general]/2.7: otherwise equal, a
        // constructor of `cls` itself (a written or implicit one) beats a
        // constructor inherited from a base (`using B::B;`,
        // `Function::inherited_from`), and one inherited from a class beats
        // one of that class's own base, when, for every argument, the
        // corresponding parameters of the two have the same type. Once an
        // inherited constructor's default arguments count (#3223), `D(int)`
        // ties `B(int, int = 0)` for `D d(1)` and `E`'s implicit `E()`
        // ties `C(int = 4)` for `E e;` — both decided here, nothing else.
        auto better_binding = [&](const Scored& a, const Scored& b) {
            return a.per_arg == b.per_arg
                && udc_ref_binding_better(ti, *a.fn, *b.fn, arg_types,
                                          arg_is_const, veto,
                                          standard_orderings);
        };
        // [over.ics.rank]/3.2.3 for a braced argument: the object made of the list is an
        // rvalue, `X&&` takes it before `const X&`. (Where the one element is an `X` itself, the
        // reference binds that, an lvalue too: [dcl.init.list]/3.9.)
        auto list_binding_better = [&](const Scored& a, const Scored& b) {
            if (a.per_arg != b.per_arg || cls->is_aggregate()) return false;
            bool better = false;
            for (std::size_t i = 0; i < arg_types.size(); ++i) {
                const std::size_t p = i + 1;
                if (p >= a.fn->params.size() || p >= b.fn->params.size()
                    || !a.fn->params[p] || !b.fn->params[p])
                    return false;
                const TypePtr pa = a.fn->params[p]->type, pb = b.fn->params[p]->type;
                if (pa == pb && pa) continue;
                const bool list = (arg_brace_elems && i < arg_brace_elems->size()
                                   && (*arg_brace_elems)[i] > 1)
                    || (brace1_elems && i < brace1_elems->size()
                        && ((*brace1_elems)[i] == Brace1Elem::NoElement
                            || (*brace1_elems)[i] == Brace1Elem::BracedList));
                if (!list || !pa || !pb || pa->kind != TypeKind::Reference
                    || pb->kind != TypeKind::Reference || pa->pointee != pb->pointee
                    || !param_is_rvalue_ref(*a.fn->params[p])
                    || param_is_rvalue_ref(*b.fn->params[p]))
                    return false;
                better = true;
            }
            return better;
        };
        auto same_ir_params = [&](const Scored& a, const Scored& b) {
            if (a.per_arg != b.per_arg) return false;
            for (std::size_t i = 0; i < arg_types.size(); ++i) {
                const std::size_t p = i + 1;    // params[0] is `this`
                if (p >= a.fn->params.size() || p >= b.fn->params.size()
                    || !a.fn->params[p] || !b.fn->params[p]
                    || !a.fn->params[p]->type
                    || a.fn->params[p]->type != b.fn->params[p]->type)
                    return false;
            }
            return true;
        };
        auto own_beats_inherited = [&](const Scored& a, const Scored& b) {
            if (!b.fn->inherited_from) return false;
            return (!a.fn->inherited_from
                    || class_is_base_of(declared_constructor(*b.fn).owning_class,
                                        declared_constructor(*a.fn).owning_class))
                && same_ir_params(a, b) && !better_binding(b, a);
        };
        // #3331 — two inherited constructors whose parameters differ in what
        // the IR type leaves out (`A1(const int&)`, `A2(int&)`), and no
        // ordering found: the first one stands for both, as it did when the
        // class kept only one of them.
        auto stands_for = [&](const Scored& a, const Scored& b) {
            return a.fn->inherited_from && b.fn->inherited_from
                && a.fn->params.size() == b.fn->params.size()
                && same_ir_params(a, b) && !better_binding(b, a);
        };
        const Scored* winner = nullptr;
        for (const Scored* a : tied) {
            bool beats_all = true;
            for (const Scored* b : tied) {
                if (a == b) continue;
                if (own_beats_inherited(*a, *b) || better_binding(*a, *b)
                    || list_binding_better(*a, *b))
                    continue;
                if (!stands_for(*a, *b)) {
                    beats_all = false;
                    break;
                }
            }
            if (beats_all) { winner = a; break; }
        }
        if (winner) {
            // #3334 — `explicit A(int)` and `B(int)` are both kept, for a
            // copy-initialisation sees the second alone; with both in play
            // the marked one says that the call is ambiguous.
            for (const Scored* b : tied)
                if (b != winner && b->fn->ambiguous_with
                    && !winner->fn->ambiguous_with && stands_for(*winner, *b)
                    && !better_binding(*winner, *b)
                    && !own_beats_inherited(*winner, *b))
                    return b->fn;
            return winner->fn;
        }
        if (veto && standard_orderings) {
            std::vector<Function*> fns;
            for (const Scored* c : tied) fns.push_back(c->fn);
            if (Function* f = veto->best_of_tied(*cls, fns)) return f;
        }
    }
    // A sum is no order: a constructor that takes one argument better than another one and a second argument
    // worse is not the better one ([over.match.best.general]/2), and the types do not say what every
    // conversion does. So the declarations are asked. They know no implicit copy or move constructor, with
    // a `Function` or without one: beside such a one they are asked for two that cross alone.
    if (veto && best && viable.size() > 1) {
        const auto by_sum = std::find_if(viable.begin(), viable.end(), [&](const Scored& c) { return c.fn == best; });
        const bool crossed = by_sum != viable.end() && std::any_of(viable.begin(), viable.end(), [&](const Scored& c) {
            for (std::size_t i = 0; i < c.per_arg.size(); ++i)
                if (c.per_arg[i] > by_sum->per_arg[i]) return true;
            return false; });
        const bool all_declared = std::all_of(viable.begin(), viable.end(), [](const Scored& c) {
            const Node* const d = c.fn->ast_back;
            return d && (d->kind == NodeKind::CtorDecl || d->kind == NodeKind::CtorDef); });
        if (crossed || (all_declared && !special_ctor_may_be_missing(cls, arg_types)))
            for (const Scored& c : viable)
                if (veto->selects(*c.fn, allow_explicit)) return c.fn;
    }
    if (ambiguous) {
        // #2593 — a real ambiguity only when the candidate set is
        // complete: a tie the missing implicit copy / move constructor
        // would break (`T(B&)` vs `T(const B&)` from a `T`, #2283 r2) is
        // the caller's copy route, not an ambiguous call.
        if (ambiguous_out) {
            *ambiguous_out = !special_ctor_may_be_missing(cls, arg_types);
        }
        return nullptr;
    }
    return best;
}

// [P6] RequireRuntimeBody — "will be callable at runtime": a user
// CtorDef whose body gets lowered later this pipeline, or a ctor
// that already carries a body (synthesized / filled `= default`).
// Declared-only and deleted ctors stay uncallable.
bool ctor_has_runtime_body(const Function* f) {
    if (!f) return false;
    if (f->ast_back && f->ast_back->is_deleted) return false;
    // #1337 — a special member the synthesis DEFINED as deleted has no
    // body and never gets one. Ahead of the `f->body` test because an
    // explicitly `= default`ed one is a real `CtorDef`/`FuncDef` node,
    // which the shape test at the bottom would otherwise read as
    // "callable at runtime" with a null body.
    if (f->implicitly_deleted) return false;
    if (f->body) return true;
    // #928 — an OUT-OF-LINE definition leaves `ast_back` pointing at
    // the in-class `CtorDecl`, so the shape test alone reads it as
    // declared-only until the body queue catches up.
    if (f->has_pending_definition) return true;
    return f->ast_back && f->ast_back->kind == NodeKind::CtorDef;
}

// #1053 — see the header. The two spellings of `= default` live on two
// different nodes; this is the only place that knows both.
bool is_explicitly_defaulted(const Function* f) {
    if (!f) return false;
    if (f->defaulted_out_of_line) return true;
    return f->ast_back && f->ast_back->is_defaulted;
}

// #1095 / #1106 — see the header.
bool ctor_is_declared_only(const Function* f) {
    if (!f || !f->ast_back) return false;
    if (f->body || f->has_pending_definition) return false;
    const Node& cb = *f->ast_back;
    return cb.kind == NodeKind::CtorDecl && !cb.is_deleted
        && !is_explicitly_defaulted(f);
}

bool is_deleted_function(const Function* f) {
    if (!f) return false;
    if (f->implicitly_deleted) return true;
    return f->ast_back && f->ast_back->is_deleted;
}

bool ctor_is_deleted(const Function* f) {
    return is_deleted_function(f);
}

std::string deleted_ctor_reason(const Class* cls, const Function* ctor) {
    std::string why = "constructor of '";
    if (cls) why.append(cls->name.data(), cls->name.size());
    why += "' (";
    why += std::to_string(ctor && ctor->params.size() >= 1
                              ? ctor->params.size() - 1 : 0);
    why += " args) is deleted";
    return why;
}

std::string declared_only_ctor_reason(const Class* cls, const Function* ctor) {
    const std::size_t argc =
        ctor && ctor->params.size() >= 1 ? ctor->params.size() - 1 : 0;
    std::string why = "constructor of '";
    if (cls) why.append(cls->name.data(), cls->name.size());
    why += "' (";
    why += std::to_string(argc);
    why += " args) is declared but not defined in this translation unit";
    return why;
}

// #591 — a non-capturing closure converts to a function pointer via
// [conv.fctptr]'s synthesized conversion function, whose target type
// is EXACTLY the closure's `operator()` signature — not "any function
// pointer". Two same-arity overloads differing only in parameter
// reference-ness (`int(*)(int)` vs `int(*)(const int&)`) are therefore
// not actually ambiguous: only the exact-signature one is even a
// candidate. Without this, both scored the same generic
// Struct-arg/Pointer-param penalty and tied, surfacing as a bogus
// "non-virtual inheritance yields multiple subobjects" diagnostic.
bool closure_has_function_pointer_conversion(const Class* cls) {
    if (!cls || !cls->ast_back) return false;
    const auto state = cls->ast_back->lambda_pointer_conversion;
    return state == LambdaPointerConversion::Available
        || (state == LambdaPointerConversion::DependentCapturePack
            && cls->fields.empty());
}

Function* closure_call_operator_of_type(const Class* cls, const Type* fnt) {
    if (!cls || !fnt || fnt->kind != TypeKind::Function) return nullptr;
    // #2183 — the syntax, not the eventual capture-field count, decides
    // whether this conversion exists (including [=]/[&] with no captures).
    if (!closure_has_function_pointer_conversion(cls)) return nullptr;
    for (Function* m : cls->methods) {
        // (An instance of a generic one is `__lambda_0::operator()<int>`.)
        if (!m || (m->name != "operator()" && m->name.find("::operator()<") == std::string_view::npos)) continue;
        const std::size_t first = m->is_static ? 0 : 1;
        if (m->params.size() != fnt->param_types.size() + first) continue;
        if ((fnt->fn_quals & kFnQualNoexcept) && !m->is_noexcept) continue;
        // `m->return_type` may still be null here — the closure's
        // own body/return-type lowering can run after this call site
        // (the ambiguity recovery re-pick fires mid-`lower_call`).
        // Param types are always populated by this point and are
        // the actual source of the corpus ambiguity, so match on
        // those alone; only compare return type when both sides
        // have one.
        if (m->return_type && fnt->return_type
            && m->return_type != fnt->return_type) {
            continue;
        }
        bool ok = true;
        for (std::size_t i = 0; i < fnt->param_types.size(); ++i) {
            const Variable* pv = m->params[i + first].get();
            if (!pv || pv->type != fnt->param_types[i]) { ok = false; break; }
        }
        if (ok) return m;
    }
    return nullptr;
}

// `std::initializer_list<E>`, reference wrapper peeled. Recognised by
// canonical spelling, the same string-match the CB-111 arm has always
// used — the class is a std/ template instance, so there is no stable
// Class* to compare against from here.
bool is_initializer_list_type(const Type* t) {
    if (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
    if (!t || t->kind != TypeKind::Struct || !t->class_def) return false;
    const std::string_view name = t->class_def->name;
    return name.substr(0, 22) == "std::initializer_list<"
        || name.substr(0, 17) == "initializer_list<";
}

// #797 — the element type E of an `initializer_list<E>`, read off the
// IL class's `begin_` field (`const E*`). Mirrors the lowering-side
// owner of the same shape, `Lowerer::resolve_il_fields`; returns null
// when the field isn't there (a foreign class that merely starts with
// the name, or an IL whose fields didn't lower).
static const Type* il_element_type(const Type* t) {
    if (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
    if (!t || t->kind != TypeKind::Struct || !t->class_def) return nullptr;
    for (const Field& f : t->class_def->fields) {
        if (f.name != "begin_") continue;
        if (f.type && f.type->kind == TypeKind::Pointer) return f.type->pointee;
        return nullptr;
    }
    return nullptr;
}

// The one shape of an element type this file can reason about without
// a class: arithmetic (an unscoped enum lowers to Int), a pointer (an
// array or a function decays to one, [conv.array] / [conv.func]), or
// anything else — a class, whose conversion functions this file does
// not model, or an element that did not lower at all.
enum class ScalarShape { Arithmetic, Pointer, Unknown };

static ScalarShape scalar_shape_of(const Type* t) {
    if (t && t->kind == TypeKind::Reference && t->pointee) t = t->pointee;
    if (!t) return ScalarShape::Unknown;
    switch (t->kind) {
    case TypeKind::Int:
    case TypeKind::Float:
    case TypeKind::Bool:
        return ScalarShape::Arithmetic;
    case TypeKind::Pointer:
    case TypeKind::Array:
    case TypeKind::Function:
        return ScalarShape::Pointer;
    default:
        return ScalarShape::Unknown;
    }
}

// #2017 r2 — the member templates `cls` DECLARES, read from its class
// body: a member template (a constructor template above all) is not in
// `cls->methods` until something instantiates it, so every predicate
// here that answers "no constructor of `cls` takes …" from `methods`
// alone must look at these too. The ONE reader of that fact for both
// the [over.ics.list]/5 element check and the /7 arity check.
static std::vector<const Node*> class_member_templates(const Class* cls) {
    std::vector<const Node*> out;
    if (!cls || !cls->ast_back) return out;
    for (const auto& bc : cls->ast_back->children) {
        if (!bc || bc->kind != NodeKind::ClassBody) continue;
        for (const auto& mc : bc->children) {
            if (mc && mc->kind == NodeKind::TemplateDecl && !is_constructor_specialization(*mc)) {
                out.push_back(mc.get());
            }
        }
    }
    return out;
}

static bool class_declares_member_template(const Class* cls) {
    return !class_member_templates(cls).empty();
}

// Could the constructor TEMPLATE declared by `tmpl` (a TemplateDecl of
// `cls`'s body) be called with ONE argument of scalar shape `shape`?
// Read from the declared pattern, because the specialisation that
// would answer it may not exist yet ([temp.deduct.call]): the
// argument goes to the first parameter, every other one must be
// defaulted or a pack. Deliberately biased towards "yes" — the only
// "no" answers are a template that is not a constructor at all, one
// whose arity excludes a single argument, and a first parameter whose
// declared type a scalar can never reach: a CLASS template-id
// (`pair<U1, U2>`, `in_place_type_t<T>`, `initializer_list<U>` —
// deduction from a non-class argument fails against a class
// template-id, and a non-dependent one is a class that would need a
// second user-defined conversion, [over.best.ics]/4; an ALIAS
// template-id is read through to what it names, so `Id<T>` = `T` is
// "yes" and `Vec<T>` = `vector<T>` "no") or `T*` against an
// arithmetic argument. A bare template parameter (`template<class T> E(T)`,
// `T&&`, `const T&`, a pack) takes anything: "yes".
static bool ctor_template_may_take_single_scalar(const Node& tmpl,
                                                 ScalarShape shape) {
    const Node* inner = nullptr;
    for (const auto& c : tmpl.children) {
        if (c && c->kind != NodeKind::TemplateParamList) inner = c.get();
    }
    // `constexpr` / `explicit` / … wrap the declaration:
    // DeclModifierList [TokenKw…, CtorDef].
    if (inner && inner->kind == NodeKind::DeclModifierList
        && !inner->children.empty()) {
        inner = inner->children.back().get();
    }
    if (!inner) return true;
    if (inner->kind != NodeKind::CtorDef
        && inner->kind != NodeKind::CtorDecl) {
        // A member FUNCTION / class / variable / alias template is no
        // constructor; any other shape is unknown — "yes".
        return !(inner->kind == NodeKind::FuncDef
                 || inner->kind == NodeKind::FuncDecl
                 || inner->kind == NodeKind::ClassDecl
                 || inner->kind == NodeKind::VarDecl
                 || inner->kind == NodeKind::UsingAliasDecl);
    }
    if (inner->children.size() < 2 || !inner->children[1]
        || inner->children[1]->kind != NodeKind::ParamList) {
        return true;
    }
    const Node& pl = *inner->children[1];
    const Node* first = nullptr;
    std::size_t required_after_first = 0;
    std::size_t k = 0;
    for (const auto& pd : pl.children) {
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        if (k++ == 0) {
            first = pd.get();
            continue;
        }
        const bool has_default = pd->children.size() >= 3 && pd->children[2];
        if (!has_default && !pd->is_pack) ++required_after_first;
    }
    if (!first) return false;              // a default constructor
    if (required_after_first > 0) return false;
    const Node* t = first->children.empty() ? nullptr
                                            : first->children[0].get();
    // w84 r3 — an ALIAS template is transparent ([temp.alias]/2):
    // `Id<T>` with `using Id = T` IS `T` (takes an int), `Vec<T>` with
    // `using Vec = vector<T>` IS `vector<T>` (does not). So a
    // template-id answers "no" only when its head names a CLASS
    // template (`class_template_primary`, the resolver's own reader);
    // an alias-template head is peeled to its target
    // (`ast_helpers::alias_target_of`) and the target re-classified; a
    // head that is neither, or cannot be resolved, answers "maybe".
    for (int hop = 0; t && hop < 16; ++hop) {
        while (t && (t->kind == NodeKind::ReferenceType
                     || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) {
            t = t->children[0].get();
        }
        if (!t) return true;
        if (t->kind == NodeKind::PointerType) {
            return shape != ScalarShape::Arithmetic;
        }
        if (t->kind != NodeKind::TemplateId) return true;
        const Node* head = t->children.empty() ? nullptr
                                               : t->children[0].get();
        if (!head) return true;
        if (class_template_primary(*head)) return false;
        const Declaration* d = head->resolved_decl;
        if (!d && head->kind == NodeKind::QualifiedName
            && !head->children.empty() && head->children.back()) {
            d = head->children.back()->resolved_decl;
        }
        if (!d || !d->ast_node) return true;
        const Node* decl = d->ast_node;
        if (decl->kind == NodeKind::TemplateDecl) {
            decl = template_wrapped_decl(*decl);
            if (!decl) return true;
        }
        t = ast_helpers::alias_target_of(*decl);
    }
    return true;
}

// #797 / #2017 — could a single argument of scalar shape `shape` call
// any constructor of `cls`? That is the converting-constructor half of
// [over.best.ics] for a class target: a non-class source reaches a
// class only through a constructor callable with ONE argument
// ([class.conv.ctor]), and only when that constructor's parameter
// accepts the source by a standard conversion — an arithmetic source
// an arithmetic parameter ([conv.integral] / [conv.fpint] /
// [conv.bool]), a pointer source a pointer parameter or a `bool` one
// ([conv.ptr], [conv.bool]). A class-typed parameter would need a
// SECOND user-defined conversion, which [over.best.ics]/4 forbids.
// Deliberately biased towards "yes": a parameter whose type didn't
// lower counts as a match, so only a class whose whole ctor set
// provably takes something else answers false.
static bool class_takes_single_scalar_arg(Class* cls, ScalarShape shape) {
    if (!cls) return false;
    // #2017 r2: a constructor TEMPLATE is not in `methods` until
    // something instantiates it (`std::any`'s `template<class T>
    // any(T)`), so it is judged from its declared pattern first.
    for (const Node* tmpl : class_member_templates(cls)) {
        if (ctor_template_may_take_single_scalar(*tmpl, shape)) return true;
    }
    for (Function* m : cls->methods) {
        if (!m || !m->is_constructor) continue;
        if (m->owning_class != cls) continue;
        const std::size_t user_params =
            m->params.size() >= 1 ? m->params.size() - 1 : 0;
        if (!ctor_accepts_arity(*m, 1)) continue;
        if (user_params == 0) return true;
        const Variable* pv = m->params[1].get();
        if (!pv) continue;
        const Type* pt = pv->type;
        if (pt && pt->kind == TypeKind::Reference) pt = pt->pointee;
        // Unlowerable parameter — unknown shape, assume it matches.
        if (!pt) return true;
        if (pt->kind == TypeKind::Bool) return true;
        if (shape == ScalarShape::Arithmetic
            && (pt->kind == TypeKind::Int || pt->kind == TypeKind::Float)) {
            return true;
        }
        if (shape == ScalarShape::Pointer && pt->kind == TypeKind::Pointer) {
            return true;
        }
    }
    return false;
}

// #797 / #2017 — is an `initializer_list<E>` parameter PROVABLY not a
// candidate for this braced list? [over.ics.list]/5 admits the
// parameter only when EVERY element of the list has an implicit
// conversion sequence to E; one element without one makes the whole
// candidate non-viable — not worse, gone. The question is asked per
// element, of the element's own lowered type (`elem_types`, one per
// list child, pre-lowered by the caller the way the top-level argument
// types are); a numeric literal is Arithmetic even when no type was
// handed in.
// That is `set<pair<K,V>>::insert({1, 2})` (#797) AND
// `set<pair<const V*, size_t>>::insert({p, i})` (#2017, cpplet's own
// `Lowerer::mark_ctor_progress`): `initializer_list<pair<…>>` is not
// viable at all (pair's only one-argument ctors are its copy / move /
// converting-from-pair set), yet the CB-111 bias below crowned it and
// the IL builder then stored the raw elements into two `pair` slots.
// The #797 predicate asked it of LITERAL elements only, so the same
// list spelled with variables — `{p, i}` against `{&a, 0}` — was
// judged viable.
// One-sided by construction: an element E can reach is kept (a
// `const char*` element against `E = basic_string` — `{"a", "b"}` is a
// legitimate `initializer_list<string>`); so is every element whose
// type is unknown or a class (conversion functions are not modelled
// here), and a nested braced element (which list-initializes E
// directly). Only a SCALAR element against a CLASS E, or a pointer
// element against an arithmetic E, is ruled out.
static bool il_param_provably_unviable(
    const Variable* pv, const Node& list_ast,
    const std::vector<TypePtr>* elem_types) {
    if (!pv) return false;
    const Type* elem_t = il_element_type(pv->type);
    if (!elem_t) return false;
    for (std::size_t k = 0; k < list_ast.children.size(); ++k) {
        const Node* e = list_ast.children[k].get();
        if (!e || e->kind == NodeKind::InitList) continue;
        ScalarShape shape = ScalarShape::Unknown;
        if (elem_types && k < elem_types->size()) {
            shape = scalar_shape_of((*elem_types)[k]);
        }
        if (shape == ScalarShape::Unknown
            && (e->kind == NodeKind::IntegerLit
                || e->kind == NodeKind::FloatLit
                || e->kind == NodeKind::CharLit
                || e->kind == NodeKind::BoolLit)) {
            shape = ScalarShape::Arithmetic;
        }
        if (shape == ScalarShape::Unknown) continue;
        if (elem_t->kind == TypeKind::Struct && elem_t->class_def) {
            if (!class_takes_single_scalar_arg(elem_t->class_def, shape)) {
                return true;
            }
        } else if (shape == ScalarShape::Pointer
                   && (elem_t->kind == TypeKind::Int
                       || elem_t->kind == TypeKind::Float)) {
            // [conv.integral] / [conv.fpint] take no pointer source.
            return true;
        }
    }
    return false;
}

// #2017 — [over.ics.list]/7: a braced list of N elements reaches a
// non-aggregate CLASS parameter only through a constructor of that
// class callable with N arguments ([over.match.list] — an
// initializer-list constructor first, then any constructor whose
// arity admits N). Is that PROVABLY impossible for `cls`? One-sided:
// answers true only when the class was stamped a non-aggregate by the
// semantics predicate (#882), declares no member template at all (a
// constructor template could take anything — it is not in `methods`
// until something instantiates it), and every constructor it does
// declare is typed and has an arity window that excludes N. That is
// `map::node_type` against `{k, v}` — a default and a move
// constructor only — the node-handle candidate that tied the real
// `insert(value_type&&)` once the initializer_list candidate was gone.
static bool class_provably_takes_no_list_of(Class* cls, std::size_t n) {
    if (!cls || !cls->ast_back) return false;
    if (cls->aggregate_verdict == 0 || cls->is_aggregate()) return false;
    if (class_declares_member_template(cls)) return false;
    bool saw_ctor = false;
    for (Function* m : cls->methods) {
        if (!m || !m->is_constructor || m->owning_class != cls) continue;
        saw_ctor = true;
        for (std::size_t k = 1; k < m->params.size(); ++k) {
            const Variable* pv = m->params[k].get();
            if (!pv || !pv->type) return false;
            if (is_initializer_list_type(pv->type)) return false;
        }
        if (ctor_accepts_arity(*m, n)) return false;
    }
    return saw_ctor;
}

// Site 6's ambiguity-recovery re-pick, moved verbatim from
// lower_call.cpp's inline block (the arity gate now reads
// `arity_window`; behavior unchanged).
Function* repick_method_by_score(const ::target::TargetInfo& ti,
                                 const std::vector<Function*>& hits,
                                 const Node& args_ast,
                                 const std::vector<TypePtr>& arg_types,
                                 bool has_implicit_this,
                                 const std::vector<std::vector<TypePtr>>*
                                     list_elem_types,
                                 const BindingVeto* veto) {
    // #1420 — the implicit receiver occupies `params[0]` for a member
    // overload set and NOTHING for a free one; every param index below
    // is offset by it and nothing else changes.
    const std::size_t param_base = has_implicit_this ? 1u : 0u;
    auto types_structurally_match =
        [](const Type* a, const Type* b) -> bool {
        if (!a || !b) return false;
        if (a->kind != b->kind) return false;
        if (a->kind == TypeKind::Struct) {
            return a->class_def == b->class_def;
        }
        if (a->kind == TypeKind::Int) return same_int_kind_identity(a, b);
        if (a->kind == TypeKind::Pointer
            || a->kind == TypeKind::Reference) {
            return a->pointee == b->pointee;
        }
        return a == b;
    };
    // Accept candidates whose required-param count ≤ arg count ≤
    // total-param count — trailing default arguments fill the gap.
    // Without the LOWER bound, a 5-arg overload survives the 3-arg
    // call alongside its 3-arg sibling (both score the first 3
    // params identically) and the tiebreak ambig's. Surfaces in
    // CB-31's `<string_view>::compare` overload set (3-arg
    // `compare(p, n, sv)` ambig'd by 5-arg
    // `compare(p, n, sv, p2, n2)`).
    //
    // [P1] PARAM_COUNT_UPPER_BOUND: with no readable
    // FuncDef/FuncDecl ParamList (the kind guard keeps
    // `arity_window`'s ctor arm unreachable here), trust
    // `m->params` as an UPPER bound only — skip the lower bound.
    auto candidate_arity_ok = [&args_ast, param_base](Function* m) -> bool {
        const std::size_t argc = args_ast.children.size();
        std::optional<ArityWindow> w;
        if (m->ast_back
            && (m->ast_back->kind == NodeKind::FuncDef
                || m->ast_back->kind == NodeKind::FuncDecl)) {
            w = arity_window(m->ast_back);
        }
        if (!w) {
            const std::size_t user_pc = m->params.size() >= param_base
                ? m->params.size() - param_base : 0;
            return user_pc >= argc;
        }
        return argc >= w->required && argc <= w->total;
    };

    // #763 — `CPPLET_DBG_PICK=1` prints one block per re-pick: the
    // argument shapes (AST kind / value category / pre-lowered IR type
    // kind, -1 = "could not be lowered", the blind spot this whole
    // scoring family exists to work around) and every candidate's
    // per-slot verdict and total. Silent by default: the golden
    // protocol asserts on combined stdout+stderr.
    static const bool kDbgPick = std::getenv("CPPLET_DBG_PICK") != nullptr;
    if (kDbgPick) {
        std::fprintf(stderr, "[pick] hits=%zu argc=%zu\n", hits.size(),
                     args_ast.children.size());
        for (std::size_t i = 0; i < args_ast.children.size(); ++i) {
            const Node* a = args_ast.children[i].get();
            std::fprintf(stderr,
                         "[pick]   arg%zu nodekind=%d lvalue=%d irtype=%d\n",
                         i, a ? static_cast<int>(a->kind) : -1,
                         a ? static_cast<int>(
                                 value_category::is_lvalue_expr_shape(*a))
                           : -1,
                         (i < arg_types.size() && arg_types[i])
                             ? static_cast<int>(arg_types[i]->kind) : -1);
            if (list_elem_types && i < list_elem_types->size()) {
                for (TypePtr et : (*list_elem_types)[i]) {
                    std::fprintf(stderr, "[pick]     elem irtype=%d\n",
                                 et ? static_cast<int>(et->kind) : -1);
                }
            }
        }
    }
    Function* best = nullptr;
    // [P11] NO_ABSOLUTE_SCORE_FLOOR (#763) — `best_score` is a
    // RELATIVE ranking, never a threshold. The arms below hand out
    // real negative scores (-20 for "no conversion exists"), so
    // seeding `best_score` with a sentinel the first candidate has to
    // beat silently discards whole overload sets whose best member
    // still scores below the sentinel. That is how
    // `vector<unique_ptr<T>>::push_back(nullptr)` died: the rref band
    // ranked `push_back(T&&)` (-10) correctly above
    // `push_back(const T&)` (-15) — both carry the "pointer arg vs
    // non-pointer param" -20 — and the old `best_score = -1` seed
    // threw the winner away, so the caller stayed "ambiguous" and
    // emitted the bogus "non-virtual inheritance yields multiple
    // subobjects". Track "have we scored anyone yet" separately.
    int best_score = 0;
    bool have_best = false;
    bool best_ambig = false;
    // refbind S6 — candidates that survive, and whether one of them
    // binds an lvalue to `T&&` through a temporary (see (2) below).
    std::size_t survivors = 0;
    bool unrankable_temp = false;
    // Every scored candidate, with the two verdicts kept apart: the
    // predicate's (`pred_refused`) and the pre-S6 rule's
    // (`legacy_reject`), so an unrankable set can fall back to the pick
    // the re-pick made before S6.
    struct Scored {
        Function* m;
        int sum;
        bool pred_refused;
        bool legacy_reject;
        bool temp;
    };
    std::vector<Scored> scored;
    for (Function* m : hits) {
        if (!candidate_arity_ok(m)) {
            if (kDbgPick) {
                std::fprintf(stderr, "[pick]   cand#%p arity-rejected\n",
                             static_cast<const void*>(m));
            }
            continue;
        }
        const std::size_t user_param_count = m->params.size() >= param_base
            ? m->params.size() - param_base : 0;
        if (user_param_count < args_ast.children.size()) continue;
        int sum = 0;
        bool reject = false;
        bool cand_temp = false;
        bool pred_refused = false;
        bool legacy_reject = false;
        for (std::size_t i = 0; i < args_ast.children.size(); ++i) {
            const Node* a = args_ast.children[i].get();
            if (!a) { reject = true; break; }
            // #527/#541-review: delegate to the shared classifier.
            // The old syntactic list (NameRef/MemberAccess/Subscript/
            // This) called a ref-returning CallExpr an rvalue, so the
            // inherited-tier re-pick silently chose `T&&` over
            // `const T&` for `d.take(ref())`.
            const bool arg_is_lvalue =
                value_category::is_lvalue_expr_shape(*a);
            const Variable* pv = m->params[i + param_base].get();
            // Was [P10] "flag-blind rref peek": this site read ONLY
            // the ParamDecl AST, so a SYNTHESIZED copy/move assignment
            // pair — which has no ParamDecl AST — scored as non-rref
            // and the reject below never fired for it. That
            // divergence existed because the two spellings of the
            // question (a Variable flag and an AST peek) could not be
            // unified safely. With the form on the type there is one
            // spelling, and this site asks it like everyone else.
            const bool param_is_rref =
                pv && param_is_rvalue_ref(*pv);
            // refbind S6 — "can this reference parameter bind this
            // argument" is the ONE semantic predicate's question
            // (`veto`: `refbind::ref_binding` behind
            // `reference_param_binding`, with the argument's category
            // from the semantic classifier and the IR's #1506 proof). A
            // refusal takes the candidate out — that is what retired the
            // re-pick's blindness to a const lvalue / const xvalue
            // against `T&&` and to a temporary against a non-const `T&`
            // (`d.operator=(static_cast<const D&&>(cd))` over an
            // inherited synthesized pair ran the MOVE).
            const BindingAnswer bind = veto
                ? veto->answer(*m, i, i + param_base) : BindingAnswer::Unknown;
            // A refusal takes the candidate out of the pick; it is still
            // scored, for the pre-S6 fallback below.
            if (bind == BindingAnswer::Refuses) {
                pred_refused = true;
                if (param_is_rref && arg_is_lvalue) legacy_reject = true;
            }
            // KEPT: "`T&&` doesn't bind to lvalue arg", the re-pick's own
            // rule, only where the predicate cannot be asked
            // (`Unknown`): no `veto` (a caller without the argument
            // ASTs), an argument `argument_binding_type` cannot type —
            // `push_back(other[i])` in std/deque's copy constructor,
            // whose `const_reference` result the shape check does not
            // read, and `select(I::z)` on an alias-typed static member
            // (static_constexpr_member_template_identity) — or an
            // `Unknown` verdict. Census over the unit corpus and the
            // std suite: 3 unit sites, 60 std ones (58 of them that
            // deque call); wherever the predicate could answer and this
            // rule refused, the predicate refused too.
            if (bind == BindingAnswer::Unknown && param_is_rref
                && arg_is_lvalue) {
                reject = true; break;
            }
            // (2) A `Binds` for an lvalue against `T&&` is an UNRELATED
            // lvalue bound through a temporary ([dcl.init.ref]/5.4.1):
            // viable, which the old rule denied — but the scorer below
            // cannot rank a temporary binding (its category band reads
            // lvalue-against-`T&&` as the worse one). With a rival left
            // the scores are not trusted (`unrankable_temp`, resolved
            // after the loop by /3.2.3 or the pre-S6 pick): corpus
            // free3-00429, `f(const long)` / `f(long&&)` /
            // `f(long&, int = 0)` from a `const int`, is ambiguous in
            // g++ between the first two, and once the predicate refused
            // `f(long&)` the old rule left `f(const long)` alone and
            // the call was silently lowered to it.
            if (bind == BindingAnswer::Binds && param_is_rref
                && arg_is_lvalue) {
                cand_temp = true;
                legacy_reject = true;
            }
            // CB-111: InitList arg with an
            // `initializer_list<E>` param wins decisively
            // over generic `const T&` / `T&&` overloads.
            // The arg's type can't be pre-lowered (`{1,
            // 2, 3}` lower_expr returns the multi-element
            // placeholder), so the structural-match scoring
            // below is zero for ALL candidates on this
            // slot. Without an explicit bias the tiebreak
            // ambig'd `vector::insert(pos, {…})` between
            // `(pos, T&&)` and `(pos, il)`, the picker
            // returned the wrong overload, and
            // `lower_call_args`'s IL detection (which
            // requires the param to be initializer_list)
            // never fired.
            if (a->kind == NodeKind::InitList && pv
                && is_initializer_list_type(pv->type)) {
                // #797 — but only when the parameter is a candidate at
                // all. The bias is decisive by design, so an IL
                // parameter [over.ics.list] rules out has to be scored
                // DOWN rather than merely left un-boosted: dropping it
                // to the shared 0 would tie it against the `const E&`
                // overload and the tie re-surfaces as the bogus
                // "ambiguous member" verdict. Mirrors the -20 the #763
                // arm just below hands the reverse mismatch.
                if (il_param_provably_unviable(
                        pv, *a,
                        list_elem_types && i < list_elem_types->size()
                            ? &(*list_elem_types)[i] : nullptr)) {
                    sum -= 20;
                    continue;
                }
                sum += 100;
                continue;
            }
            // #763 — the MIRROR of CB-111 above, and the same blind
            // spot read from the other end. When the arg is NOT a
            // braced list, an `initializer_list<E>` param is barely a
            // candidate at all: [over.ics.list] ranks list-
            // initialisation sequences only, so the sole way a plain
            // expression reaches such a param is the IDENTITY
            // conversion — the arg must already BE an
            // `initializer_list<E>`, which the structural-match arm
            // below rewards with +40 on its own. Anything else (a
            // different type, or — the case that matters here — a type
            // that could not be pre-lowered at all) has no conversion
            // sequence to it.
            //
            // Without this arm `unordered_set<K>::insert(x)` with an
            // unlowerable `x` tied `insert(Key)` against
            // `insert(initializer_list<Key>)` at 5:5 — both params are
            // by-value Structs, so the value-category band gave both
            // the same score and the structural block below scored 0
            // on the null arg type — and the tie surfaced as the bogus
            // "ambiguous member … non-virtual inheritance yields
            // multiple subobjects". That is instantiate_requests.cpp's
            // `child_surrounding_storage.insert(kv.first)`, which used
            // to hand `insert` an untyped argument because cpplet's own
            // std/unordered_map iterator was the bare node (`kv.key` /
            // `kv.value`) — a std-departure since removed (#804) — but
            // the picker must not turn an untyped argument into a bogus
            // ambiguity either way.
            // One-sided like the rest of the family: only the param
            // kind a plain expression provably cannot initialise is
            // scored down.
            if (a->kind != NodeKind::InitList && pv
                && is_initializer_list_type(pv->type)
                && !is_initializer_list_type(
                        i < arg_types.size() ? arg_types[i] : nullptr)) {
                sum -= 20;
            }
            // The EMPTY list is the mirror image ([over.ics.list]/4
            // vs /6): `{}` against a scalar is value-initialization —
            // a standard conversion sequence — while `{}` against a
            // class goes through the default constructor, a USER-
            // DEFINED conversion, which ranks strictly worse. That is
            // how `pick_constructor(base, /*args=*/{})` in cpplet's
            // own lower_class_init.cpp must pick the (Class*, size_t)
            // overload over (Class*, const vector<TypePtr>&) — found
            // when #803's implicit this-capture correctly rewrote the
            // call into the member-call ladder and the tie surfaced
            // as the #530 misnomer (night regression, 2026-08-22).
            // One-sided: a class param stays at 0 — `{}` CAN
            // initialize it (default ctor), it just ranks below.
            if (a->kind == NodeKind::InitList && a->children.empty()
                && pv && pv->type) {
                const Type* pty = pv->type;
                if (pty->kind == TypeKind::Reference && pty->pointee) {
                    pty = pty->pointee;
                }
                if (pty && (pty->kind == TypeKind::Int
                            || pty->kind == TypeKind::Float
                            || pty->kind == TypeKind::Bool
                            || pty->kind == TypeKind::Pointer)) {
                    sum += 40;
                }
            }
            // #763 — same blind spot as CB-111 above, one step wider.
            // A brace-init arg with TWO OR MORE elements pre-lowers to
            // lower_expr's "multi-element brace-init" placeholder, so
            // `at` is null in the structural block below and EVERY arm
            // there scores 0 on this slot for EVERY candidate: the set
            // ties and the tie surfaces as the bogus "ambiguous member
            // … non-virtual inheritance yields multiple subobjects".
            // But [dcl.init.list] settles most of these from the PARAM
            // side alone, no arg type needed — a braced list of two or
            // more elements list-initializes a class or an array and
            // nothing else, so a pointer or scalar param is not a
            // candidate at all. That is exactly how
            // `set<pair<K,V>>::erase({k, v})` tied `erase(const Key&)`
            // against `erase(const_iterator)` — `const_iterator` is
            // `const Key*` — in cps_interp.cpp's ctor-progress set.
            // One-sided like the rest of the family: score up only the
            // params a list CAN initialize, down only the ones it
            // provably cannot, and leave every other kind at 0.
            if (a->kind == NodeKind::InitList && a->children.size() >= 2
                && pv && pv->type) {
                const Type* pty = pv->type;
                if (pty->kind == TypeKind::Reference && pty->pointee) {
                    pty = pty->pointee;
                }
                if (pty && pty->kind == TypeKind::Struct
                    && class_provably_takes_no_list_of(
                           pty->class_def, a->children.size())) {
                    sum -= 20;
                } else if (pty && (pty->kind == TypeKind::Struct
                                   || pty->kind == TypeKind::Array)) {
                    // #797, NOT taken: narrowing this +40 to classes
                    // that can actually receive N elements (a ctor whose
                    // arity window covers N, or >= N members) makes
                    // `map<K,V>::insert({k, v})` stop handing it to the
                    // `insert(node_type&&)` node-handle stub and pick
                    // the real `insert(const pair<K,V>&)`. It genuinely
                    // fixes `map<int,int>` — but for a class-typed key
                    // it then routes into an INDEPENDENT pre-existing
                    // bug (`std::pair<std::string,int> p{"kk", 3};`
                    // alone reads an indeterminate slot; no member call,
                    // no picker involved), and one combination of the
                    // two turns today's clean trap into a SIGSEGV. Left
                    // out deliberately: it belongs with a fix for that
                    // pair brace-init, not ahead of it.
                    sum += 40;
                } else if (pty && (pty->kind == TypeKind::Pointer
                                   || pty->kind == TypeKind::Int
                                   || pty->kind == TypeKind::Float
                                   || pty->kind == TypeKind::Bool)) {
                    sum -= 20;
                }
            }
            // Prefer matching value-category.
            if (!param_is_rref && arg_is_lvalue) sum += 10;
            else if (param_is_rref && !arg_is_lvalue) sum += 10;
            else sum += 5;
            // Type-shape compatibility. Exact struct or
            // int match scores big; class-or-scalar arg
            // against a pointer param scores a hard
            // penalty (overwhelmingly a different
            // overload's win condition). References to
            // the same pointee count as exact.
            const Type* at = arg_types[i];
            // #441 — peel a Reference off the ARG the same way we
            // peel it off the param below. An lvalue reached
            // through a reference (`int& r = …; c.insert(p, r)`,
            // or the `T&` an `operator[]` returns) lowers with
            // type `Reference(Int)`, and every scoring arm below
            // keys on `at->kind`: unpeeled it matches no arm at
            // all, so EVERY candidate scores 0 on that slot and
            // the set ties. That is how `vector::insert(pos,
            // v[2])` ambig'd between `(pos, const T&)` and
            // `(pos, initializer_list<T>)`.
            if (at && at->kind == TypeKind::Reference && at->pointee) {
                at = at->pointee;
            }
            const Type* pt = pv ? pv->type : nullptr;
            const Type* pt_peeled = pt;
            if (pt_peeled
                && pt_peeled->kind == TypeKind::Reference
                && pt_peeled->pointee) {
                pt_peeled = pt_peeled->pointee;
            }
            if (at && pt_peeled) {
                if (types_structurally_match(at, pt_peeled)) {
                    sum += 40;
                } else if (second_standard_conversion_rank(ti, at, pt_peeled)
                           == kScalarConvPromotion) {
                    // #2300 T3 review B2 — [over.ics.rank]/4: a
                    // promotion (the ONE [conv.prom] / [conv.fpprom]
                    // rule, `bool` / `short` / `wchar_t` / an unfixed
                    // enumeration to its promoted type, `float` to
                    // `double`) ranks between the exact match (40) and
                    // the same-kind conversion (15).
                    sum += 25;
                } else if (at->kind == TypeKind::Array) {
                    // #591 — [conv.array]: an array argument decays to
                    // a pointer to its element BEFORE ranking, so a
                    // `T[N]` arg against a `T*` param is an exact
                    // match, and against a struct/scalar param no
                    // conversion exists at all. Every arm below keys on
                    // a scalar/struct/pointer `at->kind`, so an Array
                    // arg used to match none of them and score 0 on
                    // that slot for EVERY candidate — the whole set
                    // tied and the tie surfaced as "ambiguous member
                    // … non-virtual inheritance yields multiple
                    // subobjects". `char buf[8]; is.get(buf, 4)` on
                    // `basic_istringstream` ambig'd
                    // `get(char_type*, streamsize)` against
                    // `get(basic_streambuf&, char_type)` that way.
                    if (pt_peeled->kind == TypeKind::Pointer) {
                        sum += pt_peeled->pointee == at->array.elem
                                   ? 40 : 20;
                    } else if (pt_peeled->kind == TypeKind::Array) {
                        // Reference-to-array param (`T (&)[N]`); the
                        // structural match above already took the
                        // identical case, so only the element type is
                        // left to reward.
                        sum += pt_peeled->array.elem == at->array.elem
                                   ? 40 : 0;
                    } else {
                        sum -= 20;
                    }
                } else if (second_standard_conversion_rank(ti, at, pt_peeled)
                               >= kScalarConvConversion   // promotion: above
                           && at->kind != TypeKind::Pointer
                           && pt_peeled->kind != TypeKind::Pointer) {
                    // An arithmetic conversion (e.g. `int`
                    // literal vs `char` / `unsigned long` /
                    // `double` / `bool` param). Implicit
                    // conversion exists; score positive but
                    // lower than exact match so an exact match
                    // still wins. Without this tier,
                    // `find('h')` (arg int) ties between
                    // `find(CharT)` (param Int char) and
                    // `find(basic_string_view)` (param
                    // Struct, no conversion path) since
                    // both scored 0 — and the call became
                    // an "ambiguous member" diagnostic.
                    // #2611 — [over.ics.scs]: EVERY integral,
                    // floating, floating-integral and boolean
                    // conversion has Conversion rank, so the tier
                    // is the ONE rule's `kScalarConvConversion`
                    // for any arithmetic pair, not "the same IR
                    // kind": `unsigned -> int` and `unsigned ->
                    // bool` (or `int -> long` and `int -> double`)
                    // tie, as g++ / clang say. The kind gate scored
                    // a cross-kind conversion 0, so `f(int)` /
                    // `f(bool)` silently took `f(int)`. The one
                    // boolean penalty, [over.ics.rank]/4.1, is a
                    // POINTER to `bool` — that arm stays below.
                    sum += 15;
                } else if (at->kind == TypeKind::Struct
                           && pt_peeled->kind == TypeKind::Pointer
                           && pt_peeled->pointee
                           && pt_peeled->pointee->kind
                                  == TypeKind::Function) {
                    // Closure-to-function-pointer: only the ONE
                    // overload whose signature matches
                    // `operator()` exactly is a real candidate.
                    sum += closure_call_operator_of_type(
                               at->class_def, pt_peeled->pointee)
                               ? 40 : -20;
                } else if ((at->kind == TypeKind::Struct
                             || at->kind == TypeKind::Int
                             || at->kind == TypeKind::Float
                             || at->kind == TypeKind::Bool)
                           && pt_peeled->kind
                                  == TypeKind::Pointer) {
                    sum -= 20;
                } else if (at->kind == TypeKind::Pointer
                           && pt_peeled->kind != TypeKind::Pointer) {
                    sum -= 20;
                } else if (at->kind == TypeKind::Struct
                           && pt_peeled->kind != TypeKind::Struct) {
                    // Struct arg against scalar / pointer
                    // param has no implicit conversion;
                    // penalise so a struct-typed sibling
                    // wins outright.
                    sum -= 20;
                } else if ((at->kind == TypeKind::Int
                             || at->kind == TypeKind::Float
                             || at->kind == TypeKind::Bool)
                           && pt_peeled->kind == TypeKind::Struct) {
                    // Scalar arg against Struct param —
                    // no conversion. Penalise so a
                    // matching-kind sibling wins.
                    sum -= 20;
                }
            }
        }
        if (kDbgPick) {
            std::fprintf(stderr, "[pick]   cand#%p params=%zu => %s sum=%d\n",
                         static_cast<const void*>(m), user_param_count,
                         reject ? "REJECT" : "score", sum);
        }
        if (reject) continue;
        scored.push_back({m, sum, pred_refused, legacy_reject, cand_temp});
        if (pred_refused) continue;
        ++survivors;
        if (cand_temp) unrankable_temp = true;
        if (!have_best || sum > best_score) {
            best = m; best_score = sum; have_best = true; best_ambig = false;
        } else if (sum == best_score) {
            best_ambig = true;
        }
    }
    if (unrankable_temp && survivors > 1) {
        // S6 review (a) — [over.ics.rank]/3.2.3, the rule `pick_best`
        // states for the same pair (d5573f8f): two survivors that differ
        // ONLY in binding the temporary to `T&&` versus `const T&` (same
        // referent, every other parameter identical) — the `T&&` one is
        // better. `vector<long>::insert(pos, i)` from an `int` lvalue
        // (corpus-free review probe q4): before this, the pick was
        // abandoned and the call became an "ambiguous member" error.
        const Scored* rr = nullptr;
        const Scored* lr = nullptr;
        std::size_t live = 0;
        for (const Scored& s : scored) {
            if (s.pred_refused) continue;
            ++live;
            if (s.temp) rr = &s;
            else lr = &s;
        }
        if (live == 2 && rr && lr
            && rr->m->params.size() == lr->m->params.size()) {
            bool only_ref_form = true;
            bool saw_form = false;
            for (std::size_t k = param_base; k < rr->m->params.size(); ++k) {
                const Variable* a = rr->m->params[k].get();
                const Variable* b = lr->m->params[k].get();
                const Type* ta = a ? a->type : nullptr;
                const Type* tb = b ? b->type : nullptr;
                if (!ta || !tb) { only_ref_form = false; break; }
                if (ta == tb) continue;
                if (ta->kind == TypeKind::Reference
                    && tb->kind == TypeKind::Reference
                    && ta->pointee == tb->pointee && ta->ref_is_rvalue
                    && !tb->ref_is_rvalue) {
                    saw_form = true;
                    continue;
                }
                only_ref_form = false;
                break;
            }
            if (only_ref_form && saw_form) {
                if (kDbgPick) {
                    std::fprintf(stderr, "[pick] temporary: T&& over const T&"
                                         " ([over.ics.rank]/3.2.3)\n");
                }
                return rr->m;
            }
        }
        // (b) — otherwise the scorer cannot rank the set, so the pick is
        // the one the re-pick made before S6 (the old `T&&` rule, no
        // predicate refusals), unless the predicate refuses that very
        // candidate: then nothing is picked, and the call stays
        // unresolved, as before S6 whenever the old pick tied
        // (free3-00429, ambiguous in g++).
        const Scored* lbest = nullptr;
        bool lambig = false;
        for (const Scored& s : scored) {
            if (s.legacy_reject) continue;
            if (!lbest || s.sum > lbest->sum) {
                lbest = &s;
                lambig = false;
            } else if (s.sum == lbest->sum) {
                lambig = true;
            }
        }
        if (kDbgPick) {
            std::fprintf(stderr, "[pick] unrankable temporary binding:"
                                 " pre-S6 pick %p%s\n",
                         lbest ? static_cast<const void*>(lbest->m) : nullptr,
                         lambig ? " (tie)" : "");
        }
        if (lbest && !lambig && !lbest->pred_refused) return lbest->m;
        return nullptr;
    }
    if (kDbgPick) {
        std::fprintf(stderr, "[pick] best=%p score=%d ambig=%d\n",
                     static_cast<const void*>(best), best_score,
                     static_cast<int>(best_ambig));
    }
    return (best && !best_ambig) ? best : nullptr;
}

namespace {

// ---- [P5b] subobject-lattice helpers (#492 filter, #515 refinement)
//
// `maybe_base` is a proper ancestor of `derived` in the class DAG.
bool owner_is_ancestor_of(const Class* maybe_base, const Class* derived) {
    if (!maybe_base || !derived || maybe_base == derived) return false;
    std::vector<const Class*> work{derived};
    std::vector<const Class*> seen{derived};
    for (std::size_t i = 0; i < work.size(); ++i) {
        for (const Class* b : work[i]->bases) {
            if (!b) continue;
            if (b == maybe_base) return true;
            if (std::find(seen.begin(), seen.end(), b) != seen.end()) {
                continue;
            }
            seen.push_back(b);
            work.push_back(b);
        }
    }
    return false;
}

// One route through the base DAG, receiver-first.
using BasePath = std::vector<const Class*>;

// State for `scan_subobjects`. A route from the receiver down to
// `target` denotes ONE subobject of `target`; two routes denote the
// SAME subobject exactly when they agree from their last virtual base
// edge onward (a virtual base subobject is unique within the most-
// derived object, so whatever a route traversed before reaching it is
// irrelevant). `subobjects` is keyed by that canonical suffix — a
// route with no virtual edge keeps its full spelling, because each
// distinct non-virtual route is a distinct physical copy.
//
// The bool paired with each key answers "does SOME route to this
// subobject pass through a hider?". `budget` bounds route enumeration
// (exponential in a pathological DAG); exhausting it sets `overflow`
// and the caller falls back to the lenient pre-#515 answer.
struct SubobjectScan {
    const Class* target = nullptr;
    const std::vector<const Class*>* hiders = nullptr;
    std::vector<std::pair<BasePath, bool>> subobjects;
    BasePath path;
    std::size_t budget = 4096;
    bool overflow = false;
};

// `virt_start` is the index into `s.path` of the class the route's
// last virtual edge landed on (0 = the receiver, i.e. no virtual edge
// yet). `through_hider` records whether any class already on the route
// declares the name and hides `target`'s declaration.
void scan_subobjects(SubobjectScan& s, const Class* cur,
                     std::size_t virt_start, bool through_hider) {
    if (s.overflow) return;
    if (s.budget == 0) { s.overflow = true; return; }
    --s.budget;
    if (cur == s.target) {
        BasePath key(s.path.begin() + static_cast<std::ptrdiff_t>(virt_start),
                     s.path.end());
        for (auto& entry : s.subobjects) {
            if (entry.first == key) {
                entry.second = entry.second || through_hider;
                return;
            }
        }
        s.subobjects.emplace_back(std::move(key), through_hider);
        return;
    }
    const bool hides =
        through_hider
        || std::find(s.hiders->begin(), s.hiders->end(), cur)
               != s.hiders->end();
    for (std::size_t i = 0; i < cur->bases.size(); ++i) {
        const Class* b = cur->bases[i];
        if (!b || b == cur) continue;
        const bool via_virtual =
            i < cur->base_is_virtual.size() && cur->base_is_virtual[i];
        s.path.push_back(b);
        scan_subobjects(s, b,
                        via_virtual ? s.path.size() - 1 : virt_start,
                        hides);
        s.path.pop_back();
    }
}

// How many DISTINCT subobjects of `target` inside `from` are reached
// by at least one route that passes through no hider — i.e. how many
// copies of `target`'s declarations survive into the merged lookup set
// ([class.member.lookup]/2). `nullopt` on route-budget overflow, so
// each caller picks its own lenient fallback.
std::optional<std::size_t> unhidden_subobject_count(
    const Class* from, const Class* target,
    const std::vector<const Class*>& hiders) {
    SubobjectScan s;
    s.target = target;
    s.hiders = &hiders;
    s.path.push_back(from);
    scan_subobjects(s, from, 0, false);
    if (s.overflow) return std::nullopt;
    std::size_t n = 0;
    for (const auto& entry : s.subobjects) {
        if (!entry.second) ++n;
    }
    return n;
}

}  // namespace

// How many member using-declarations in `cls`'s body name `name`
// (`using Base::f;`). Each such declaration merges one base's
// overload set into the derived class's ([namespace.udecl]/14), so
// the derived's own same-name member no longer hides the whole
// inherited set — only a derived declaration with the SAME signature
// hides its base counterpart. The IR `Class` records no
// using-declarations, so read them off the class body the way the
// inheriting-ctor synthesis in `lower_collect` does. The
// `qual == name` form is `using A::A;` (an inherited constructor),
// which that synthesis owns and this merge must not touch.
// The count itself is what lets `repick_candidates` tell a FULLY
// covered multi-owner set apart from a partially covered one, and a
// non-zero count is the "there is a member using-declaration for this
// name" view the [P5a] merge gates on. `out_quals`, when given,
// also collects each declaration's QUALIFIER spelling (`using X::f;`
// -> "X") — the base the declaration names, which is what keys the
// [P5a] merge (#560). An entry is the empty spelling when the
// qualifier is not a plain name (a template-id, a dependent or
// namespace-qualified nested-name-specifier); callers must treat an
// empty entry as "unknown base" and not narrow on it.
std::size_t count_member_using_decls(
    const Class* cls, std::string_view name,
    std::vector<std::string_view>* out_quals) {
    if (!cls || !cls->ast_back) return 0;
    const ::Node* body = nullptr;
    for (const auto& ch : cls->ast_back->children) {
        if (ch && ch->kind == NodeKind::ClassBody) { body = ch.get(); break; }
    }
    if (!body) return 0;
    std::size_t hits = 0;
    for (const auto& ch : body->children) {
        if (!ch || ch->kind != NodeKind::UsingDecl) continue;
        if (ch->keyword_id == KeywordId::Enum) continue;
        if (ch->children.empty() || !ch->children[0]) continue;
        const ::Node& tgt = *ch->children[0];
        if (tgt.kind != NodeKind::QualifiedName) continue;
        if (tgt.children.size() < 2) continue;
        const ::Node* qual = tgt.children[tgt.children.size() - 2].get();
        const ::Node* nm = tgt.children.back().get();
        if (!qual || !nm) continue;
        // `using A::operator();` — the leaf is an OperatorName, not a
        // NameRef, and carries its identity in `punct_id` (empty
        // `text`). Two operators are spelled here: the call operator,
        // for the callable-object dispatch this probe serves (#609),
        // and `operator=`, which a base reaches the derived class's
        // assignment lookup only through ([class.copy.assign]/8,
        // [namespace.udecl]/4).
        if (nm->kind == NodeKind::OperatorName) {
            const bool call_op = nm->punct_id == PunctuatorId::LeftParen
                && name == "operator()";
            const bool assign_op = nm->punct_id == PunctuatorId::Assign
                && name == "operator=";
            if (!call_op && !assign_op) continue;
            ++hits;
            if (out_quals) {
                out_quals->push_back(
                    qual->kind == NodeKind::NameRef ? qual->text
                                                    : std::string_view{});
            }
            continue;
        }
        if (nm->kind != NodeKind::NameRef) continue;
        if (nm->text != name) continue;
        if (qual->kind == NodeKind::NameRef && qual->text == nm->text) {
            continue;                       // `using A::A;`
        }
        ++hits;
        if (out_quals) {
            out_quals->push_back(qual->kind == NodeKind::NameRef
                                     ? qual->text
                                     : std::string_view{});
        }
    }
    return hits;
}

namespace {

// True when EVERY subobject of `target` inside `from` is a base
// subobject of some hider's subobject — i.e. `target`'s declarations
// are hidden along every path ([class.member.lookup]/2), so dropping
// the candidate is correct. False when at least one `target`
// subobject is reachable without passing through a hider: that
// declaration merges into the lookup set and the call is genuinely
// ambiguous (#515). Route-budget overflow answers true, keeping the
// pre-#515 dominance behaviour rather than inventing an ambiguity.
bool owner_hidden_on_all_paths(const Class* from, const Class* target,
                               const std::vector<const Class*>& hiders) {
    const std::optional<std::size_t> n =
        unhidden_subobject_count(from, target, hiders);
    return !n || *n == 0;
}

}  // namespace

// Site 6 helper — the candidate set the ambiguity-recovery re-pick is
// allowed to rank (#541). Site 6 used to gather `owning_class == cls`
// only, so an overload set declared in a BASE (`struct Menu :
// std::vector<int>` calling `m.push_back(4)`) produced an empty hit
// set: `find_method`'s [P3] tie stood and the call was reported as an
// "ambiguous member". Mirror [P5] OwnShadowsInherited so the inherited
// tier can be ranked too — but only when the tie is a plain overload
// set that scoring can actually break:
//   - >= 2 candidates: a SINGLE ambiguous candidate is the [P5c]
//     same-owner-two-subobjects verdict, which is about forming the
//     implicit object argument, not about ranking arguments;
//   - all candidates share ONE owner: two distinct owners neither of
//     which hides the other is the [P5b] merged-lookup-set ambiguity
//     (#515), genuinely ill-formed;
//   - that owner has exactly one unhidden subobject in `cls`: an
//     overload set inherited through two non-virtual routes is
//     [P5c]-ambiguous for the same reason. Budget overflow (nullopt)
//     declines to recover, leaving the pre-#541 diagnostic.
// The own tier is returned unchanged (empty when no own hit exists,
// which is what a shadowing declaration means).
std::vector<Function*> repick_candidates(Class* cls,
                                         std::string_view name) {
    std::vector<Function*> own;
    for (Function* m : cls->methods) {
        if (m->owning_class == cls && m->name == name) own.push_back(m);
    }
    if (!own.empty()) return own;

    std::vector<Function*> inherited;
    for (Function* m : cls->methods) {
        if (m->name == name) inherited.push_back(m);
    }
    if (inherited.size() < 2) return {};
    const Class* owner = inherited.front()->owning_class;
    if (!owner) return {};
    std::vector<const Class*> owners;
    for (Function* m : inherited) {
        if (!m->owning_class) return {};
        if (std::find(owners.begin(), owners.end(), m->owning_class)
            == owners.end()) {
            owners.push_back(m->owning_class);
        }
    }
    if (owners.size() > 1) {
        // [P5b] normally declines here: two owners, neither hiding the
        // other, is the merged-lookup-set ambiguity (#515). A member
        // using-declaration per owner changes the verdict —
        // [namespace.udecl]/14 makes each named base's overloads
        // members of THIS class, so the union is one rankable overload
        // set. `struct X : A, B { using A::f; using B::f; };` is the
        // hand-written shape; the `overloaded` idiom's expanded
        // `using Ts::operator()...;` is the same thing per pack
        // element (#609). Requiring one using-declaration per owner
        // keeps a PARTIALLY covered set (`using A::f;` only) reporting
        // the ambiguity it still has.
        if (count_member_using_decls(cls, name) < owners.size()) return {};
        return inherited;
    }
    const std::vector<const Class*> no_hiders;
    const std::optional<std::size_t> n =
        unhidden_subobject_count(cls, owner, no_hiders);
    if (!n || *n != 1) return {};
    return inherited;
}

// Site 1 — moved verbatim from Lowerer::find_method
// (lower_operators.cpp); only the arity_matches lambda changed, to
// read `arity_window` behind the same FuncDef/FuncDecl kind guard
// as sites 6/7 (keeps the engine's ctor arm unreachable = pre-#471
// behavior). Same shadowing / ambiguity rules as the field walk but
// for methods. Two flat method slots with the same name → ambiguous
// (covers both the distinct-definitions case and the diamond case
// where the SAME Function* appears twice via two inheritance
// paths). `receiver_is_const` lets us disambiguate the `T foo()` /
// `T foo() const` overload pair by the receiver's const-ness:
// a const receiver picks the const overload; a non-const
// receiver prefers the non-const overload but accepts a const
// fallback. Without this hook, std-container shapes that
// declare both overloads (`vector::begin`, `unordered_set::end`,
// …) trip the bare same-name ambiguity check.
Function* find_method(Class* cls, std::string_view name,
                      bool& out_ambiguous,
                      bool receiver_is_const,
                      int call_arg_count,
                      bool receiver_is_rvalue) {
    out_ambiguous = false;
    // [P3] ConstReceiverFallback — when several methods own this
    // class and share the name, prefer the one whose
    // const-qualifier matches the receiver. Treats it as ambiguous
    // only when there's no const-vs-non-const split to
    // disambiguate.
    auto pick_by_const = [&](const std::vector<Function*>& hits)
                              -> Function* {
        if (hits.size() == 1) return hits.front();
        Function* match = nullptr;
        Function* fallback = nullptr;
        bool match_ambig = false;
        bool fallback_ambig = false;
        for (Function* m : hits) {
            const bool m_const = m->is_const_method;
            if (m_const == receiver_is_const) {
                if (match) match_ambig = true;
                else match = m;
            } else if (m_const && !receiver_is_const) {
                // Non-const receiver may fall back to a const
                // overload. Multiple fallback candidates is
                // also a genuine ambiguity — without this the
                // picker returned whichever overload sorted
                // last in the class's method list, surfacing as
                // a wrong-overload dispatch for class-template
                // member sets where every overload is `const`
                // (`<string_view>`'s `compare` / `find` /
                // `starts_with`).
                if (fallback) fallback_ambig = true;
                else fallback = m;
            }
        }
        if (match) {
            if (match_ambig) { out_ambiguous = true; return nullptr; }
            return match;
        }
        if (fallback) {
            if (fallback_ambig) { out_ambiguous = true; return nullptr; }
            return fallback;
        }
        return nullptr;
    };

    // Match `call_arg_count` against the method's user-visible
    // param count. When the caller passes `-1` no arity
    // filtering happens — preserves the pre-arity-filter
    // behaviour for callers like operator[] dispatch.
    //
    // Arity comes from the method's source-AST ParamList
    // (`arity_window`) rather than `m->params.size()` because
    // unnamed parameters (`int (T) const`) are *skipped* during
    // IR param lowering — they don't end up in `m->params` and
    // would under-count the user-visible arity, filtering out
    // otherwise-valid candidates. The AST ParamList is the source
    // of truth. Trailing default args widen the window (accept
    // any count between `required` and `total`).
    //
    // [P1] KEEP: when the AST shape is unreadable (no ast_back,
    // not a FuncDef/FuncDecl, no ParamList at the expected
    // position) the candidate is kept — preferring a
    // possibly-wrong dispatch over a hard "method not found".
    auto arity_matches = [&](Function* m) -> bool {
        if (call_arg_count < 0) return true;
        if (!m->ast_back
            || (m->ast_back->kind != NodeKind::FuncDef
                && m->ast_back->kind != NodeKind::FuncDecl)) {
            return true;
        }
        const std::optional<ArityWindow> w = arity_window(m->ast_back);
        if (!w) return true;
        const std::size_t argc =
            static_cast<std::size_t>(call_arg_count);
        return argc >= w->required && argc <= w->total;
    };

    // [P2] SoftArityFilter — gather by name first, then filter by
    // arity ONLY when arity-filtering would leave at least one
    // candidate. This avoids regressing call sites where the
    // AST-shape heuristic can't read a ParamList off synthesised /
    // inherited methods (the candidate set then looks empty and
    // we'd hard-fail with "method not found", worse than the
    // pre-fix wrong-overload dispatch).
    auto filter_by_arity = [&](std::vector<Function*>& hits) {
        if (hits.size() <= 1) return;
        std::vector<Function*> kept;
        kept.reserve(hits.size());
        for (Function* m : hits) {
            if (arity_matches(m)) kept.push_back(m);
        }
        if (!kept.empty()) hits = std::move(kept);
    };

    // [P4] Ref-qualifier viability ([over.match.funcs]/5): an
    // `&`-qualified member (incl. `const&`) binds only an lvalue
    // receiver; an `&&`-qualified member binds only an rvalue
    // receiver; unqualified members bind either. When a class mixes
    // ref-qualified overloads (the `optional`/`expected` 4-way
    // `& / const& / && / const&&` monadic-op set), drop the
    // non-viable ones so `pick_by_const` chooses among the
    // value-category-appropriate candidates. Only applied when at
    // least one candidate is ref-qualified — a class with no
    // ref-qualifiers keeps the prior behaviour. CB-162.
    auto filter_by_ref_qualifier = [&](std::vector<Function*>& hits) {
        if (hits.size() <= 1) return;
        bool any_ref_qualified = false;
        for (Function* m : hits) {
            if (m->ref_qualifier != Function::RefQualifier::None) {
                any_ref_qualified = true;
                break;
            }
        }
        if (!any_ref_qualified) return;
        std::vector<Function*> kept;
        kept.reserve(hits.size());
        for (Function* m : hits) {
            switch (m->ref_qualifier) {
                case Function::RefQualifier::Lvalue:
                    if (!receiver_is_rvalue) kept.push_back(m);
                    break;
                case Function::RefQualifier::Rvalue:
                    if (receiver_is_rvalue) kept.push_back(m);
                    break;
                case Function::RefQualifier::None:
                    kept.push_back(m);
                    break;
            }
        }
        if (!kept.empty()) hits = std::move(kept);
    };

    // [P5b] DerivedMostOwnerShadows — the same hiding rule one level
    // up the chain ([class.member.lookup]: a declaration in a base
    // hides the same name in *its* bases). `cls->methods` is the
    // flattened list, so a name declared in both an intermediate base
    // and its own base arrives here twice with different
    // `owning_class`es; without this filter `pick_by_const` sees two
    // same-const candidates and reports a bogus "ambiguous member"
    // (#492 — `basic_istringstream::imbue`, declared on both
    // `basic_ios` and `ios_base`).
    //
    // Hiding is PATH-SENSITIVE (#515): a derived declaration hides
    // the base's only along the inheritance paths that run through
    // it. So a candidate is dropped only when every SUBOBJECT of its
    // owner inside `cls` sits under some hiding candidate's owner —
    // computed on the subobject lattice by `owner_hidden_on_all_paths`
    // so virtual bases (one shared subobject, reached through either
    // arm of the `basic_iostream` diamond) collapse while non-virtual
    // ones (one copy per route) stay distinct. An owner reachable
    // along a path that bypasses every hider keeps its declaration in
    // the merged lookup set, and the call reports ambiguous — the
    // `D : L, R` / `L, R : GB` case where only `L` redeclares.
    // Candidates sharing one owner (real overload sets) and true
    // diamond duplicates (same owner reached twice) are untouched.
    auto filter_by_derived_most_owner = [&](std::vector<Function*>& hits) {
        if (hits.size() <= 1) return;
        std::vector<Function*> kept;
        kept.reserve(hits.size());
        std::vector<const Class*> hiders;
        for (Function* m : hits) {
            // Candidates whose owner is a proper DESCENDANT of m's
            // owner are the only ones that can hide m.
            hiders.clear();
            for (Function* other : hits) {
                if (other == m) continue;
                if (!owner_is_ancestor_of(m->owning_class,
                                          other->owning_class)) {
                    continue;
                }
                if (std::find(hiders.begin(), hiders.end(),
                              other->owning_class) == hiders.end()) {
                    hiders.push_back(other->owning_class);
                }
            }
            const bool hidden =
                !hiders.empty()
                && owner_hidden_on_all_paths(cls, m->owning_class, hiders);
            if (!hidden) kept.push_back(m);
        }
        if (!kept.empty()) hits = std::move(kept);
    };

    // [P5c] SameOwnerMultipleSubobjects (#528) — [P5b] only ever
    // compares candidates with DIFFERENT owners, and the method
    // flattening in `collect_inherited_methods` dedups by `Function*`
    // identity, so ONE owner reached through two distinct non-virtual
    // routes arrives here as a SINGLE candidate and used to dispatch
    // silently. Name lookup is indeed unambiguous there (both
    // subobjects contribute the same declaration set), but calling a
    // non-static member needs an implicit object argument, and the
    // derived→base conversion that forms it is ambiguous when the
    // owner has two subobjects — g++ rejects `d.f()` for
    // `struct D : L, R` over `L, R : H` ("candidates are: int H::f(),
    // int H::f()"). Count the UNHIDDEN subobjects of the pick's owner
    // instead of the candidates: >1 means the call is ill-formed.
    //
    // Virtual bases collapse to one subobject (`scan_subobjects`
    // canonicalises a route by its suffix from the last virtual edge),
    // so the `basic_iostream` diamond is untouched; a static member
    // needs no object argument; and a subobject reached only through a
    // hider does not count — that copy of the declaration is hidden,
    // which is the [P5b] case and reports through the candidate set.
    // Budget overflow answers "one", inventing no ambiguity.
    auto owner_reached_by_multiple_subobjects =
        [&](Function* picked, const std::vector<Function*>& all) -> bool {
        if (!picked || !picked->owning_class) return false;
        if (picked->owning_class == cls) return false;
        if (picked->is_static) return false;
        std::vector<const Class*> hiders;
        for (Function* other : all) {
            if (other == picked) continue;
            if (!owner_is_ancestor_of(picked->owning_class,
                                      other->owning_class)) {
                continue;
            }
            if (std::find(hiders.begin(), hiders.end(),
                          other->owning_class) == hiders.end()) {
                hiders.push_back(other->owning_class);
            }
        }
        const std::optional<std::size_t> n =
            unhidden_subobject_count(cls, picked->owning_class, hiders);
        return n && *n > 1;
    };

    // #569 — constraint tier. Among same-name candidates: a member
    // whose non-dependent requires-clause evaluated TRUE
    // (`constraint_satisfied`, set at collection; FALSE ones were
    // never collected) is MORE constrained than an unconstrained
    // sibling and wins ([over.match.best] — repeat_view's
    // constrained/unconstrained `end` pair); one whose clause is
    // still DEPENDENT (the primary's speculative lowering) is
    // undecidable — prefer an unconstrained sibling over reporting
    // a bogus "ambiguous member". Soft: never empties the set.
    // #2976 — the tier breaks ties between members with the SAME object
    // parameter only: [over.match.best.general]/2.6 is reached after the
    // implicit object parameter's conversion is ranked
    // ([over.ics.rank]/3.2.6, `pick_by_const` below), so a satisfied
    // `begin() const requires C` never displaces `begin()` for a
    // non-const receiver. It runs per const-qualification group.
    auto filter_by_constraint = [](std::vector<Function*>& hits) {
        if (hits.size() <= 1) return;
        std::vector<Function*> dropped;
        for (const bool group_const : {false, true}) {
            std::vector<Function*> grp;
            for (Function* m : hits) {
                if (m->is_const_method == group_const) grp.push_back(m);
            }
            if (grp.size() <= 1) continue;
            bool any_sat = false;
            for (Function* m : grp) {
                if (m->constraint_satisfied) any_sat = true;
            }
            if (any_sat) {
                for (Function* m : grp) {
                    if (!m->constraint_satisfied) dropped.push_back(m);
                }
                continue;
            }
            bool any_dependent = false;
            bool any_plain = false;
            for (Function* m : grp) {
                if (m->constraint_dependent) any_dependent = true;
                else any_plain = true;
            }
            if (!any_dependent || !any_plain) continue;
            for (Function* m : grp) {
                if (m->constraint_dependent) dropped.push_back(m);
            }
        }
        if (dropped.empty()) return;
        std::vector<Function*> kept;
        for (Function* m : hits) {
            if (std::find(dropped.begin(), dropped.end(), m) == dropped.end()) {
                kept.push_back(m);
            }
        }
        hits = std::move(kept);
    };

    // [P5] OwnShadowsInherited — methods owned by `cls` shadow
    // inherited same-name methods entirely.
    std::vector<Function*> own_hits;
    for (Function* m : cls->methods) {
        if (m->owning_class == cls && m->name == name) {
            own_hits.push_back(m);
        }
    }
    if (!own_hits.empty()) {
        // [P5a] UsingDeclUnhidesBase — `using Base::f;` in the body
        // makes the base's `f` overloads members of THIS lookup set,
        // so shadowing is per-signature rather than wholesale. Merge
        // the inherited tier in and let the arity filter choose;
        // running it BEFORE the hiding filter is what keeps a
        // same-signature derived declaration winning (that one really
        // does hide its base counterpart) while a different-arity
        // base overload survives. Without this an inherited
        // `A::f(int)` stayed hidden behind a zero-parameter `B::f()`
        // and `b.f(5)` silently called the wrong body.
        std::vector<std::string_view> using_quals;
        if (count_member_using_decls(cls, name, &using_quals) > 0) {
            // #560 — the merge is keyed on the BASE the using-decl
            // names: `struct D : X, Y { using X::f; ... }` unhides
            // X::f only, and Y::f stays hidden behind D's own `f`
            // ([namespace.udecl]/14 + [class.member.lookup]). Keying
            // is only SAFE when every qualifier is spelled exactly
            // like one of the candidate owners: `using X::f;` where
            // X itself inherited `f` names an owner one level up, and
            // a template-id / dependent / aliased qualifier has no
            // plain spelling at all. Any qualifier that fails to
            // match keeps the old merge-everything behaviour rather
            // than dropping a legitimate overload on a guess.
            bool base_keyed = !using_quals.empty();
            for (std::string_view q : using_quals) {
                if (q.empty()) { base_keyed = false; break; }
                bool owned = false;
                for (Function* m : cls->methods) {
                    if (!m || m->owning_class == cls || m->name != name) {
                        continue;
                    }
                    // #1037 — `q` is the `using X::f;` qualifier as
                    // written (bare); the owner's name is qualified.
                    if (m->owning_class && m->owning_class->leaf == q) {
                        owned = true;
                        break;
                    }
                }
                if (!owned) { base_keyed = false; break; }
            }
            for (Function* m : cls->methods) {
                if (!m || m->owning_class == cls || m->name != name) continue;
                if (base_keyed) {
                    const bool named =
                        m->owning_class
                        && std::find(using_quals.begin(), using_quals.end(),
                                     m->owning_class->leaf)
                               != using_quals.end();
                    if (!named) continue;
                }
                if (std::find(own_hits.begin(), own_hits.end(), m)
                    == own_hits.end()) {
                    own_hits.push_back(m);
                }
            }
            filter_by_arity(own_hits);
            filter_by_derived_most_owner(own_hits);
            filter_by_ref_qualifier(own_hits);
            filter_by_constraint(own_hits);
            return pick_by_const(own_hits);
        }
        filter_by_arity(own_hits);
        filter_by_ref_qualifier(own_hits);
        filter_by_constraint(own_hits);
        return pick_by_const(own_hits);
    }

    std::vector<Function*> inherited_hits;
    for (Function* m : cls->methods) {
        if (m->name == name) inherited_hits.push_back(m);
    }
    if (inherited_hits.empty()) return nullptr;
    // Hiders for [P5c] come off the UNFILTERED set: the arity and
    // ref-qualifier filters can drop a hiding candidate, and an
    // under-counted hider list would turn a hidden subobject back into
    // a counted one and invent an ambiguity.
    const std::vector<Function*> all_inherited = inherited_hits;
    filter_by_derived_most_owner(inherited_hits);
    filter_by_arity(inherited_hits);
    filter_by_ref_qualifier(inherited_hits);
    filter_by_constraint(inherited_hits);
    Function* picked = pick_by_const(inherited_hits);
    if (picked && !out_ambiguous
        && owner_reached_by_multiple_subobjects(picked, all_inherited)) {
        out_ambiguous = true;
        return nullptr;
    }
    return picked;
}

static bool ctor_template_callable_without_args(const Class* c) {
    if (!c || !c->ast_back) return false;
    const Node* body = nullptr;
    for (const auto& ch : c->ast_back->children)
        if (ch && ch->kind == NodeKind::ClassBody) { body = ch.get(); break; }
    if (!body) return false;
    auto zero_callable = [](const Node& n) {
        if (n.kind != NodeKind::CtorDef && n.kind != NodeKind::CtorDecl) return false;
        const auto w = arity_window(&n);
        // A pack ParamDecl counts as required in the window; it binds
        // no argument at all here.
        return w && w->required <= (w->has_pack ? 1u : 0u);
    };
    for (const auto& member : body->children) {
        if (!member || member->kind != NodeKind::TemplateDecl || is_constructor_specialization(*member)) continue;
        for (const auto& tc : member->children) {
            if (!tc) continue;
            if (zero_callable(*tc)) return true;
            if (tc->kind != NodeKind::DeclModifierList) continue;
            for (const auto& mc : tc->children)
                if (mc && zero_callable(*mc)) return true;
        }
    }
    return false;
}
bool is_executor_served_allocation_fn(const Function& f) {
    return !f.body && !f.owning_class
        && (f.name == "operator new" || f.name == "operator new[]"
            || f.name == "operator delete" || f.name == "operator delete[]");
}

// #3199 — [dcl.init.general]/8: is `c` PROVABLY not const-default-
// constructible? A user-provided default constructor makes any class so (a
// constructor template or an arity-0 candidate counts); otherwise every
// base and every member without a default member initializer must be.
// Variant members have a rule of their own: silent.
bool class_not_const_default_constructible(const Class* c, int depth) {
    if (!c || depth > 32 || c->incomplete) return false;
    for (const Function* m : c->methods) {
        if (!m || !m->is_constructor || m->owning_class != c) continue;
        if (!ctor_accepts_arity(*m, 0)) continue;
        // `N<T>::N() = default;` outside the class is user-provided
        // ([dcl.fct.def.default]/5), and an instance's constructor does not
        // say where its `= default` was written: silent.
        if (m->defaulted_out_of_line
            || (!m->implicitly_declared && m->ast_back
                && (m->ast_back->kind == NodeKind::CtorDef
                    || m->ast_back->kind == NodeKind::CtorDecl)
                && (!m->ast_back->is_defaulted
                    || c->name.find('<') != std::string_view::npos))) {
            return false;
        }
    }
    if (ctor_template_callable_without_args(c)) return false;
    for (std::size_t i = 0; i < c->field_union_rep.size(); ++i) {
        if (c->field_union_rep[i] >= 0) return false;
    }
    for (const Class* b : c->bases) {
        if (b && class_not_const_default_constructible(b, depth + 1)) return true;
    }
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        if (i < c->field_origin.size() && c->field_origin[i] != c) continue;
        if (c->fields[i].bit_unnamed) continue;
        if ((i < c->field_init_ir.size() && c->field_init_ir[i])
            || (i < c->field_init_ast.size() && c->field_init_ast[i])) {
            continue;
        }
        TypePtr ft = c->fields[i].type;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (!ft) continue;
        if (ft->kind == TypeKind::Int || ft->kind == TypeKind::Bool
            || ft->kind == TypeKind::Float || ft->kind == TypeKind::Pointer) {
            return true;
        }
        if (ft->kind == TypeKind::Struct
            && class_not_const_default_constructible(ft->class_def, depth + 1)) {
            return true;
        }
    }
    return false;
}

bool class_lacks_default_ctor(const Class* c, int depth) {
    if (!c || depth > 32) return false;
    const Function* dflt = nullptr;
    bool user_declared = false;
    // [class.default.ctor]/1: a default constructor is one callable
    // with no argument — every parameter defaulted (`X(int = 1)`, the
    // defaults on whichever declaration spells them) or a C ellipsis
    // (#2300 T7c-2b/2c/2d review r4, S-1: `X(int = 1)` read as "none"
    // and its storage was zero-filled — a silent value where the base
    // trapped on an uninitialized read).
    for (const Function* m : c->methods) {
        if (!m || !m->is_constructor || m->owning_class != c) continue;
        if (ctor_accepts_arity(*m, 0)) {
            if (!dflt || m->params.size() == 1) dflt = m;
        } else if (m->ast_back && (m->ast_back->kind == NodeKind::CtorDef
                                   || m->ast_back->kind == NodeKind::CtorDecl))
            user_declared = true;
    }
    // A constructor TEMPLATE has no Function until something
    // instantiates it; one whose parameters are all defaulted or a
    // trailing pack is callable with no argument, so the class has a
    // default constructor ([class.default.ctor]/1) — no bridge (the
    // loud direction when in doubt: an uninitialized read traps).
    if (!dflt && ctor_template_callable_without_args(c)) return false;
    if (dflt && is_deleted_function(dflt)) return true;
    if (!dflt && user_declared) return true;
    // A USER-PROVIDED default constructor is usable as it is: one that
    // is user-declared and not defaulted on its FIRST declaration
    // ([dcl.fct.def.default]/5), wherever its definition lives — an
    // out-of-line definition (`X(); … X::X() : m(5) {}`) or an
    // out-of-line `= default` (`X::X() = default;`) included. Its
    // mem-initializers decide how the subobjects are built (#2300 T7d-2b
    // review r2 R2-B1: only an in-class `CtorDef` with a body counted, so
    // `struct Y { M m; Y(); }; Y::Y() : m(6) {}` read as lacking one and
    // `new Y[2]` was rejected). Only an implicit constructor or one
    // defaulted on its first declaration takes the subobject scan below.
    if (dflt && !dflt->implicitly_declared && dflt->ast_back
        && (dflt->ast_back->kind == NodeKind::CtorDef
            || dflt->ast_back->kind == NodeKind::CtorDecl)
        && !dflt->ast_back->is_defaulted)
        return false;
    // An implicit (possibly not even materialized: an aggregate's) or
    // defaulted one is deleted when a subobject has no usable default
    // constructor ([class.default.ctor]/2).
    for (const Class* b : c->bases)
        if (b && class_lacks_default_ctor(b, depth + 1)) return true;
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        if (i < c->field_origin.size() && c->field_origin[i] != c) continue;
        if (i < c->field_union_rep.size() && c->field_union_rep[i] >= 0) continue;
        const bool has_init = (i < c->field_init_ir.size() && c->field_init_ir[i])
                              || (i < c->field_init_ast.size() && c->field_init_ast[i]);
        if (has_init) continue;
        TypePtr ft = c->fields[i].type;
        if (!ft) continue;
        if (ft->kind == TypeKind::Reference) return true;
        while (ft && ft->kind == TypeKind::Array) ft = ft->array.elem;
        if (ft && ft->kind == TypeKind::Struct && ft->class_def
            && class_lacks_default_ctor(ft->class_def, depth + 1))
            return true;
    }
    return false;
}

// #2497 — see callable_select.h.
BindingAnswer ConstSourceVeto::answer(const Function& fn, std::size_t,
                                      std::size_t param_idx) const {
    if (param_idx == 0 || param_idx >= fn.params.size()
        || !fn.params[param_idx] || !fn.params[param_idx]->type
        || fn.params[param_idx]->type->kind != TypeKind::Reference) {
        return BindingAnswer::Unknown;
    }
    if (fn.implicitly_declared) {
        return fn.params[param_idx]->type->ref_is_rvalue
            ? BindingAnswer::Refuses : BindingAnswer::Binds;
    }
    const Node* t = declared_param_type(fn, param_idx - 1);
    if (!t || value_category::is_cv_qualified_type(t, KeywordId::Volatile, {})) {
        return BindingAnswer::Unknown;
    }
    return value_category::is_cv_qualified_type(t, KeywordId::Const, {})
        ? BindingAnswer::Binds : BindingAnswer::Refuses;
}

}  // namespace callable_select
}  // namespace detail
}  // namespace ir
