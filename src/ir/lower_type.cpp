#include "ir/lower_internal.h"

// Type lowering — converts AST type-spec nodes into ir::Type
// instances. The bulk is `Lowerer::lower_type`, a single recursive
// walk that handles all type shapes the compiler supports
// (BuiltinType, ReferenceType, PointerType, QualifiedType, ArrayType,
// FunctionType, NameRef / QualifiedName / TemplateId resolving to a
// class, and `decltype` chains).
//
// Companion helpers:
//   - `template_decl_of_head` / `canonicalize_template_id*` /
//     `spell_arg`: produce a stable canonical text spelling for a
//     TemplateId, used as the lookup key for class-instance lookups.
//   - `resolve_class_decl`: NameRef / QualifiedName → class
//     Declaration with the right preference rules (body-bearing
//     redecl over forward decl; class type wins over a same-name
//     ctor decl in class scope).
//   - `sizeof_of_type`: size in bytes of an IR Type — needed by
//     `sizeof(T)` constexpr folds.

namespace ir {
namespace detail {

// Compute the byte size of an IR type for `sizeof` / `alignof`
// folding. Returns -1 when the type's layout isn't computable
// (incomplete struct, function type, void). Sizes:
//   * Bool       — 1 byte.
//   * Int/Float  — `bits / 8` (rounded up).
//   * Pointer/   — cpplet's pointer width is 64-bit on every
//     Reference    target the tree-interp emulates.
//   * Array      — elem size × elem count.
//   * Struct     — sum of (best-effort layout-aware) field
//     sizes. cpplet's IR doesn't yet model padding; for
//     `sizeof(T) >= N` probes the underestimate is fine. A
//     true layout pass can refine this later.
std::int64_t Lowerer::sizeof_of_type(TypePtr t) const {
    if (!t) return -1;
    switch (t->kind) {
        case TypeKind::Void:      return -1;
        case TypeKind::Bool:      return 1;
        case TypeKind::Int:       return (t->int_.bits + 7) / 8;
        case TypeKind::Float:     return (t->float_.bits + 7) / 8;
        case TypeKind::Pointer:
        case TypeKind::Reference: return 8;
        case TypeKind::Array: {
            if (!t->array.elem) return -1;
            std::int64_t elem = sizeof_of_type(t->array.elem);
            if (elem < 0) return -1;
            return elem * static_cast<std::int64_t>(t->array.size);
        }
        case TypeKind::Struct: {
            if (!t->class_def) return -1;
            std::int64_t total = 0;
            for (const auto& f : t->class_def->fields) {
                std::int64_t fs = sizeof_of_type(f.type);
                if (fs < 0) return -1;
                total += fs;
            }
            return total > 0 ? total : 1;
        }
        case TypeKind::Function:  return 8;  // fn-ptr-sized
    }
    return -1;
}

TypePtr Lowerer::lower_type(const Node& t) {
    // Recursion-depth guard against cyclic / unbounded alias
    // chains. Forty levels is comfortably more than any real
    // type-alias depth (`vector<int>::iterator::value_type`
    // tops out at ~10) but well below the stack limit. The
    // counter is thread-local so it doesn't interfere with
    // concurrent compilations.
    static thread_local int depth = 0;
    if (depth > 40) return nullptr;
    ++depth;
    struct DepthGuard {
        int* p;
        ~DepthGuard() { --*p; }
    } guard{&depth};
    auto& a = module_->types;
    switch (t.kind) {
        case NodeKind::BuiltinType: {
            const bool is_unsigned =
                (t.type_modifiers & kTypeModUnsigned) != 0;
            const bool is_short =
                (t.type_modifiers & kTypeModShort) != 0;
            const bool is_long =
                (t.type_modifiers & kTypeModLong) != 0;
            const bool is_longlong =
                (t.type_modifiers & kTypeModLongLong) != 0;
            switch (t.keyword_id) {
                case KeywordId::Void:    return a.void_t();
                case KeywordId::Bool:    return a.bool_t();
                case KeywordId::Int: {
                    // C++ integer width hierarchy: `short int`/`short`
                    // is 16-bit, plain `int` is 32-bit, `long int`
                    // and `long long int` are 64-bit. Plain `signed`/
                    // `unsigned` defaults to 32-bit. Sign comes from
                    // the explicit modifier (signed default).
                    std::uint8_t bits = 32;
                    if (is_short) bits = 16;
                    else if (is_longlong || is_long) bits = 64;
                    return a.int_t(bits, !is_unsigned);
                }
                case KeywordId::Short:
                    return a.int_t(16, !is_unsigned);
                case KeywordId::Long:
                    return a.int_t(64, !is_unsigned);
                case KeywordId::Char: {
                    // `char` is implementation-defined signed/unsigned;
                    // cpplet treats plain `char` as signed (matches the
                    // common Linux/macOS x86_64 ABI). `unsigned char` /
                    // `signed char` honor the modifier explicitly.
                    const bool sgn =
                        !is_unsigned;
                    return a.int_t(8, sgn);
                }
                case KeywordId::Char8T:  return a.int_t(8, false);
                case KeywordId::Char16T: return a.int_t(16, false);
                case KeywordId::Char32T: return a.int_t(32, false);
                case KeywordId::WCharT:  return a.int_t(32, true);
                case KeywordId::Float: {
                    // `long double` carries `KeywordId::Float` plus
                    // kTypeModLong (cpplet's parser folds it that way),
                    // mapped to 80-bit (x86) but we use 128 for cpplet.
                    if (is_long) return a.float_t(128);
                    return a.float_t(32);
                }
                case KeywordId::Double: {
                    if (is_long) return a.float_t(128);
                    return a.float_t(64);
                }
                // C++23 extended FP types — map to the natural bit
                // width. `__bf16` is 16 bits like _Float16 (different
                // layout but same IR carrier here).
                case KeywordId::Float16:  return a.float_t(16);
                case KeywordId::Float32:  return a.float_t(32);
                case KeywordId::Float64:  return a.float_t(64);
                case KeywordId::Float128: return a.float_t(128);
                case KeywordId::BFloat16: return a.float_t(16);
                default:                 return nullptr;
            }
        }
        case NodeKind::PointerType:
            return t.children.empty()
                ? nullptr
                : a.pointer_to(lower_type(*t.children[0]));
        case NodeKind::FunctionType: {
            // `R(Args...)` — mapped to a Function-kind type. The
            // typical containing shape is `Pointer(Function(...))`
            // for a function pointer (`int(*)(int)`) or
            // `Reference(Function(...))` for a function reference.
            if (t.children.size() < 2) return nullptr;
            TypePtr ret = lower_type(*t.children[0]);
            if (!ret) return nullptr;
            std::vector<TypePtr> params;
            const Node& pl = *t.children[1];
            if (pl.kind == NodeKind::ParamList) {
                for (const auto& pd : pl.children) {
                    if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                    if (pd->children.empty()) continue;
                    TypePtr pt = lower_type(*pd->children[0]);
                    if (!pt) return nullptr;
                    params.push_back(pt);
                }
            }
            return a.function_of(ret, std::move(params));
        }
        case NodeKind::ReferenceType:
            return t.children.empty()
                ? nullptr
                : a.reference_to(lower_type(*t.children[0]));
        case NodeKind::ArrayType: {
            if (t.children.size() < 2) return nullptr;
            TypePtr elem = lower_type(*t.children[0]);
            if (!elem) return nullptr;
            // Size must be an integer literal for V1 — VLA-style
            // dynamic sizes are not modelled (constexpr-folded
            // sizes could be lifted to literals upstream).
            std::uint32_t size = 0;
            if (t.children[1]->kind == NodeKind::IntegerLit) {
                size = static_cast<std::uint32_t>(t.children[1]->int_value);
            }
            return a.array_of(elem, size);
        }
        case NodeKind::QualifiedType:
            // Phase 5: peel qualifiers — we don't model cv on
            // types at the IR level yet.
            return t.children.empty()
                ? nullptr
                : lower_type(*t.children[0]);
        case NodeKind::DecltypeExpr:
            // `decltype(sizeof(X))` / `decltype(sizeof X)` lowers
            // to `unsigned long` (cpplet's `size_t`). The
            // canonical `using size_t = decltype(sizeof(0));` in
            // <cstddef> reaches here when the alias-chase steps
            // into the decltype body. Without this, `size_t`'s
            // ultimate type stays unknown and downstream casts
            // (`static_cast<size_t>(-1)`) can't emit a Convert.
            // CB-93.
            if (!t.children.empty()
                && t.children[0]
                && (t.children[0]->kind == NodeKind::SizeofExpr
                     || t.children[0]->kind == NodeKind::SizeofType)) {
                return a.int_t(64, /*is_signed=*/false);
            }
            return nullptr;
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // `Cls<args>::member` — QualifiedName whose first
            // component is a TemplateId. Resolve the head via
            // canonical-name lookup against the instance
            // registry, then look up `member` in the instance's
            // class scope. Member is typically a using-alias
            // whose target lower_type recursively resolves.
            if (t.kind == NodeKind::QualifiedName
                && t.children.size() >= 2
                && t.children[0]
                && t.children[0]->kind == NodeKind::TemplateId
                && t.children.back()
                && t.children.back()->kind == NodeKind::NameRef) {
                TypePtr inner_t = lower_type(*t.children[0]);
                if (inner_t
                    && inner_t->kind == TypeKind::Struct
                    && inner_t->class_def
                    && inner_t->class_def->ast_back) {
                    Scope* inst_scope =
                        st_.scope_for(inner_t->class_def->ast_back);
                    if (inst_scope) {
                        const std::string_view leaf =
                            t.children.back()->text;
                        const auto* hit =
                            inst_scope->find_direct(leaf);
                        if (hit && !hit->empty()) {
                            for (Declaration* dd : *hit) {
                                if (!dd || !dd->ast_node) continue;
                                if (dd->kind != DeclKind::Type
                                    && dd->kind != DeclKind::TypeAlias) {
                                    continue;
                                }
                                const Node& ad = *dd->ast_node;
                                if (ad.kind == NodeKind::UsingAliasDecl
                                    && ad.children.size() >= 2) {
                                    return lower_type(*ad.children[1]);
                                }
                                if (ad.kind == NodeKind::TypedefDecl
                                    && ad.children.size() >= 2) {
                                    return lower_type(*ad.children[0]);
                                }
                            }
                        }
                    }
                }
                // Primary-template fallback: the class instance
                // wasn't materialised in `module_->classes`, so
                // there's no inst_scope to look the member up in.
                // Reach into the primary class template, find the
                // member-alias by leaf name, and substitute its
                // target with the TemplateId's args bound to the
                // primary's params. Required when the member-alias
                // is consumed only as a "trait" through a nested
                // `using` chain (`using R = typename
                // CTBase<M, N>::type;`) — nothing else asks for
                // CTBase<int, int> directly, so it never enters the
                // class registry. CB-29.
                if (!inner_t) {
                    const Node& tid = *t.children[0];
                    if (tid.children.size() >= 2
                        && tid.children[0]
                        && tid.children[0]->kind == NodeKind::NameRef) {
                        const Declaration* primary =
                            tid.children[0]->resolved_decl;
                        // Skip when the primary has partial
                        // specialisations: matching the right
                        // partial spec for the given TemplateId
                        // args is the picker's job, and walking
                        // only the primary body would yield the
                        // wrong member-alias target (e.g.
                        // `remove_reference<int&>` would chase
                        // through the primary's `using type = T;`
                        // and return `int&` instead of letting
                        // the `<T&>` partial spec strip the ref).
                        bool primary_has_partial_specs = false;
                        if (primary) {
                            LookupRequest psreq;
                            psreq.path = {tid.children[0]->text};
                            psreq.from_scope = current_scope_
                                ? current_scope_ : &st_.root();
                            psreq.kind = LookupKind::Ordinary;
                            LookupResult psres = lookup(st_, psreq);
                            for (const Declaration* dd : psres.candidates) {
                                if (!dd) continue;
                                if (dd->is_specialization
                                    || dd->specialization_of) {
                                    primary_has_partial_specs = true;
                                    break;
                                }
                            }
                        }
                        if (primary && primary->ast_node
                            && primary->ast_node->kind
                                    == NodeKind::ClassDecl
                            && primary->template_decl_node
                            && !primary_has_partial_specs) {
                            const Node& tdecl =
                                *primary->template_decl_node;
                            if (tdecl.kind == NodeKind::TemplateDecl
                                && tdecl.children.size() >= 2) {
                                SubstitutionMap mapping;
                                const Node& cparams =
                                    *tdecl.children[0];
                                const Node& cargs =
                                    *tid.children[1];
                                if (cparams.kind == NodeKind::TemplateParamList
                                    && cargs.kind == NodeKind::TemplateArgList) {
                                    for (std::size_t k = 0;
                                         k < cparams.children.size()
                                            && k < cargs.children.size();
                                         ++k) {
                                        const Node& pn =
                                            *cparams.children[k];
                                        const Node* nm = nullptr;
                                        if (pn.kind == NodeKind::TemplateTypeParam
                                            && !pn.children.empty()
                                            && pn.children[0]
                                            && pn.children[0]->kind
                                                    == NodeKind::NameRef) {
                                            nm = pn.children[0].get();
                                        } else if (pn.kind == NodeKind::TemplateNonTypeParam
                                                   && pn.children.size() >= 2
                                                   && pn.children[1]
                                                   && pn.children[1]->kind
                                                            == NodeKind::NameRef) {
                                            nm = pn.children[1].get();
                                        }
                                        if (!nm) continue;
                                        mapping[nm->text] =
                                            cargs.children[k].get();
                                    }
                                }
                                // Walk the primary's ClassBody for
                                // a UsingAliasDecl / TypedefDecl
                                // whose leaf name matches.
                                const std::string_view leaf =
                                    t.children.back()->text;
                                const Node& cdecl =
                                    *primary->ast_node;
                                const Node* body = nullptr;
                                for (const auto& c : cdecl.children) {
                                    if (c && c->kind == NodeKind::ClassBody) {
                                        body = c.get();
                                        break;
                                    }
                                }
                                // Identity-stub gate: `using type = T;`
                                // where T is one of the primary's
                                // template params. The fallback can
                                // safely substitute and return for
                                // BuiltinType / class args (CB-29's
                                // CTBase usage), but reference- /
                                // cv-qualified args land on the
                                // semantically wrong answer (stub
                                // doesn't actually decay). In those
                                // cases bail and let the caller see
                                // null — matches the pre-fix
                                // behaviour that the make_pair_basic
                                // test relied on.
                                auto is_identity_stub =
                                    [&](const Node& target_body) -> bool {
                                    if (target_body.kind != NodeKind::NameRef) {
                                        return false;
                                    }
                                    return mapping.count(target_body.text) != 0;
                                };
                                auto arg_has_ref_or_cv =
                                    [](const Node& arg) -> bool {
                                    return arg.kind == NodeKind::ReferenceType
                                        || arg.kind == NodeKind::QualifiedType;
                                };
                                if (body) {
                                    for (const auto& m : body->children) {
                                        if (!m) continue;
                                        if (m->kind == NodeKind::UsingAliasDecl
                                            && m->children.size() >= 2
                                            && m->children[0]
                                            && m->children[0]->kind
                                                    == NodeKind::NameRef
                                            && m->children[0]->text == leaf) {
                                            if (is_identity_stub(*m->children[1])) {
                                                auto it = mapping.find(
                                                    m->children[1]->text);
                                                if (it != mapping.end()
                                                    && it->second
                                                    && arg_has_ref_or_cv(*it->second)) {
                                                    break;
                                                }
                                            }
                                            SubstitutionResult sr =
                                                substitute(*m->children[1], mapping);
                                            if (sr.ok && sr.tree) {
                                                if (TypePtr peeled = lower_type(*sr.tree)) {
                                                    return peeled;
                                                }
                                            }
                                            break;
                                        }
                                        if (m->kind == NodeKind::TypedefDecl
                                            && m->children.size() >= 2
                                            && m->children[1]
                                            && m->children[1]->kind
                                                    == NodeKind::NameRef
                                            && m->children[1]->text == leaf) {
                                            if (is_identity_stub(*m->children[0])) {
                                                auto it = mapping.find(
                                                    m->children[0]->text);
                                                if (it != mapping.end()
                                                    && it->second
                                                    && arg_has_ref_or_cv(*it->second)) {
                                                    break;
                                                }
                                            }
                                            SubstitutionResult sr =
                                                substitute(*m->children[0], mapping);
                                            if (sr.ok && sr.tree) {
                                                if (TypePtr peeled = lower_type(*sr.tree)) {
                                                    return peeled;
                                                }
                                            }
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
            // Alias chase: `using B = …;` or `typedef … B;`. The
            // lookup here does a direct lookup (not
            // resolve_class_decl, which only returns ClassDecl-
            // ast Declarations); aliases land on UsingAliasDecl /
            // TypedefDecl, then we re-enter `lower_type` on the
            // target type expression. Bounded depth-4 loop with
            // ast_node-identity cycle break.
            {
                // Follow `using` / `typedef` aliases at namespace
                // / function / block scope unconditionally. For
                // class-scope aliases (`using reference = T&;`
                // inside a primary template body) the chase is
                // gated on the target being non-dependent: in the
                // primary template body `T&` carries a dependent
                // NameRef and peeling would substitute the
                // alias's body before instantiation; in the
                // SUBSTITUTED instance the target is concrete
                // (`int&` after `T=int`) and the chase is safe.
                auto alias_scope_eligible =
                    [](const Declaration* dd) {
                    if (!dd || !dd->owning_scope) return false;
                    switch (dd->owning_scope->kind) {
                        case ScopeKind::Namespace:
                        case ScopeKind::Global:
                        case ScopeKind::Function:
                        case ScopeKind::Block:
                            return true;
                        case ScopeKind::Class: {
                            if (!dd->ast_node) return false;
                            const Node& ad = *dd->ast_node;
                            const Node* tgt = nullptr;
                            if (ad.kind == NodeKind::UsingAliasDecl
                                && ad.children.size() >= 2) {
                                tgt = ad.children[1].get();
                            } else if (ad.kind == NodeKind::TypedefDecl
                                       && ad.children.size() >= 2) {
                                tgt = ad.children[0].get();
                            }
                            return tgt
                                   && !tree_has_dependent_name_ref(*tgt);
                        }
                        default:
                            return false;
                    }
                };
                int chase = 0;
                const Node* cur = &t;
                while (chase < 4
                       && (cur->kind == NodeKind::NameRef
                            || cur->kind == NodeKind::QualifiedName)) {
                    // QualifiedName cur (`A::B::…`) — manual chain
                    // walk that follows using-alias / typedef
                    // targets at each step. The plain `walk_chain`
                    // lookup can't traverse using-alias bodies,
                    // so chains like
                    // `std::chrono::milliseconds::period::num`
                    // (where `milliseconds` is a using-alias to a
                    // duration TemplateId and `period` is itself a
                    // using-alias) need this manual walk to land
                    // on the underlying class instance. Each
                    // component: ordinary find_direct; if it's a
                    // using-alias / typedef, recursively
                    // `lower_type` the target to land on the
                    // class scope. CB-48 deeper half.
                    //
                    // Multi-step QualifiedName chains whose head
                    // is a using-alias to a TemplateId or whose
                    // head is itself a TemplateId / QualifiedName.
                    // For single-step `n::size_type` paths the
                    // existing flat-path lookup below handles
                    // them; we only fire the manual walk when
                    // the flat path can't (alias-of-alias chains
                    // and TemplateId-headed QNs).
                    bool need_manual_walk = false;
                    if (cur->kind == NodeKind::QualifiedName
                        && cur->children.size() >= 2
                        && cur->children[0]) {
                        if (cur->children[0]->kind != NodeKind::NameRef) {
                            need_manual_walk = true;
                        } else if (cur->children[0]->resolved_decl
                                    && cur->children[0]->resolved_decl
                                            ->ast_node) {
                            const NodeKind hk =
                                cur->children[0]->resolved_decl
                                    ->ast_node->kind;
                            if (hk == NodeKind::UsingAliasDecl
                                || hk == NodeKind::TypedefDecl) {
                                need_manual_walk = true;
                            }
                        }
                    }
                    if (need_manual_walk) {
                        // Bootstrap: when children[0] is a complex
                        // head shape (TemplateId / QualifiedName),
                        // recurse via lower_type to get its class
                        // scope; otherwise start from the current
                        // scope chain for the first NameRef walk.
                        const Scope* step_scope = nullptr;
                        std::size_t walk_start = 0;
                        if (cur->children[0]
                            && cur->children[0]->kind
                                    != NodeKind::NameRef) {
                            TypePtr h = lower_type(*cur->children[0]);
                            if (h && h->kind == TypeKind::Struct
                                && h->class_def
                                && h->class_def->ast_back) {
                                step_scope = st_.scope_for(
                                    h->class_def->ast_back);
                                if (step_scope
                                    && step_scope->kind != ScopeKind::Class) {
                                    for (const Scope* c
                                            : step_scope->children) {
                                        if (c && c->kind == ScopeKind::Class) {
                                            step_scope = c; break;
                                        }
                                    }
                                }
                                walk_start = 1;
                                // Single-component QualifiedName
                                // (children = [<head>, leaf]): the
                                // head is the class we wanted; the
                                // remaining loop iter looks up the
                                // leaf in that class scope.
                            } else {
                                break;
                            }
                        } else {
                            step_scope = current_scope_
                                ? current_scope_ : &st_.root();
                        }
                        bool ok = true;
                        for (std::size_t i = walk_start;
                             ok && i < cur->children.size(); ++i) {
                            if (!cur->children[i]
                                || cur->children[i]->kind
                                        != NodeKind::NameRef) {
                                ok = false; break;
                            }
                            const std::string_view nm =
                                cur->children[i]->text;
                            // For the first component, walk the
                            // scope chain upward to find any
                            // enclosing match (covers locals,
                            // params, then namespaces). For
                            // subsequent components stay in the
                            // accumulated step_scope.
                            const std::vector<Declaration*>* hit = nullptr;
                            // When walk_start == 0 and i == 0,
                            // we're looking up the first component
                            // by ordinary lookup (scope-chain walk
                            // upward). For subsequent components
                            // (or when walk_start > 0), stay in
                            // the accumulated step_scope.
                            if (i == 0 && walk_start == 0) {
                                for (const Scope* s = step_scope;
                                     s; s = s->parent) {
                                    if (auto* h = s->find_direct(nm)) {
                                        if (!h->empty()) {
                                            hit = h; break;
                                        }
                                    }
                                }
                            } else {
                                hit = step_scope->find_direct(nm);
                            }
                            if (!hit || hit->empty()) {
                                ok = false; break;
                            }
                            const Declaration* picked = nullptr;
                            for (const Declaration* dd : *hit) {
                                if (!dd || !dd->ast_node) continue;
                                const NodeKind pak = dd->ast_node->kind;
                                if (pak == NodeKind::UsingAliasDecl
                                    || pak == NodeKind::TypedefDecl
                                    || pak == NodeKind::ClassDecl
                                    || dd->kind == DeclKind::Namespace) {
                                    picked = dd;
                                    break;
                                }
                            }
                            if (!picked) { ok = false; break; }
                            const Node& ad = *picked->ast_node;
                            const NodeKind ak = ad.kind;
                            // Final component AND yields a Type
                            // — fall through, the surrounding
                            // chase loop deals with returning the
                            // Struct.
                            const bool is_last =
                                (i == cur->children.size() - 1);
                            if (ad.kind == NodeKind::ClassDecl) {
                                if (picked->introduced_scope) {
                                    const Scope* cs =
                                        picked->introduced_scope;
                                    if (cs->kind != ScopeKind::Class) {
                                        for (const Scope* c :
                                                cs->children) {
                                            if (c && c->kind
                                                    == ScopeKind::Class) {
                                                cs = c; break;
                                            }
                                        }
                                    }
                                    step_scope = cs;
                                } else {
                                    ok = false; break;
                                }
                                if (is_last) {
                                    // resolve_class_decl below
                                    // will pick up via the
                                    // class_ast_to_ir_ map.
                                    const Declaration* d2 = picked;
                                    if (!d2 || !d2->ast_node) {
                                        ok = false; break;
                                    }
                                    auto it2 = class_ast_to_ir_.find(
                                        d2->ast_node);
                                    if (it2 != class_ast_to_ir_.end()) {
                                        return a.struct_of(it2->second);
                                    }
                                    ok = false; break;
                                }
                            } else if (picked->kind == DeclKind::Namespace) {
                                if (picked->introduced_scope) {
                                    step_scope = picked->introduced_scope;
                                } else {
                                    ok = false; break;
                                }
                            } else if (ak == NodeKind::UsingAliasDecl
                                        || ak == NodeKind::TypedefDecl) {
                                const Node* alias_tgt = nullptr;
                                if (ak == NodeKind::UsingAliasDecl
                                    && ad.children.size() >= 2) {
                                    alias_tgt = ad.children[1].get();
                                } else if (ak == NodeKind::TypedefDecl
                                            && ad.children.size() >= 2) {
                                    alias_tgt = ad.children[0].get();
                                }
                                if (!alias_tgt) { ok = false; break; }
                                TypePtr alias_t = lower_type(*alias_tgt);
                                if (!alias_t
                                    || alias_t->kind != TypeKind::Struct
                                    || !alias_t->class_def
                                    || !alias_t->class_def->ast_back) {
                                    // Non-class alias target —
                                    // give up the chain walk for
                                    // this branch. (Future:
                                    // primitive-typed aliases at
                                    // the leaf could return the
                                    // alias_t directly.)
                                    ok = false; break;
                                }
                                if (is_last) return alias_t;
                                step_scope = st_.scope_for(
                                    alias_t->class_def->ast_back);
                                if (!step_scope) {
                                    ok = false; break;
                                }
                            } else {
                                ok = false; break;
                            }
                        }
                        // Walk didn't return — fall through to the
                        // outer chase loop's remaining logic /
                        // resolve_class_decl. Break out of the
                        // chase loop since we've fully consumed
                        // `cur` here.
                        break;
                    }
                    std::vector<std::string_view> path;
                    bool path_ok = true;
                    if (cur->kind == NodeKind::NameRef) {
                        path.push_back(cur->text);
                    } else {
                        for (const auto& c : cur->children) {
                            if (c->kind != NodeKind::NameRef) {
                                path_ok = false; break;
                            }
                            path.push_back(c->text);
                        }
                    }
                    if (!path_ok) break;
                    LookupRequest req;
                    req.path = std::move(path);
                    req.from_scope = current_scope_
                        ? current_scope_ : &st_.root();
                    req.kind = LookupKind::Ordinary;
                    LookupResult res = lookup(st_, req);
                    const Declaration* alias = nullptr;
                    if (res.found_any() && !res.is_ambiguous) {
                        for (const Declaration* dd : res.candidates) {
                            if (!dd || !dd->ast_node) continue;
                            if (dd->kind != DeclKind::Type
                                && dd->kind != DeclKind::TypeAlias) continue;
                            if (!alias_scope_eligible(dd)) continue;
                            const NodeKind ak = dd->ast_node->kind;
                            if (ak == NodeKind::UsingAliasDecl
                                || ak == NodeKind::TypedefDecl) {
                                alias = dd;
                                break;
                            }
                        }
                    }
                    // Fallback when name-based lookup misses
                    // (we may be lowering a substituted body
                    // whose current_scope_ doesn't reach the
                    // alias's namespace): use the resolver-
                    // pinned `resolved_decl` from phase-1
                    // lookup. The NameRef leaf of cur carries
                    // this binding for any non-dependent name.
                    if (!alias && cur->kind == NodeKind::NameRef
                        && cur->resolved_decl
                        && cur->resolved_decl->ast_node) {
                        const Declaration* dd = cur->resolved_decl;
                        const NodeKind ak = dd->ast_node->kind;
                        if ((dd->kind == DeclKind::Type
                              || dd->kind == DeclKind::TypeAlias)
                            && (ak == NodeKind::UsingAliasDecl
                                 || ak == NodeKind::TypedefDecl)
                            && alias_scope_eligible(dd)) {
                            alias = dd;
                        }
                    }
                    if (!alias) break;
                    const Node& ad = *alias->ast_node;
                    const Node* tgt = nullptr;
                    if (ad.kind == NodeKind::UsingAliasDecl
                        && ad.children.size() >= 2) {
                        tgt = ad.children[1].get();
                    } else if (ad.kind == NodeKind::TypedefDecl
                               && ad.children.size() >= 2) {
                        tgt = ad.children[0].get();
                    }
                    if (!tgt) break;
                    if (tgt->kind != NodeKind::NameRef
                        && tgt->kind != NodeKind::QualifiedName) {
                        return lower_type(*tgt);
                    }
                    cur = tgt;
                    ++chase;
                }
                if (cur != &t) {
                    // Only consume the chase result when the
                    // resolved target actually lowers to a real
                    // type — otherwise fall through so callers
                    // that read class_def-bearing types (e.g.
                    // FieldAccess, the constexpr evaluator)
                    // see the same null they got before the
                    // chase landed.
                    if (TypePtr peeled = lower_type(*cur)) {
                        return peeled;
                    }
                }
            }
            const Declaration* d = resolve_class_decl(t);
            if (!d || !d->ast_node) return nullptr;
            auto it = class_ast_to_ir_.find(d->ast_node);
            if (it == class_ast_to_ir_.end()) return nullptr;
            return a.struct_of(it->second);
        }
        case NodeKind::TemplateId: {
            // Constant-folded TemplateId post fold_template_arg_constants
            // looks like `TemplateId(NameRef Buf, TemplateArgList(IntegerLit 7))`.
            // Build the canonical spelling `Buf<7>` and match it to
            // the instance ir::Class collected from the registry.
            std::string canonical;
            if (!canonicalize_template_id(t, canonical)) return nullptr;
            for (const auto& cls : module_->classes) {
                if (cls && cls->name == canonical) {
                    return a.struct_of(cls.get());
                }
            }
            // Default-arg fallback: `equal_to<>` style — the
            // TemplateArgList is empty (or shorter than the
            // primary's parameter list) but the template's
            // parameters carry defaults. Try rebuilding the
            // canonical name with those defaults filled in and
            // re-search the registry. Matches the instance the
            // batch instantiator created (it ran `build_mapping`
            // which already fills defaults).
            std::string canonical_with_defaults;
            if (canonicalize_template_id_with_defaults(
                    t, canonical_with_defaults)
                && canonical_with_defaults != canonical) {
                for (const auto& cls : module_->classes) {
                    if (cls && cls->name == canonical_with_defaults) {
                        return a.struct_of(cls.get());
                    }
                }
            }
            // Alias-peeled retry: when the canonical didn't
            // match, peel any NameRef/QualifiedName argument
            // through its resolver-pinned using-alias / typedef
            // (mirrors the spec-picker's alias hop) and retry
            // the lookup. Required for `numeric_limits<size_t>`
            // — the typedef `size_t = decltype(sizeof(0))`
            // standard-equivalent to `unsigned long`, and the
            // class registry holds `numeric_limits<unsigned
            // long int>`. Without the peel the lookup misses
            // and downstream calls (`numeric_limits<size_t>::
            // max()`) raise "method not found".
            if (t.children.size() >= 2 && t.children[1]
                && t.children[1]->kind == NodeKind::TemplateArgList) {
                auto peel_arg_alias =
                    [](const Node& n) -> const Node* {
                    const Declaration* d = n.resolved_decl;
                    if (!d && n.kind == NodeKind::QualifiedName
                        && !n.children.empty()
                        && n.children.back()) {
                        d = n.children.back()->resolved_decl;
                    }
                    if (!d || !d->ast_node) return nullptr;
                    const Node& ad = *d->ast_node;
                    if (ad.kind == NodeKind::UsingAliasDecl
                        && ad.children.size() >= 2
                        && ad.children[1]) {
                        return ad.children[1].get();
                    }
                    if (ad.kind == NodeKind::TypedefDecl
                        && ad.children.size() >= 2
                        && ad.children[0]) {
                        return ad.children[0].get();
                    }
                    return nullptr;
                };
                bool any_peeled = false;
                Node peeled_tid;
                peeled_tid.kind = NodeKind::TemplateId;
                peeled_tid.children.push_back(deep_copy(*t.children[0]));
                NodePtr peeled_args = std::make_unique<Node>();
                peeled_args->kind = NodeKind::TemplateArgList;
                for (const auto& arg : t.children[1]->children) {
                    if (!arg) continue;
                    const Node* peeled = nullptr;
                    if (arg->kind == NodeKind::NameRef
                        || arg->kind == NodeKind::QualifiedName) {
                        const Node* cur = arg.get();
                        for (int depth = 0; depth < 4; ++depth) {
                            const Node* next = peel_arg_alias(*cur);
                            if (!next || next == cur) break;
                            cur = next;
                            peeled = next;
                        }
                        // Decltype(sizeof(X)) → unsigned long.
                        if (peeled
                            && peeled->kind == NodeKind::DecltypeExpr
                            && !peeled->children.empty()
                            && peeled->children[0]
                            && (peeled->children[0]->kind == NodeKind::SizeofExpr
                                 || peeled->children[0]->kind == NodeKind::SizeofType)) {
                            auto bt = std::make_unique<Node>();
                            bt->kind = NodeKind::BuiltinType;
                            bt->keyword_id = KeywordId::Int;
                            bt->type_modifiers =
                                kTypeModUnsigned | kTypeModLong;
                            peeled_args->children.push_back(std::move(bt));
                            any_peeled = true;
                            continue;
                        }
                    }
                    if (peeled) {
                        peeled_args->children.push_back(deep_copy(*peeled));
                        any_peeled = true;
                    } else {
                        peeled_args->children.push_back(deep_copy(*arg));
                    }
                }
                if (any_peeled) {
                    peeled_tid.children.push_back(std::move(peeled_args));
                    std::string canonical_peeled;
                    if (canonicalize_template_id(peeled_tid, canonical_peeled)) {
                        for (const auto& cls : module_->classes) {
                            if (cls && cls->name == canonical_peeled) {
                                return a.struct_of(cls.get());
                            }
                        }
                        std::string canonical_peeled_def;
                        if (canonicalize_template_id_with_defaults(
                                peeled_tid, canonical_peeled_def)
                            && canonical_peeled_def != canonical_peeled) {
                            for (const auto& cls : module_->classes) {
                                if (cls && cls->name == canonical_peeled_def) {
                                    return a.struct_of(cls.get());
                                }
                            }
                        }
                    }
                }
            }
            // Alias-template inline expansion (NameRef-headed
            // form): `remove_reference_t<int&>` — the head NameRef
            // points to a `UsingAliasDecl` with a template
            // decl. Substitute the alias body with the
            // TemplateId's args bound to the alias template's
            // params and recursively lower the result. Required
            // for `std::move`'s return type
            // (`remove_reference_t<T>&&`) and any other unqualified
            // alias-template use site.
            if (t.children.size() >= 2
                && t.children[0]
                && t.children[0]->kind == NodeKind::NameRef
                && t.children[0]->resolved_decl
                && t.children[0]->resolved_decl->ast_node
                && t.children[0]->resolved_decl->ast_node->kind
                        == NodeKind::UsingAliasDecl
                && t.children[0]->resolved_decl->template_decl_node) {
                const Declaration* leaf_decl =
                    t.children[0]->resolved_decl;
                const Node* tdecl_p =
                    leaf_decl->template_decl_node;
                if (tdecl_p->kind == NodeKind::TemplateDecl
                    && tdecl_p->children.size() >= 2) {
                    const Node& tdecl = *tdecl_p;
                    const Node& ad = *leaf_decl->ast_node;
                    if (ad.children.size() >= 2
                        && ad.children[1]) {
                        SubstitutionMap mapping;
                        const Node& aparams = *tdecl.children[0];
                        const Node& aargs = *t.children[1];
                        if (aparams.kind == NodeKind::TemplateParamList
                            && aargs.kind == NodeKind::TemplateArgList) {
                            for (std::size_t k = 0;
                                 k < aparams.children.size()
                                    && k < aargs.children.size(); ++k) {
                                const Node& p = *aparams.children[k];
                                const Node* nm_node = nullptr;
                                if (p.kind == NodeKind::TemplateTypeParam
                                    && !p.children.empty()
                                    && p.children[0]->kind == NodeKind::NameRef) {
                                    nm_node = p.children[0].get();
                                } else if (p.kind == NodeKind::TemplateNonTypeParam
                                           && p.children.size() >= 2
                                           && p.children[1]->kind == NodeKind::NameRef) {
                                    nm_node = p.children[1].get();
                                }
                                if (!nm_node) continue;
                                mapping[nm_node->text] =
                                    aargs.children[k].get();
                            }
                        }
                        SubstitutionResult sr = substitute(
                            *ad.children[1], mapping);
                        if (sr.ok && sr.tree) {
                            if (TypePtr peeled = lower_type(*sr.tree)) {
                                return peeled;
                            }
                        }
                    }
                }
            }
            // Alias-template inline expansion at use site.
            // `Cls<X>::alias_template<U>` shape — when the
            // leaf names an alias template, substitute the
            // alias body with U bound from this TemplateId's
            // args AND any outer-class params bound from the
            // QualifiedName head's TemplateId args (the
            // alias body typically references the enclosing
            // class's params). Recursively lowers the
            // substituted target. Required for
            // `allocator_traits<A>::rebind_alloc<U>` and
            // similar member-alias-template use sites.
            if (t.children.size() >= 2
                && t.children[0]
                && t.children[0]->kind == NodeKind::QualifiedName) {
                const Node& head = *t.children[0];
                if (head.children.size() >= 2
                    && head.children.back()
                    && head.children.back()->kind == NodeKind::NameRef) {
                    const Node& leaf = *head.children.back();
                    const Declaration* leaf_decl = leaf.resolved_decl;
                    if (leaf_decl && leaf_decl->ast_node
                        && leaf_decl->ast_node->kind
                                == NodeKind::UsingAliasDecl
                        && leaf_decl->template_decl_node) {
                        const Node* tdecl_p =
                            leaf_decl->template_decl_node;
                        if (tdecl_p->kind == NodeKind::TemplateDecl
                            && tdecl_p->children.size() >= 2) {
                            const Node& tdecl = *tdecl_p;
                            const Node& ad = *leaf_decl->ast_node;
                            if (ad.children.size() >= 2
                                && ad.children[1]) {
                                SubstitutionMap mapping;
                                // Outer class-template
                                // substitution.
                                if (head.children.size() >= 2
                                    && head.children[0]->kind
                                            == NodeKind::TemplateId
                                    && head.children[0]->children.size() >= 2) {
                                    const Node& outer_tid =
                                        *head.children[0];
                                    const Node* outer_head =
                                        outer_tid.children[0].get();
                                    const Declaration* outer_primary = nullptr;
                                    if (outer_head) {
                                        if (outer_head->kind == NodeKind::NameRef) {
                                            outer_primary = outer_head->resolved_decl;
                                        } else if (outer_head->kind == NodeKind::QualifiedName) {
                                            outer_primary = outer_head->resolved_decl;
                                            if (!outer_primary
                                                && !outer_head->children.empty()
                                                && outer_head->children.back()) {
                                                outer_primary =
                                                    outer_head->children.back()->resolved_decl;
                                            }
                                        }
                                    }
                                    // Fallback: ordinary lookup
                                    // when the resolver didn't
                                    // pin. The outer_head names
                                    // a class template living in
                                    // some namespace scope.
                                    if (!outer_primary
                                        && outer_head
                                        && current_scope_) {
                                        std::vector<std::string_view> path;
                                        bool ok = true;
                                        if (outer_head->kind == NodeKind::NameRef) {
                                            path.push_back(outer_head->text);
                                        } else if (outer_head->kind == NodeKind::QualifiedName) {
                                            for (const auto& c : outer_head->children) {
                                                if (c->kind != NodeKind::NameRef) { ok = false; break; }
                                                path.push_back(c->text);
                                            }
                                        } else {
                                            ok = false;
                                        }
                                        if (ok && !path.empty()) {
                                            LookupRequest req;
                                            req.path = std::move(path);
                                            req.from_scope = current_scope_;
                                            req.kind = LookupKind::Ordinary;
                                            LookupResult res = lookup(st_, req);
                                            if (res.found_any()
                                                && !res.is_ambiguous) {
                                                for (const Declaration* dd : res.candidates) {
                                                    if (dd && dd->kind == DeclKind::Type
                                                        && dd->template_decl_node) {
                                                        outer_primary = dd;
                                                        break;
                                                    }
                                                }
                                            }
                                        }
                                    }
                                    if (outer_primary
                                        && outer_primary->template_decl_node) {
                                        const Node& otdecl =
                                            *outer_primary->template_decl_node;
                                        if (otdecl.kind == NodeKind::TemplateDecl
                                            && otdecl.children.size() >= 2) {
                                            const Node& oparams =
                                                *otdecl.children[0];
                                            const Node& oargs =
                                                *outer_tid.children[1];
                                            if (oparams.kind == NodeKind::TemplateParamList
                                                && oargs.kind == NodeKind::TemplateArgList) {
                                                for (std::size_t k = 0;
                                                     k < oparams.children.size()
                                                        && k < oargs.children.size(); ++k) {
                                                    const Node& p = *oparams.children[k];
                                                    const Node* nm_node = nullptr;
                                                    if (p.kind == NodeKind::TemplateTypeParam
                                                        && !p.children.empty()
                                                        && p.children[0]->kind == NodeKind::NameRef) {
                                                        nm_node = p.children[0].get();
                                                    } else if (p.kind == NodeKind::TemplateNonTypeParam
                                                               && p.children.size() >= 2
                                                               && p.children[1]->kind == NodeKind::NameRef) {
                                                        nm_node = p.children[1].get();
                                                    }
                                                    if (!nm_node) continue;
                                                    mapping[nm_node->text] =
                                                        oargs.children[k].get();
                                                }
                                            }
                                        }
                                    }
                                }
                                // Alias-template own params.
                                const Node& aparams = *tdecl.children[0];
                                const Node& aargs = *t.children[1];
                                if (aparams.kind == NodeKind::TemplateParamList
                                    && aargs.kind == NodeKind::TemplateArgList) {
                                    for (std::size_t k = 0;
                                         k < aparams.children.size()
                                            && k < aargs.children.size(); ++k) {
                                        const Node& p = *aparams.children[k];
                                        const Node* nm_node = nullptr;
                                        if (p.kind == NodeKind::TemplateTypeParam
                                            && !p.children.empty()
                                            && p.children[0]->kind == NodeKind::NameRef) {
                                            nm_node = p.children[0].get();
                                        } else if (p.kind == NodeKind::TemplateNonTypeParam
                                                   && p.children.size() >= 2
                                                   && p.children[1]->kind == NodeKind::NameRef) {
                                            nm_node = p.children[1].get();
                                        }
                                        if (!nm_node) continue;
                                        mapping[nm_node->text] =
                                            aargs.children[k].get();
                                    }
                                }
                                SubstitutionPackMap empty_packs;
                                SubstitutionResult sub =
                                    substitute(*ad.children[1],
                                                mapping, empty_packs);
                                std::fprintf(stderr, "  substitute ok=%d tree.kind=%d mapping_size=%zu\n",
                                    sub.ok?1:0,
                                    sub.tree?(int)sub.tree->kind:-1,
                                    mapping.size());
                                if (sub.ok && sub.tree) {
                                    return lower_type(*sub.tree);
                                }
                            }
                        }
                    }
                }
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}

// Build a canonical "Name<arg, arg, …>" string for a TemplateId
// whose args have already been folded to literals (or NameRef
// type-name leaves). Returns false on a shape we don't recognise.
// Locate the template Declaration backing a TemplateId's head.
// Returns the head Declaration's `template_decl_node` (the
// `TemplateDecl` AST node) when the head is resolved to a class
// template, or nullptr otherwise. Used by the default-arg-fill
// canonical path so `equal_to<>` can pick up the template's
// declared default(s) and match the instance the batch
// instantiator stored under the defaults-filled name.
const Node* Lowerer::template_decl_of_head(const Node& head) {
    const Node* leaf = nullptr;
    if (head.kind == NodeKind::NameRef) leaf = &head;
    else if (head.kind == NodeKind::QualifiedName
             && !head.children.empty()
             && head.children.back()->kind == NodeKind::NameRef) {
        leaf = head.children.back().get();
    }
    if (!leaf) return nullptr;
    const Declaration* d = leaf->resolved_decl;
    if (!d) return nullptr;
    if (d->kind != DeclKind::Type) return nullptr;
    return d->template_decl_node;
}

bool Lowerer::canonicalize_template_id_with_defaults(const Node& tid,
                                             std::string& out) {
    if (tid.children.size() < 2) return false;
    const Node* tdecl = template_decl_of_head(*tid.children[0]);
    if (!tdecl) return false;
    if (tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.empty()) return false;
    const Node& params = *tdecl->children[0];
    if (params.kind != NodeKind::TemplateParamList) return false;
    const Node& args = *tid.children[1];
    if (args.kind != NodeKind::TemplateArgList) return false;
    // Spell head first (re-using the leading branch of
    // canonicalize_template_id so the qualified-vs-unqualified
    // handling stays consistent).
    const Node& head = *tid.children[0];
    if (head.kind == NodeKind::NameRef) {
        out.append(head.text.data(), head.text.size());
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()->kind == NodeKind::NameRef) {
        const Node& leaf = *head.children.back();
        out.append(leaf.text.data(), leaf.text.size());
    } else {
        return false;
    }
    out.push_back('<');
    const std::size_t n_params = params.children.size();
    const std::size_t n_args = args.children.size();
    if (n_args > n_params) return false;
    for (std::size_t i = 0; i < n_params; ++i) {
        if (i > 0) out.append(", ");
        const Node& p = *params.children[i];
        if (i < n_args) {
            if (!spell_arg(*args.children[i], out)) return false;
        } else {
            // Missing trailing arg — pull from the param's default.
            // TemplateTypeParam layout: (NameRef, [default-type]?).
            // TemplateNonTypeParam layout: (Type, NameRef,
            // [default-expr]?).
            const Node* default_node = nullptr;
            if (p.kind == NodeKind::TemplateTypeParam
                && p.children.size() >= 2) {
                default_node = p.children[1].get();
            } else if (p.kind == NodeKind::TemplateNonTypeParam
                       && p.children.size() >= 3) {
                default_node = p.children[2].get();
            }
            if (!default_node) return false;
            if (!spell_arg(*default_node, out)) return false;
        }
    }
    out.push_back('>');
    return true;
}

bool Lowerer::canonicalize_template_id(const Node& tid, std::string& out) {
    return canonicalize_template_id(tid, out, /*preserve_ns=*/false);
}

bool Lowerer::canonicalize_template_id(const Node& tid, std::string& out,
                               bool preserve_ns) {
    if (tid.children.size() < 2) return false;
    const Node& head = *tid.children[0];
    if (head.kind == NodeKind::NameRef) {
        out.append(head.text.data(), head.text.size());
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()->kind == NodeKind::NameRef) {
        // `Outer<args>::Inner` member-template use: spell the
        // qualifier's primary template name (`Outer::Inner`)
        // rather than the instance-mangled form. The
        // instantiator's member-template canonicalisation uses
        // the PRIMARY's enclosing class name as the prefix, so
        // the lookup names line up. Namespace-qualified shapes
        // (`std::less<int>`) keep spelling just the leaf —
        // EXCEPT when `preserve_ns` is on, which mirrors the
        // instantiator's spelling for nested TemplateId args:
        // `allocator_traits<std::allocator<int>>` is registered
        // with the `std::` prefix on the inner arg.
        if (head.children.size() >= 2
            && head.children[0]->kind == NodeKind::TemplateId
            && !head.children[0]->children.empty()
            && head.children[0]->children[0]
            && head.children[0]->children[0]->kind
                    == NodeKind::NameRef) {
            const Node& outer_name =
                *head.children[0]->children[0];
            out.append(outer_name.text.data(),
                        outer_name.text.size());
            out += "::";
        } else if (preserve_ns) {
            // Walk all prefix NameRefs (the namespace
            // segments) before the leaf.
            for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
                const auto& c = head.children[i];
                if (!c || c->kind != NodeKind::NameRef) {
                    return false;
                }
                out.append(c->text.data(), c->text.size());
                out += "::";
            }
        }
        const Node& leaf = *head.children.back();
        out.append(leaf.text.data(), leaf.text.size());
    } else {
        return false;
    }
    out.push_back('<');
    const Node& args = *tid.children[1];
    if (args.kind != NodeKind::TemplateArgList) return false;
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        if (i > 0) out.append(", ");
        if (!spell_arg(*args.children[i], out)) return false;
    }
    out.push_back('>');
    return true;
}

bool Lowerer::spell_arg(const Node& a, std::string& out) {
    switch (a.kind) {
        case NodeKind::IntegerLit:
            out += std::to_string(a.int_value);
            return true;
        case NodeKind::BoolLit:
            out += (a.int_value != 0) ? "true" : "false";
            return true;
        case NodeKind::NameRef: {
            // Peel through `using` / `typedef` aliases when the
            // target is a primitive BuiltinType so the canonical
            // key produced here matches the spelling used by the
            // instantiator's registration path (which also peels).
            // See instantiate.cpp::spell for the rationale.
            // Bounded depth-4 mirrors the alias-chase loop above.
            int peel = 0;
            const Node* cur = &a;
            while (peel < 4 && cur && cur->kind == NodeKind::NameRef
                   && cur->resolved_decl
                   && cur->resolved_decl->ast_node) {
                const Node& ad = *cur->resolved_decl->ast_node;
                const Node* tgt = nullptr;
                if (ad.kind == NodeKind::UsingAliasDecl
                    && ad.children.size() >= 2) {
                    tgt = ad.children[1].get();
                } else if (ad.kind == NodeKind::TypedefDecl
                           && ad.children.size() >= 2) {
                    tgt = ad.children[0].get();
                }
                if (!tgt) break;
                if (tgt->kind == NodeKind::BuiltinType) {
                    return spell_arg(*tgt, out);
                }
                if (tgt->kind != NodeKind::NameRef) break;
                cur = tgt;
                ++peel;
            }
            out.append(cur->text.data(), cur->text.size());
            return true;
        }
        case NodeKind::QualifiedName: {
            for (std::size_t i = 0; i < a.children.size(); ++i) {
                if (i > 0) out.append("::");
                if (!spell_arg(*a.children[i], out)) return false;
            }
            return true;
        }
        case NodeKind::BuiltinType: {
            // Mirror `instantiate.cpp`'s `spell` for BuiltinType
            // so canonical names line up. `long` as a template
            // arg arrives as `BuiltinType(Int, kTypeModLong)`
            // and must spell as `long int`, not `int`.
            const std::uint8_t m = a.type_modifiers;
            if (m == 0) {
                switch (a.keyword_id) {
                    case KeywordId::Void:    out += "void";   return true;
                    case KeywordId::Bool:    out += "bool";   return true;
                    case KeywordId::Int:     out += "int";    return true;
                    case KeywordId::Char:    out += "char";   return true;
                    case KeywordId::Float:   out += "float";  return true;
                    case KeywordId::Double:  out += "double"; return true;
                    case KeywordId::Long:    out += "long";   return true;
                    case KeywordId::Short:   out += "short";  return true;
                    case KeywordId::Auto:    out += "auto";   return true;
                    default:                 return false;
                }
            }
            bool first = true;
            auto emit = [&](std::string_view s) {
                if (!first) out += ' ';
                out.append(s.data(), s.size());
                first = false;
            };
            if (m & kTypeModUnsigned) emit("unsigned");
            else if (m & kTypeModSigned) emit("signed");
            if (m & kTypeModShort) emit("short");
            if (m & kTypeModLongLong) emit("long long");
            else if (m & kTypeModLong) emit("long");
            std::string_view kw;
            switch (a.keyword_id) {
                case KeywordId::Void:    kw = "void";   break;
                case KeywordId::Bool:    kw = "bool";   break;
                case KeywordId::Int:     kw = "int";    break;
                case KeywordId::Char:    kw = "char";   break;
                case KeywordId::Float:   kw = "float";  break;
                case KeywordId::Double:  kw = "double"; break;
                case KeywordId::Long:    kw = "long";   break;
                case KeywordId::Short:   kw = "short";  break;
                case KeywordId::Auto:    kw = "auto";   break;
                default:                 return false;
            }
            emit(kw);
            return true;
        }
        case NodeKind::PointerType:
            if (a.children.empty()) return false;
            if (!spell_arg(*a.children[0], out)) return false;
            out += "*";
            return true;
        case NodeKind::ReferenceType:
            if (a.children.empty()) return false;
            if (!spell_arg(*a.children[0], out)) return false;
            out += "&";
            return true;
        case NodeKind::TemplateId:
            // Nested TemplateId arg: preserve any namespace
            // prefix on its head so canonical names match the
            // instantiator's spelling (which always preserves
            // `std::`). Without this,
            // `allocator_traits<std::allocator<int>>` would
            // build a canonical that strips the inner
            // `std::` and miss the registered instance.
            return canonicalize_template_id(a, out, /*preserve_ns=*/true);
        default:
            return false;
    }
}

const Declaration* Lowerer::resolve_class_decl(const Node& name) {
    // Unqualified NameRef: walk the scope chain ourselves so a
    // class scope's ctor declarations (registered under the
    // class's own name by `register_ctor_or_dtor`) don't shadow
    // the class type itself living in the enclosing scope. The
    // method-body case is the trigger — `current_scope_` is the
    // method's Function scope, `walk_chain` stops at the inner
    // class scope on the ctor hit, and the type-filter then
    // finds nothing. Mirrors the injected-class-name lookup
    // semantics of [class.pre]/2 at the type-resolution layer
    // without registering a second Declaration in class_scope
    // (which would re-enter the template instantiator for self-
    // referential template bodies and never terminate).
    //
    // Forward + body redeclaration handling: when a class is
    // first forward-declared (`class S;`) and later defined
    // (`class S { … };`) in the same scope, both create
    // separate Declarations sharing the same name. Pick the
    // body-bearing one so downstream `Class::fields` /
    // `find_method` walks see the full member set. Without
    // this, friend bodies referencing class fields (`a.v` on
    // an `S` operand) fail field lookup when the forward Decl
    // (empty class scope) wins the find_direct bucket race.
    auto has_class_body = [](const Declaration* d) -> bool {
        if (!d || !d->ast_node) return false;
        if (d->ast_node->kind != NodeKind::ClassDecl) return false;
        for (const auto& c : d->ast_node->children) {
            if (c && c->kind == NodeKind::ClassBody) return true;
        }
        return false;
    };
    auto pick_best_class = [&](const std::vector<Declaration*>& hits)
                              -> const Declaration* {
        const Declaration* fallback = nullptr;
        for (const Declaration* d : hits) {
            if (d->kind != DeclKind::Type
                || !d->ast_node
                || d->ast_node->kind != NodeKind::ClassDecl) continue;
            if (has_class_body(d)) return d;
            if (!fallback) fallback = d;
        }
        return fallback;
    };
    if (name.kind == NodeKind::NameRef) {
        const std::string_view nm = name.text;
        for (const Scope* s = current_scope_ ? current_scope_ : &st_.root();
             s; s = s->parent) {
            const auto* hit = s->find_direct(nm);
            if (!hit) continue;
            if (const Declaration* d = pick_best_class(*hit)) return d;
            // Non-type hit at this scope — keep walking upward.
        }
        // Scope-chain fallback when the name isn't reachable from
        // the current scope (e.g. `std::strong_ordering` NameRef
        // appearing as the deduced type of a local in `main`,
        // where unqualified `strong_ordering` doesn't resolve).
        // The resolver pinned `resolved_decl` at phase-1 lookup
        // through the original qualified-name expression — trust
        // it. Two flavours:
        //   * pinned at the class Type Decl → use as-is, but
        //     prefer the body-bearing sibling if forward.
        //   * pinned at a ctor Function whose `owning_scope` is
        //     a Class (the in-class ctor declaration). The
        //     resolver sometimes lands on a same-named ctor
        //     when both the class type and its ctor share the
        //     identifier. Step out to the owning class scope's
        //     owning_decl which IS the class Type Decl.
        if (name.resolved_decl
            && name.resolved_decl->ast_node) {
            const Declaration* d = name.resolved_decl;
            if (d->kind == DeclKind::Function
                && d->owning_scope
                && d->owning_scope->kind == ScopeKind::Class
                && d->owning_scope->owning_decl) {
                const Declaration* owner =
                    d->owning_scope->owning_decl;
                if (owner->kind == DeclKind::Type
                    && owner->ast_node
                    && owner->ast_node->kind
                        == NodeKind::ClassDecl) {
                    if (has_class_body(owner)) return owner;
                    if (owner->owning_scope) {
                        const auto* hit =
                            owner->owning_scope->find_direct(
                                name.text);
                        if (hit) {
                            if (const Declaration* better =
                                    pick_best_class(*hit)) {
                                return better;
                            }
                        }
                    }
                    return owner;
                }
            }
            if (d->kind == DeclKind::Type
                && d->ast_node->kind == NodeKind::ClassDecl) {
                if (has_class_body(d)) return d;
                if (d->owning_scope) {
                    const auto* hit =
                        d->owning_scope->find_direct(name.text);
                    if (hit) {
                        if (const Declaration* better =
                                pick_best_class(*hit)) {
                            return better;
                        }
                    }
                }
                return d;
            }
        }
        return nullptr;
    }
    std::vector<std::string_view> path;
    if (name.kind == NodeKind::QualifiedName) {
        for (const auto& c : name.children) {
            if (c->kind != NodeKind::NameRef) return nullptr;
            path.push_back(c->text);
        }
    } else {
        return nullptr;
    }
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current_scope_ ? current_scope_ : &st_.root();
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st_, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    std::vector<Declaration*> hits;
    hits.reserve(res.candidates.size());
    for (const Declaration* d : res.candidates) {
        hits.push_back(const_cast<Declaration*>(d));
    }
    return pick_best_class(hits);
}

}  // namespace detail
}  // namespace ir
