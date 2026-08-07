#include "ir/callable_select.h"

#include "semantics/declaration.h"

#include <string_view>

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
std::size_t ctor_trailing_defaults(const Function& ctor) {
    if (!ctor.ast_back) return 0;
    const Node& n = *ctor.ast_back;
    if (n.kind != NodeKind::CtorDef && n.kind != NodeKind::CtorDecl) {
        return 0;
    }
    if (n.children.size() < 2 || !n.children[1]) return 0;
    const Node& pl = *n.children[1];
    if (pl.kind != NodeKind::ParamList) return 0;
    // Walk forward; count the longest suffix of consecutive
    // ParamDecls whose children include a default-init child.
    std::size_t trailing = 0;
    for (std::size_t i = 0; i < pl.children.size(); ++i) {
        const Node* pd = pl.children[i].get();
        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
        const bool has_default = pd->children.size() >= 3
                                  && pd->children[2];
        if (has_default) {
            ++trailing;
        } else {
            trailing = 0;
        }
    }
    return trailing;
}

// The ParamDecl-AST peek `ctor_param_score` uses to tell `T&&`
// from `const T&`. Synthesized params (no ParamDecl AST) carry
// `is_rvalue_ref_param` instead (#466).
bool param_is_rvalue_ref(const Variable& pv) {
    if (pv.is_rvalue_ref_param) return true;
    return pv.ast_back && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]
        && pv.ast_back->children[0]->kind == NodeKind::ReferenceType
        && pv.ast_back->children[0]->punct_id == PunctuatorId::LogicalAnd;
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

// Per-arg compatibility score against a ctor's user param at
// index `param_idx` (skipping the synth `this`). Higher = better.
// Returns -1 to reject (param's type is known and incompatible).
// Scales documented at [P7].
int ctor_param_score(const Function& ctor,
                     std::size_t param_idx,
                     const TypePtr& arg_type) {
    if (param_idx + 1 >= ctor.params.size()) return -1;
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
    // The param type didn't lower (carries the class instance's
    // own self-reference, e.g. `const vector&` inside `vector`,
    // where lower_type returns `Reference(nullptr)`). Fall back
    // to AST inspection: read the param-decl's type AST and look
    // for a NameRef matching the arg's class / BuiltinType
    // matching the arg's builtin kind.
    if (!pt && pv.ast_back
        && !pv.ast_back->children.empty()
        && pv.ast_back->children[0]) {
        const Node* pty = pv.ast_back->children[0].get();
        // Peel QualifiedType (const / volatile) + ReferenceType.
        while (pty && (pty->kind == NodeKind::QualifiedType
                       || pty->kind == NodeKind::ReferenceType)) {
            if (pty->children.empty()) break;
            pty = pty->children[0].get();
        }
        if (!pty) return 1;
        // nullptr_t (the `using nullptr_t = decltype(nullptr);`
        // alias from <cstddef>) is structurally a NameRef whose
        // resolved decl is a UsingAliasDecl wrapping a DecltypeExpr
        // over a NullPtrLit. Without recognising this shape,
        // ctor_param_score's fallback would return its "conservative
        // accept" score 1 for any pointer/builtin arg — letting an
        // `unique_ptr(nullptr_t)` ctor falsely match `new int[3]`
        // (Pointer arg) and shadowing the template-ctor fallback that
        // would otherwise materialise `template<class U> unique_ptr(U
        // p)`. Detect the shape explicitly and only accept arg types
        // that nullptr can convert to: BuiltinType(Nullptr) (literal
        // nullptr), or — degenerately — a Pointer whose pointee is
        // void (matches the "compatible with nullptr literal" rule
        // without claiming arbitrary pointers as good matches).
        // CB-130 residual.
        auto is_nullptr_t_alias = [](const Node* nr) -> bool {
            if (!nr || nr->kind != NodeKind::NameRef) return false;
            const Declaration* d = nr->resolved_decl;
            if (!d || !d->ast_node) return false;
            if (d->ast_node->kind != NodeKind::UsingAliasDecl) return false;
            if (d->ast_node->children.size() < 2) return false;
            const Node* target = d->ast_node->children[1].get();
            if (!target) return false;
            // Strip aliases / qualifiers conservatively — at most one
            // level here. The pattern we care about is exactly
            // `decltype(nullptr)` as the alias target.
            if (target->kind != NodeKind::DecltypeExpr) return false;
            if (target->children.empty() || !target->children[0]) {
                return false;
            }
            return target->children[0]->kind == NodeKind::NullPtrLit;
        };
        if (is_nullptr_t_alias(pty)) {
            if (at && at->kind == TypeKind::Int && at->int_.bits == 0) {
                // BuiltinType(Nullptr) lowers to a zero-bit Int sentinel
                // in cpplet's IR. Exact-match for the nullptr literal.
                return 70;
            }
            // Any other arg type fails to bind to nullptr_t.
            return -1;
        }
        if (pty->kind == NodeKind::NameRef && at
            && at->kind == TypeKind::Struct
            && at->class_def) {
            std::string_view cn = at->class_def->name;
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
            std::string_view cn = ctor.owning_class->name;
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
        // Disambiguate copy vs move ctor: cpplet's IR collapses
        // both `T&` and `T&&` to `TypeKind::Reference`, so we
        // peek the param-decl AST's `ReferenceType.punct_id` to
        // tell lvalue-ref (`&` = `Amp`) from rvalue-ref (`&&` =
        // `LogicalAnd`). The arg's value category isn't tracked
        // by the IR either; preferring lvalue-ref param matches
        // the C++ rule for the common lvalue-arg case, and
        // rvalue-arg call sites can still be supported once
        // value-category tracking lands.
        const bool is_rvalue_ref = param_is_rvalue_ref(pv);
        // Detect xvalue / rref-producing arg: the un-peeled
        // arg type is `Reference(Struct)`, signalling a
        // `static_cast<T&&>(...)` or a ref-returning call's
        // result. In that case prefer the move ctor; otherwise
        // (plain Struct lvalue) prefer the copy ctor.
        const bool arg_is_rref = arg_type
            && arg_type->kind == TypeKind::Reference;
        if (is_rvalue_ref) {
            return arg_is_rref ? 110 : 80;
        }
        return arg_is_rref ? 90 : 100;
    }
    if (pt->kind == TypeKind::Struct
        && at->kind != TypeKind::Struct) {
        return -1;
    }
    if (at->kind == TypeKind::Struct
        && pt->kind != TypeKind::Struct) {
        return -1;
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
    if (pt->kind == at->kind) {
        // Tie-break by exact integer/float-width match — for a
        // partial-spec ctor pair `V(const T0&)` / `V(const T1&)`
        // with `T0=int, T1=long`, an `int` arg must prefer the T0
        // overload (exact width) over the T1 one (would require a
        // widening conversion). Without this both score 60 and
        // `pick_constructor_by_types` bails as ambiguous, leaving
        // the var-decl on the bare-init fallback. CB-115.
        const bool exact_width =
            (pt->kind == TypeKind::Int
             && pt->int_.bits == at->int_.bits
             && pt->int_.sgn == at->int_.sgn)
            || (pt->kind == TypeKind::Float
                && pt->float_.bits == at->float_.bits);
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
            || pt->kind == TypeKind::Float
            || pt->kind == TypeKind::Bool)) {
        return -1;
    }
    return 30;
}

// Type-aware ctor pick. Filters by arg count (with the
// `ctor_trailing_defaults` window) then scores each candidate
// against the supplied arg types; picks the strict best.
Function* pick_constructor_by_types(Class* cls,
                            const std::vector<TypePtr>& arg_types) {
    Function* best = nullptr;
    int best_score = -1;
    bool ambiguous = false;
    for (Function* m : cls->methods) {
        if (!m->is_constructor) continue;
        if (m->owning_class != cls) continue;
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
        if (arg_types.size() > user_params) continue;
        const std::size_t defaults = ctor_trailing_defaults(*m);
        if (user_params - arg_types.size() > defaults) continue;
        int sum = 0;
        bool reject = false;
        for (std::size_t i = 0; i < arg_types.size(); ++i) {
            int s = ctor_param_score(*m, i, arg_types[i]);
            if (s < 0) { reject = true; break; }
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
            sum += s;
        }
        if (reject) continue;
        // Prefer exact-arity matches over default-padded ones —
        // when both `X(T)` and `X(T, T=0)` exist for a 1-arg call,
        // [over.match] favours the more specialised concrete
        // signature. Cheap tiebreak: bonus for exact arity.
        if (arg_types.size() == user_params) sum += 1;
        if (sum > best_score) {
            best = m;
            best_score = sum;
            ambiguous = false;
        } else if (sum == best_score) {
            ambiguous = true;
        }
    }
    if (ambiguous) return nullptr;
    return best;
}

// [P6] RequireRuntimeBody — "will be callable at runtime": a user
// CtorDef whose body gets lowered later this pipeline, or a ctor
// that already carries a body (synthesized / filled `= default`).
// Declared-only and deleted ctors stay uncallable.
bool ctor_has_runtime_body(const Function* f) {
    if (!f) return false;
    if (f->ast_back && f->ast_back->is_deleted) return false;
    if (f->body) return true;
    return f->ast_back && f->ast_back->kind == NodeKind::CtorDef;
}

}  // namespace callable_select
}  // namespace detail
}  // namespace ir
