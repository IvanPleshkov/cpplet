// Types of expressions and deduction: the template arguments of a call (`deduce_template_args`), what an argument is
// for its parameter (`adjust_arg_for_param`), and default template arguments.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"
#include "semantics/apply_ctad.h"

namespace deduce_internal {
namespace {

// w59-r5 (#1515) — what a NAMED referent (a NameRef, a QualifiedName,
// or a TemplateId's head) is, read off its resolved declaration — the
// QualifiedName's own stamp, else its leaf's. `Alias` sets `*next` to
// the alias target (a non-template `using` / `typedef`); a class or
// enum is `NonReference`; everything else — unresolved, a template
// parameter, an alias template named without arguments — is Unknown.
enum class NamedReferent { NonReference, Alias, Unknown };

NamedReferent classify_named_referent(const Node& n, const Node** next) {
    const Declaration* d = n.resolved_decl;
    if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) {
        d = n.children.back()->resolved_decl;
    }
    if (!d || !d->ast_node) return NamedReferent::Unknown;
    const Node* decl = d->ast_node;
    if (decl->kind == NodeKind::TemplateDecl) {
        decl = template_wrapped_decl(*decl);
        if (!decl) return NamedReferent::Unknown;
    }
    if (decl->kind == NodeKind::ClassDecl
        || decl->kind == NodeKind::EnumDecl) {
        return NamedReferent::NonReference;
    }
    if (d->template_decl_node) return NamedReferent::Unknown;
    const Node* tgt = ast_helpers::alias_target_of(*decl);
    if (!tgt) return NamedReferent::Unknown;
    *next = tgt;
    return NamedReferent::Alias;
}

}  // namespace
}  // namespace deduce_internal

// w59-r3/r4 (#1515) — THE reference-parameter classifier: what a
// parameter declared `X&&` IS after alias expansion and reference
// collapsing ([dcl.ref]/6: `&` + anything -> `&`, `&&` + `&&` -> `&&`).
// Alias templates ([temp.alias]/2: `Id<T>`, `LRef<T>`) and non-template
// aliases (`using OR = O&;`) in the referent are transparent, so
// `LRef<T>&&` with `using LRef = X&` is `T&` (an LVALUE reference) and
// `RRef<T>&&` with `using RRef = X&&` is `T&&`. The collapsed rvalue
// reference is a FORWARDING reference, [temp.deduct.call]/3, when its
// referent is a cv-unqualified template parameter of the template being
// deduced (`type_param_names` holds exactly that template's own
// parameters, so a member template's `T&&` over an ENCLOSING class's
// parameter is not one); `*fwd_param` then names that parameter's
// NameRef (possibly a node of `storage`). A shape the walk cannot read
// (an unstamped ReferenceType, a hop limit) answers Unknown — never
// "rvalue", so no caller refuses on a guess.
ReferenceParamKind classify_reference_param(
        const Node& p,
        const std::unordered_set<std::string_view>& type_param_names,
        std::vector<NodePtr>& storage, const Node** fwd_param) {
    if (fwd_param) *fwd_param = nullptr;
    if (p.kind != NodeKind::ReferenceType || p.children.empty()
        || !p.children[0]) {
        return ReferenceParamKind::NotReference;
    }
    if (p.punct_id == PunctuatorId::Amp) return ReferenceParamKind::LValue;
    if (p.punct_id != PunctuatorId::LogicalAnd) {
        return ReferenceParamKind::Unknown;
    }
    const Node* inner = p.children[0].get();
    bool cv = false;
    for (int hop = 0; inner && hop < 16; ++hop) {
        if (inner->kind == NodeKind::QualifiedType) {
            // cv on a referent; dropped if the referent is a reference
            // ([dcl.ref]/1), otherwise it makes `const T&&` non-forwarding.
            if (inner->children.empty() || !inner->children[0]) break;
            cv = true;
            inner = inner->children[0].get();
            continue;
        }
        if (inner->kind == NodeKind::ReferenceType) {
            if (inner->punct_id == PunctuatorId::Amp) {
                return ReferenceParamKind::LValue;
            }
            if (inner->punct_id != PunctuatorId::LogicalAnd
                || inner->children.empty() || !inner->children[0]) {
                return ReferenceParamKind::Unknown;
            }
            cv = false;  // `X&& &&`: the referent is X's own
            inner = inner->children[0].get();
            continue;
        }
        if (inner->kind == NodeKind::NameRef
            || inner->kind == NodeKind::QualifiedName) {
            if (deducible_parameter_name(*inner, type_param_names)) {
                if (cv) return ReferenceParamKind::RValue;
                if (fwd_param) *fwd_param = inner;
                return ReferenceParamKind::Forwarding;
            }
            // w59-r5: a qualified name (`N::LR`, `C::LR`) walks through
            // its resolved LEAF's declaration exactly as a plain name
            // does. RValue only when the declaration PROVES a
            // non-reference type (a class / enum); an alias is walked;
            // anything unresolved or dependent answers Unknown.
            switch (classify_named_referent(*inner, &inner)) {
                case NamedReferent::NonReference:
                    return ReferenceParamKind::RValue;
                case NamedReferent::Alias:
                    continue;
                case NamedReferent::Unknown:
                    return ReferenceParamKind::Unknown;
            }
            return ReferenceParamKind::Unknown;
        }
        if (inner->kind == NodeKind::TemplateId) {
            const Declaration* ad = alias_template_head_decl(*inner);
            if (!ad) {
                // A class template's specialisation is a class type;
                // an unresolved / dependent head proves nothing.
                const Node* head = inner->children.empty()
                                       ? nullptr : inner->children[0].get();
                const Node* ignored = nullptr;
                return (head
                        && classify_named_referent(*head, &ignored)
                               == NamedReferent::NonReference)
                           ? ReferenceParamKind::RValue
                           : ReferenceParamKind::Unknown;
            }
            NodePtr ex = expand_alias_template_pattern(*inner, *ad);
            if (!ex) return ReferenceParamKind::Unknown;
            inner = ex.get();
            storage.push_back(std::move(ex));
            continue;
        }
        // The type shapes that are never references.
        if (inner->kind == NodeKind::BuiltinType
            || inner->kind == NodeKind::PointerType
            || inner->kind == NodeKind::MemberPointerType
            || inner->kind == NodeKind::ArrayType
            || inner->kind == NodeKind::FunctionType) {
            return ReferenceParamKind::RValue;
        }
        // decltype(...), a pack, anything else: not proven.
        return ReferenceParamKind::Unknown;
    }
    return ReferenceParamKind::Unknown;
}

// c6f4b — the value category [temp.deduct.call]/3 reads for a
// forwarding-reference parameter. `is_lvalue_expr_shape` judges a call
// by its callee's DECLARED return slot through the pin
// ([expr.call]/14: an lvalue iff the result type is an lvalue
// reference); a call pinned to a function TEMPLATE — `declval<V&>()`
// in an alias template's type-id copied out of its definition context,
// bound there to the template, not to an instance — declares `T&&`,
// and only the SUBSTITUTED result type says `V&`. `inferred` is
// `infer_type`'s answer for that call, which IS the substituted
// return type (the pinned-function arm deduces and substitutes it), so
// an lvalue-reference answer makes the call an lvalue. Every other
// shape keeps the shape predicate's answer.
//
// #2076 — `inferred` is read through the ONE return-type category reader
// (`value_category::return_type_category`), which follows a PINNED alias
// before it tests for a reference: a call pinned to an instance member
// answers its DECLARED return slot, `reference` (`using reference =
// value_type&;`), not a written `T&` — so `isref(v.back())` deduced
// `T = int` instead of `int&` once the call was pinned (the unpinned
// arm splices the alias chain and answered `int&`).
bool arg_is_lvalue_for_deduction(const Node& arg,
                                 const Node& inferred,
                                 SymbolTable& st,
                                 const Scope* scope) {
    // #2913 — a data member of an xvalue / prvalue object, or an element
    // of such an array member, is an XVALUE ([expr.ref]/6.2,
    // [expr.sub]/2), which the shape rule below reads as an lvalue (it
    // cannot see the member's declaration). The overload ranker's
    // category (`argument_value_category`, overload_initialization.cpp's
    // `member_access_category`) proves it, and its reference-binding
    // check then refuses the `U&` this deduced — so `fwd(S{}.i)` with
    // `fwd(T&&)` had NO viable candidate. Deduce from the same answer —
    // for the BUILT-IN shapes only (a user-defined `operator[]` / `->`
    // answers below by its return type, as before). So of `E1.*E2`, a
    // conditional and a comma, which pass such a category on.
    // `decltype(r)(r)` and `static_cast<decltype(r)&&>(r)`: only the type says it for the name `r`
    // of a structured binding.
    const Node* const written = ast_helpers::peel_parens(&arg);
    const Node* to = (written->kind == NodeKind::CastExpr || written->kind == NodeKind::NamedCast)
            && !written->children.empty()
        ? written->children[0].get() : value_category::functional_cast_target(*written);
    while (to && to->kind == NodeKind::ReferenceType && !to->children.empty()) to = to->children[0].get();
    if (value_category::has_category_of_operands(arg) || (to && to->kind == NodeKind::DecltypeExpr)) {
        // `inferred` carries the const a member of a const object
        // takes ([expr.ref]/6.2 combines the cv of E1 and E2, and an
        // array's cv is its elements', [basic.type.qualifier]/3), so
        // `k(std::move(cs).c)` deduces `T = const C` and a forwarding
        // sink copies (wave-d10: this replaces the review's
        // "every object link provably non-const" fallback).
        const refbind::Category c =
            argument_value_category(arg, &inferred, st, scope);
        if (c != refbind::Category::Unknown) return c == refbind::Category::LValue;
    }
    // The call of an operator function has the category of what it returns ([over.match.oper]/2,
    // [expr.call]/14). A class template writes that with its own parameters (`Ref operator*() const`),
    // which says nothing; `inferred` is the type of this call.
    if (value_category::called_operator(*written)) {
        const value_category::OpCallCategory c = value_category::return_type_category(&inferred);
        if (c != value_category::OpCallCategory::Builtin) return c == value_category::OpCallCategory::LValue;
    }
    if (value_category::is_lvalue_expr_shape(arg)) return true;
    return arg.kind == NodeKind::CallExpr
        && value_category::return_type_category(&inferred)
               == value_category::OpCallCategory::LValue;
}

bool is_std_initializer_list_template(const Declaration* decl,
                                      const SymbolTable& st) {
    if (!decl || decl->kind != DeclKind::Type
        || decl->name != "initializer_list") return false;
    const auto* namespaces = st.root().find_direct("std");
    if (!namespaces) return false;
    for (const Declaration* ns : *namespaces) {
        if (ns && ns->kind == DeclKind::Namespace
            && ns->introduced_scope == decl->owning_scope) return true;
    }
    return false;
}

// Declared in deduce.h, which carries the rule and the scope note.
NodePtr undecayed_string_literal_arg(const Node& arg,
                                      const Node& param_type) {
    const Node* const lit = string_literal_operand(arg);
    if (!lit) return nullptr;
    // `T (&)[N]` — written (`const T (&)[N]`, cv on the element) or
    // substituted (`const char (&)[6]`). Anything else keeps the
    // decayed pointer; see the header for why a bare `const T&` is
    // deliberately excluded.
    if (param_type.kind != NodeKind::ReferenceType
        || param_type.children.empty()) {
        return nullptr;
    }
    const Node* inner = param_type.children[0].get();
    while (inner && inner->kind == NodeKind::QualifiedType
           && !inner->children.empty()) {
        inner = inner->children[0].get();
    }
    if (!inner || inner->kind != NodeKind::ArrayType) return nullptr;
    return string_literal_array_type(*lit);
}

// The type of the string literal `arg` itself, before any decay:
// `const charT[N]` ([lex.string]/6-10).
NodePtr string_literal_array_type(const Node& arg) {
    // The encoding prefix is stashed on `keyword_id`; `text` holds the
    // lex-decoded bytes (escapes resolved, adjacent literals
    // concatenated), so the element count is bytes / code-unit width.
    // Same mapping as the IR's StringConst case (lower_expr.cpp).
    KeywordId elem_kw = arg.keyword_id;
    std::size_t unit_bytes = 1;
    switch (elem_kw) {
        case KeywordId::WCharT:
        case KeywordId::Char32T: unit_bytes = 4; break;
        case KeywordId::Char16T: unit_bytes = 2; break;
        case KeywordId::Char8T:  unit_bytes = 1; break;
        default: elem_kw = KeywordId::Char; unit_bytes = 1; break;
    }
    auto cv = std::make_unique<Node>();
    cv->kind = NodeKind::QualifiedType;
    cv->keyword_id = KeywordId::Const;
    cv->start_loc = arg.start_loc;
    cv->end_loc = arg.end_loc;
    cv->children.push_back(make_builtin(elem_kw, arg));

    auto size = std::make_unique<Node>();
    size->kind = NodeKind::IntegerLit;
    size->start_loc = arg.start_loc;
    size->end_loc = arg.end_loc;
    size->int_value =
        static_cast<std::int64_t>(arg.text.size() / unit_bytes) + 1;

    auto arr = std::make_unique<Node>();
    arr->kind = NodeKind::ArrayType;
    arr->start_loc = arg.start_loc;
    arr->end_loc = arg.end_loc;
    arr->children.push_back(std::move(cv));
    arr->children.push_back(std::move(size));
    return arr;
}

// See deduce.h.
const Node* string_literal_operand(const Node& e) {
    switch (e.kind) {
    case NodeKind::StringLit:
        return e.ud_suffix.empty() ? &e : nullptr;
    case NodeKind::CommaExpr:
        if (value_category::is_overloaded_comma(e)) return nullptr;
        [[fallthrough]];
    case NodeKind::ParenExpr:
        return e.children.empty() || !e.children.back() ? nullptr
            : string_literal_operand(*e.children.back());
    case NodeKind::TernaryExpr: {
        if (e.children.size() != 3 || !e.children[1] || !e.children[2]) return nullptr;
        const Node* const a = string_literal_operand(*e.children[1]);
        const Node* const b = a ? string_literal_operand(*e.children[2]) : nullptr;
        return b && types_equal(*string_literal_array_type(*a), *string_literal_array_type(*b))
            ? a : nullptr;
    }
    default:
        return nullptr;
    }
}

// #3134 — see deduce.h.
NodePtr string_literal_lvalue_type(const Node& e) {
    const Node* const lit = string_literal_operand(e);
    if (!lit) return nullptr;
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = PunctuatorId::Amp;
    ref->start_loc = lit->start_loc;
    ref->end_loc = lit->end_loc;
    ref->children.push_back(string_literal_array_type(*lit));
    return ref;
}

// [temp.deduct.call]/2 argument-type adjustment, applied ONCE at the
// top level of each function parameter / argument pair before
// structural deduction. When the parameter P is NOT a reference type:
// if the argument A is a reference type, the referenced type is used,
// and then A's top-level cv-qualifiers are ignored. So a by-value
// parameter `T p` called with an `int&` / `const int&` lvalue deduces
// `T = int`, not `int&` (which would silently turn the by-value param
// into a reference aliasing the caller's object, and report the wrong
// sizeof(T)). The adjustment is top-level only — nested template
// arguments such as `reference_wrapper<const int>` keep their cv, so
// `cref(reference_wrapper<const int>)` still deduces `T = const int`.
//
// Reference parameters are returned unchanged apart from the
// string-literal un-decay (`undecayed_string_literal_arg`, documented
// in deduce.h); their deduce_pattern branch performs the
// reference-collapsing / cv handling.
//
// #3114 — with `type_param_names` (the template's own parameters), a
// FORWARDING reference `T&&` and an lvalue reference to a bare,
// possibly cv-qualified parameter (`T&`, `const T&`) un-decay a string
// literal too: the literal is an LVALUE of type `const charT[N]`
// ([expr.prim.literal]/1, [lex.string]/6), so `T&&` deduces
// `T = const charT (&)[N]`, `T&` deduces `T = const charT[N]` and
// `const T&` deduces `T = charT[N]` ([temp.deduct.call]/3; a reference
// P suppresses the decay, /2). The decayed `const charT*` deduced a
// non-reference `T` for `T&&` and a `const charT*&` parameter, which no
// literal binds, for `T&`; and un-decaying `T&` alone left `o12(T&)` /
// `o12(const T&)` binding two different types, so the pair was decided
// by the binding instead of by partial ordering (which takes
// `const T&`). The caller reads the lvalue off the result
// (`literal_is_array_lvalue`).
static NodePtr adjust_arg_for_param(
        const Node& arg, NodePtr inferred, const Node* param_type,
        SymbolTable& st, const Scope* scope,
        const std::unordered_set<std::string_view>* type_param_names = nullptr) {
    if (param_type && param_type->kind == NodeKind::ReferenceType) {
        if (NodePtr undecayed =
                undecayed_string_literal_arg(arg, *param_type)) {
            return undecayed;
        }
        const Node* const lit = type_param_names ? string_literal_operand(arg) : nullptr;
        if (lit) {
            std::vector<NodePtr> storage;
            const Node* fwd = nullptr;
            const ReferenceParamKind k = classify_reference_param(
                *param_type, *type_param_names, storage, &fwd);
            const Node* referent = param_type->children.empty()
                ? nullptr : param_type->children[0].get();
            while (referent && referent->kind == NodeKind::QualifiedType
                   && (referent->keyword_id == KeywordId::Const
                       || referent->keyword_id == KeywordId::Volatile)
                   && !referent->children.empty()) {
                referent = referent->children[0].get();
            }
            const bool bare_lvalue_ref =
                k == ReferenceParamKind::LValue && referent
                && deducible_parameter_name(*referent, *type_param_names);
            const bool pointer_ref = referent && referent->kind == NodeKind::PointerType;
            if ((k == ReferenceParamKind::Forwarding && fwd)
                || bare_lvalue_ref || pointer_ref) {
                return string_literal_array_type(*lit);
            }
        }
        return inferred;
    }
    if (!inferred) return inferred;
    // [temp.deduct.call]/2.1 — P is not a reference here, so an ARRAY
    // argument is replaced by the pointer its array-to-pointer
    // conversion yields, and only other types lose their top-level cv
    // (/2.3). deduce_pattern decays a spelled `ArrayType`; an array
    // named through an ALIAS (`using CA = const int[3]`, `const A3`
    // with `using A3 = int[3]`, a typedef) reached it as the alias, so
    // a by-value `T` deduced the array alias and the top-level cv strip
    // below turned `const A3` into `A3`. cv on an array type is its
    // elements' ([basic.type.qualifier]/3), so the cv met on the way
    // wraps the pointee: `const A3` decays to `const int*`.
    {
        const Node* a = inferred.get();
        std::vector<KeywordId> cv;
        // The `const` of `T* const p` is no pattern for the elements' one.
        bool through = param_type && param_type->kind == NodeKind::QualifiedType;
        for (int i = 0; i < 16 && a; ++i) {
            if (a->kind == NodeKind::QualifiedType
                && (a->keyword_id == KeywordId::Const
                    || a->keyword_id == KeywordId::Volatile)
                && a->children.size() == 1 && a->children[0]) {
                cv.push_back(a->keyword_id);
                a = a->children[0].get();
                through = true;
                continue;
            }
            if (a->kind != NodeKind::NameRef
                && a->kind != NodeKind::QualifiedName) break;
            const Node* u = unwrap_alias_step(a);
            if (u == a && a->kind == NodeKind::NameRef)
                u = peel_alias_by_name(a, st, scope);
            if (!u || u == a) break;
            a = u;
            through = true;
        }
        if (through && a && a->kind == NodeKind::ArrayType
            && !a->children.empty() && a->children[0]) {
            NodePtr elem = deep_copy(*a->children[0]);
            for (auto it = cv.rbegin(); it != cv.rend(); ++it) {
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = *it;
                q->start_loc = arg.start_loc;
                q->end_loc = arg.end_loc;
                q->children.push_back(std::move(elem));
                elem = std::move(q);
            }
            auto decayed = std::make_unique<Node>();
            decayed->kind = NodeKind::PointerType;
            decayed->start_loc = arg.start_loc;
            decayed->end_loc = arg.end_loc;
            decayed->children.push_back(std::move(elem));
            return decayed;
        }
    }
    // #949 — the argument's reference may be spelled through an ALIAS
    // (`using reference = T&;`, which is what `std::vector::front()`
    // returns), and then `inferred` is a NameRef: the ReferenceType
    // test below misses it, `T` deduces as `Frame&`, and a by-value
    // parameter silently becomes a reference aliasing the caller's
    // object — loudly enough here that the P2748 validator rejected
    // `return x;` in the instantiated body.
    //
    // The chase only DECIDES. If the alias bottoms out in a reference
    // the referenced type is used, per [temp.deduct.call]/2; otherwise
    // the argument keeps its own spelling, because an alias to a
    // non-reference names the same type and the as-written name is
    // what every downstream key expects (cb105).
    if (inferred->kind == NodeKind::NameRef
        || inferred->kind == NodeKind::QualifiedName) {
        const Node* probe = inferred.get();
        for (int i = 0; i < 8 && probe; ++i) {
            if (probe->kind != NodeKind::NameRef
                && probe->kind != NodeKind::QualifiedName) break;
            const Node* next = unwrap_alias(probe);
            if (next == probe && probe->kind == NodeKind::NameRef) {
                next = peel_alias_by_name(probe, st, scope);
            }
            if (!next || next == probe) break;
            probe = next;
        }
        if (probe && probe != inferred.get()
            && probe->kind == NodeKind::ReferenceType
            && !probe->children.empty() && probe->children[0]) {
            inferred = deep_copy(*probe->children[0]);
        } else if (probe && probe != inferred.get()
                   && probe->kind == NodeKind::QualifiedType
                   && (probe->keyword_id == KeywordId::Const
                       || probe->keyword_id == KeywordId::Volatile)
                   && !probe->children.empty() && probe->children[0]) {
            // #3101: an alias to a cv-qualified type (`using CI = const
            // int; CI d; vv(d)`) carries top-level cv too, and those are
            // ignored like a spelled one's — the cv strip below then
            // peels them off the alias's target.
            inferred = deep_copy(*probe);
        }
    }
    if (inferred->kind == NodeKind::ReferenceType
        && !inferred->children.empty() && inferred->children[0]) {
        inferred = deep_copy(*inferred->children[0]);
    }
    // ALL of A's top-level cv-qualifiers are ignored, and the AST keeps a
    // cv-qualifier-seq as a QualifiedType CHAIN (one node per keyword,
    // spelling order — see `strip_top_level_cv`): `const volatile int`
    // is two nodes deep. #3101: peeling one node left `T = volatile int`
    // (or `const int` for `volatile const int`).
    // The chain may continue through an alias to a cv-qualified type
    // (`const S1` with `using S1 = const B<int>;`, a redundant `const`,
    // [dcl.type.cv]/1): its cv is top-level too, so the walk looks
    // through such an alias; one that names an unqualified type is kept
    // as spelled.
    if (inferred && inferred->kind == NodeKind::QualifiedType
        && !inferred->children.empty() && inferred->children[0]) {
        const Node* q = inferred.get();
        for (int i = 0; i < 32 && q; ++i) {
            if (q->kind == NodeKind::QualifiedType && !q->children.empty()
                && q->children[0]) {
                q = q->children[0].get();
                continue;
            }
            if (q->kind != NodeKind::NameRef
                && q->kind != NodeKind::QualifiedName) break;
            const Node* u = unwrap_alias(q);
            if (u == q && q->kind == NodeKind::NameRef) {
                u = peel_alias_by_name(q, st, scope);
            }
            if (!u || u == q || u->kind != NodeKind::QualifiedType
                || (u->keyword_id != KeywordId::Const
                    && u->keyword_id != KeywordId::Volatile)) {
                break;
            }
            q = u;
        }
        inferred = deep_copy(*q);
    }
    return inferred;
}

// #3160 — [dcl.fct]/5: a parameter declared with an array or function
// declarator HAS the adjusted type — `T a[3]` (and `T a[]`) is `T*`,
// `R g(A)` is `R (*)(A)` — and call deduction matches that P against
// the argument ([temp.deduct.call]/1-2). The written `ArrayType` kept
// its bound, so `t(loc)` with `int loc[10]` compared 3 against 10 and
// `t(p)` with `int* p` met an array pattern: nothing deduced. Null when
// the written type is neither (a reference to an array keeps its array:
// `T (&a)[N]` deduces N). A cv-qualified alias of an array is left as
// written. An alias template is the type that it names (#3393). Declared in deduce.h.
NodePtr adjusted_parameter_pattern(const Node& written) {
    if (const Declaration* const alias = alias_template_head_decl(written)) {
        NodePtr target = expand_alias_template_pattern(written, *alias);
        if (!target) return nullptr;
        if (NodePtr adjusted = adjusted_parameter_pattern(*target)) return adjusted;
        // `L<U>` with `template <class T> using L = T&;` binds a `const` object with `U` = `const X`.
        const Node* const referent = target->kind == NodeKind::ReferenceType ? ast_helpers::child_at(*target, 0) : nullptr;
        return referent && referent->kind != NodeKind::ReferenceType ? std::move(target) : nullptr;
    }
    NodePtr pointee;
    if (written.kind == NodeKind::ArrayType && !written.children.empty()
        && written.children[0]) {
        pointee = deep_copy(*written.children[0]);
    } else if (written.kind == NodeKind::FunctionType) {
        pointee = deep_copy(written);
    } else {
        return nullptr;
    }
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = written.start_loc;
    ptr->end_loc = written.end_loc;
    ptr->children.push_back(std::move(pointee));
    return ptr;
}

// #3114 — a string literal whose adjusted argument type is its own
// ARRAY (`adjust_arg_for_param` un-decayed it for a reference P) is an
// lvalue ([expr.prim.literal]/1). Decayed, it is the pointer prvalue the
// array-to-pointer conversion yields, and the shape rule's answer stands.
static bool literal_is_array_lvalue(const Node& arg, const Node* adjusted) {
    return adjusted && adjusted->kind == NodeKind::ArrayType && string_literal_operand(arg);
}

// c2-r2 — [expr.type] / [over.match.viable]: an expression of type
// `void` (a `(void)` cast, a call of a void function) initialises NO
// parameter — there is no implicit conversion sequence from it — so a
// call argument of type cv `void` makes deduction FAIL for every
// parameter, deducible or not ([temp.deduct.general]/11: a type that
// would make a parameter `void` is a deduction failure). Without this,
// `template<class T> int operator,(T, C)` deduced `T = void` from
// `(void)0, c` and filed a function with a `void` parameter, silently
// beating the built-in comma the `(void)` idiom exists to select.
// `void*` is a PointerType and stays an ordinary argument.
// So is an alias of it: the `pointer` of an iterator that has none, which its `operator->` returns.
// A type that a later round knows is not deduced from either.
static bool arg_type_is_void(const Node* t, SymbolTable& st) {
    NodePtr reduced;
    const Scope* written_in = nullptr;   // where the alias that led to `t` is declared
    for (int hop = 0; t && hop < 16; ++hop) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        const Node* next = value_category::alias_hop_through_pin(t);
        if (next) {
            written_in = t->resolved_decl->owning_scope;
        } else if (t->kind == NodeKind::QualifiedName) {
            if (NodePtr named = member_alias_type_as_written(*t, st)) reduced = std::move(named), next = reduced.get();
            // `using pointer = typename iterator_traits<I>::pointer;`: the name is looked up from there.
            else if (written_in) next = peel_type_alias_chain(t, st, written_in, st.instance_registry());
            if (next == t) next = nullptr;
        }
        if (!next) break;
        t = next;
    }
    if (t && t->kind == NodeKind::QualifiedName) return member_of_base_not_made_yet(*t, st);
    return t && t->kind == NodeKind::BuiltinType
        && t->keyword_id == KeywordId::Void;
}

// The names deduction binds for the template-parameter list `params`
// — THE set `deduce_template_args` deduces against, so every question
// "is this name a template parameter of the template being deduced"
// gets one answer. A type parameter (`class U` / `typename U`), an
// NTTP — which is also how a TYPE-CONSTRAINT parameter parses
// (`template<std::convertible_to<T> U>`, `template<C U>`: a
// TemplateNonTypeParam whose type slot names the concept,
// [temp.param]/2) — and a template template parameter (#683). Pack
// names go to `packs` as well. #2067 round 2: `reference_param_kind`
// collected type parameters only, so `U&&` over a constrained `U`
// read as a plain rvalue reference and refused an lvalue.
void collect_deducible_param_names(
        const Node& params,
        std::unordered_set<std::string_view>& names,
        std::unordered_set<std::string_view>* packs) {
    for (const auto& p : params.children) {
        if (!p) continue;
        if (p->kind == NodeKind::TemplateTypeParam) {
            if (p->children.empty() || !p->children[0]) continue;
            if (p->children[0]->kind != NodeKind::NameRef) continue;
            const std::string_view nm = p->children[0]->text;
            names.insert(nm);
            if (p->is_pack && packs) packs->insert(nm);
        } else if (p->kind == NodeKind::TemplateNonTypeParam
                   || p->kind == NodeKind::TemplateTemplateParam) {
            // (type-or-param-list, NameRef [, default]) — the name lives
            // in the second slot for both (#487). An NTTP pack (`int...
            // I`, index_sequence's `size_t... I`) binds through
            // pack_mapping like a type pack (#352 root); registering a
            // template template parameter is what lets `f(C<T>)` deduce
            // C from the argument's template name (#683).
            if (p->children.size() < 2 || !p->children[1]) continue;
            if (p->children[1]->kind != NodeKind::NameRef) continue;
            names.insert(p->children[1]->text);
            if (p->is_pack && packs) packs->insert(p->children[1]->text);
        }
    }
}

// Declared in deduce.h (w59-r3/r4, #1515).
ReferenceParamKind reference_param_kind(const Node* template_decl,
                                        const Node& param_type) {
    std::unordered_set<std::string_view> names;
    if (template_decl && template_decl->kind == NodeKind::TemplateDecl
        && !template_decl->children.empty() && template_decl->children[0]
        && template_decl->children[0]->kind == NodeKind::TemplateParamList) {
        collect_deducible_param_names(*template_decl->children[0], names,
                                      nullptr);
    }
    std::vector<NodePtr> storage;
    return classify_reference_param(param_type, names, storage, nullptr);
}

namespace deduce_internal {
namespace {

// #2141 R2 — a type with NO associated entity ([basic.lookup.argdep]/2:
// a fundamental type, and pointers / references / arrays / cv of one).
// Anything else — a class, an enum, a template-id, an unanswered or
// unknown type — may bring an associated namespace or class.
bool type_provably_has_no_associated_entities(const Node* t) {
    while (t) {
        switch (t->kind) {
        case NodeKind::BuiltinType:
            return true;
        case NodeKind::ReferenceType:
        case NodeKind::PointerType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        default:
            return false;
        }
    }
    return false;
}

// #2141 R2 — can a call or an operator in this `decltype` operand find
// a candidate by argument-dependent lookup? A dependent name in a
// template is looked up at the DEFINITION and, by ADL, at the point of
// INSTANTIATION ([temp.dep.candidate]); an answer read from the
// definition scope alone misses the second half (`char f(...);` at the
// definition, `long N::f(N::S)` found only by ADL). One-sided: the
// answer is "no" only when every unqualified call's arguments and every
// operator's operands have a PROVABLY fundamental type; a qualified
// callee (`E::fun(…)`, `EF<T>::fun(…)`), a member call and a call with
// no argument do no ADL ([basic.lookup.argdep]/1–2), and their
// arguments are walked like everything else.
bool decltype_operand_may_use_adl(const Node& n, SymbolTable& st,
                                  const Scope* scope,
                                  const InstanceRegistry* registry) {
    auto may_associate = [&](const Node& a) {
        NodePtr t = infer_type(a, st, scope, registry);
        return !type_provably_has_no_associated_entities(t.get());
    };
    if (n.kind == NodeKind::CallExpr && n.children.size() >= 2
        && n.children[0] && n.children[1]) {
        const Node& callee = *n.children[0];
        const Node* name = callee.kind == NodeKind::NameRef ? &callee
            : callee.kind == NodeKind::TemplateId && !callee.children.empty()
                ? callee.children[0].get() : nullptr;
        if (name && name->kind == NodeKind::NameRef
            && !is_global_qualified_name(callee)) {
            LookupRequest req;
            req.path = {name->text};
            req.from_scope = const_cast<Scope*>(scope);
            req.kind = LookupKind::Ordinary;
            if (lookup_declared_before(st, req, name->tu_order).found_any()) {   // #2612
                for (const auto& a : n.children[1]->children) {
                    if (a && may_associate(*a)) {
                        // Enabling a formerly deferred default needs a proof
                        // of usable parameter initialization as well as the
                        // full ordinary+ADL selection. Unknown stays deferred.
                        UnevaluatedPick pick = pick_unevaluated_call(st, callee,
                            const_cast<Scope*>(scope), *n.children[1], true);
                        if (!pick.return_type) return true;
                        break;
                    }
                }
            }
        }
    }
    // Calls use the full ordinary+ADL unevaluated picker. Only operator
    // shapes whose shared selection is still undecided need this guard.
    if (n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp
               || n.kind == NodeKind::PostfixUnaryOp
               || n.kind == NodeKind::CommaExpr
               || n.kind == NodeKind::FoldExpr) {
        // Every expression whose operator function may be a NON-member,
        // i.e. found by ADL ([over.match.oper]/2–3): a binary operator
        // (compound assignment included), a prefix unary one, a postfix
        // `++` / `--` (`operator++(S&, int)`), the comma operator, and a
        // fold, which expands to binary ones. `=`, `[]`, `()` and `->`
        // must be members ([over.ass] [over.sub] [over.call] [over.ref]),
        // `?:` and `.` are not overloadable, `new` / `delete` look in the
        // class and then the global scope only ([expr.new]/12), and
        // `co_await` cannot appear in an unevaluated operand
        // ([expr.await]/2) — none of them reaches a candidate by ADL.
        //
        // w118 r4 — one exception, computed rather than assumed: a
        // prefix / postfix / binary operator whose candidate set is
        // provably MEMBER-ONLY (`unevaluated_member_operator_type`: no
        // non-member `operator@` by unqualified lookup at the
        // definition, none by ADL over the operands' associated
        // entities — the set at the point of instantiation, which is
        // HERE — and a member the ranker picks) has nothing ADL could
        // add, and the definition-scope answer below is that member's.
        bool associates = false;
        for (const auto& a : n.children) {
            if (a && may_associate(*a)) { associates = true; break; }
        }
        if (associates) {
            if (n.kind == NodeKind::BinaryOp || n.kind == NodeKind::UnaryOp
                || n.kind == NodeKind::PostfixUnaryOp) {
                UnevaluatedOperandScope unevaluated(scope);
                if (!unevaluated_member_operator_type(n, st, scope,
                                                      registry)) {
                    return true;
                }
            } else {
                return true;
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && decltype_operand_may_use_adl(*c, st, scope, registry)) {
            return true;
        }
    }
    return false;
}

}  // namespace
}  // namespace deduce_internal

// w118 r4 (#2136) — see deduce.h. The body is #2141's named-default
// block, moved here unchanged so the UNNAMED parameter's key synthesis
// (instantiate_values.cpp `synth_template_id`) asks the same rule: before, an
// unnamed `class = decltype(dv<T&>()++)` reached the scope-less key
// speller with its calls unbound and nothing answered it.
NodePtr substitute_template_param_default(const Node& default_node,
                                          const Node& template_decl,
                                          const SubstitutionMap& mapping,
                                          const SubstitutionPackMap& pack_mapping,
                                          SymbolTable& st) {
    SubstitutionResult sr = substitute(default_node, mapping, pack_mapping, st.target_info());
    if (!sr.ok || !sr.tree) return nullptr;
    // #2141 — a call in the default's `decltype` operand
    // (`class X = decltype(E::fun(dv<T>()))`) is bound at the
    // template's DEFINITION, exactly as the substituted body of an
    // alias template is (instantiate_aliases.cpp
    // `try_reduce_alias_template_id_impl`): left unbound, `dv<float>()`
    // reads as a functional cast to a class `dv<float>` and the default
    // keyed `g<float, dv<float>>`.
    const Scope* def_scope = st.scope_for(&template_decl);
    if (!def_scope) {
        if (const Node* wrapped = template_wrapped_decl(template_decl)) {
            def_scope = st.scope_for(wrapped);
        }
    }
    if (def_scope) {
        bind_zero_arg_calls_at_definition(*sr.tree, def_scope, st);
        // `class = decltype(Box(dv<T>()))`: a class that the arguments say (#3556).
        semantics::deduce_classes_in(st, *sr.tree, def_scope);
    }
    // Operators whose complete candidate set is still unknown retain
    // the conservative refusal. Calls use ordinary lookup plus ADL in
    // the shared unevaluated picker (#2184).
    if (def_scope
        && decltype_operand_may_use_adl(*sr.tree, st, def_scope,
                                        st.instance_registry())) {
        SubstitutionResult fresh =
            substitute(default_node, mapping, pack_mapping, st.target_info());
        if (fresh.ok && fresh.tree) {
            semantics::deduce_classes_in(st, *fresh.tree, def_scope);
            return std::move(fresh.tree);
        }
    }
    // ... and the classes its `decltype` operands need complete are
    // requested (`decltype(E<T>::fun(dv<T>()))` names `E<float>`, which
    // nothing else instantiates).
    request_decltype_operand_classes(*sr.tree, st);
    // A default that IS a `decltype` denotes the type its operand
    // computes ([dcl.type.decltype]/1); answer it here, from the
    // template's definition scope, where a qualified call through a
    // class-template-id (`E<float>::fun(dv<float>())`) can be looked up
    // — the key speller's reduction runs scope-less and cannot, and the
    // instance was refused as having no identity. Unanswered (the class
    // not instantiated yet, see the request above) the default stays a
    // `decltype`.
    if (def_scope && sr.tree->kind == NodeKind::DecltypeExpr
        && !tree_has_dependent_name_ref(*sr.tree)) {
        if (NodePtr ty = infer_decltype_type(*sr.tree, st, def_scope,
                                             st.instance_registry())) {
            std::string probe;
            if (!tree_has_dependent_name_ref(*ty)
                && canonical::spell(*ty, probe, st.target_info()) && !probe.empty()) {
                sr.tree = std::move(ty);
            }
        }
    }
    return std::move(sr.tree);
}

// `f<int>`, `&f<int>`: one function where the arguments say which.
static bool names_template_id(const Node& e) {
    const Node* x = &e;
    while ((x->kind == NodeKind::ParenExpr || x->kind == NodeKind::UnaryOp) && x->children.size() == 1 && x->children[0])
        x = x->children[0].get();
    return x->kind == NodeKind::TemplateId;
}

bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           std::vector<NodePtr>& owned_storage) {
    SubstitutionPackMap discard;
    return deduce_template_args(template_decl, call_args, st, scope,
                                 out_mapping, discard, owned_storage);
}

bool deduce_template_args(const Node& template_decl,
                           const Node& call_args,
                           SymbolTable& st,
                           const Scope* scope,
                           SubstitutionMap& out_mapping,
                           SubstitutionPackMap& out_pack_mapping,
                           std::vector<NodePtr>& owned_storage,
                           bool ignore_non_deduced_params,
                           bool* braced_non_deduced_failure) {
    if (braced_non_deduced_failure) *braced_non_deduced_failure = false;
    if (template_decl.kind != NodeKind::TemplateDecl) return false;
    if (template_decl.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return false;
    const Node& wrapped = *wrapped_p;
    if (params.kind != NodeKind::TemplateParamList) return false;
    // c6-r2 — the ttp arm's [temp.arg.template]/3 fit check reads
    // this template's template-template parameters.
    TtpParamListScope ttp_scope(&params, &st);
    // FuncDef / FuncDecl: ParamList lives at children[2] (after the
    // return type and the name). CtorDef / CtorDecl: ParamList lives
    // at children[1] (after the name; no return type slot). CB-72 —
    // member-template ctor deduction goes through here too.
    std::size_t pl_idx = SIZE_MAX;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 3) pl_idx = 2;
    } else if (wrapped.kind == NodeKind::CtorDef
               || wrapped.kind == NodeKind::CtorDecl) {
        if (wrapped.children.size() >= 2) pl_idx = 1;
    } else {
        // Class templates can't be deduced from a call.
        return false;
    }
    if (pl_idx == SIZE_MAX) return false;
    const Node& param_list = *wrapped.children[pl_idx];
    if (param_list.kind != NodeKind::ParamList) return false;

    std::vector<const Node*> param_decls;
    // A trailing C-style `...` ([dcl.fct]) lifts the upper arity
    // bound: the extra args are matched by the ellipsis and, per
    // [temp.deduct.call]/1, take no part in deduction. Without this
    // the `f(int)` / `f(...)` SFINAE-detection idiom left its
    // fallback arm undeducible, so a call that legitimately fell
    // through to it resolved to nothing at all. #681.
    bool c_ellipsis = false;
    for (const auto& c : param_list.children) {
        if (c->kind == NodeKind::ParamDecl) param_decls.push_back(c.get());
        else if (c->kind == NodeKind::VariadicEllipsis) c_ellipsis = true;
    }
    if (call_args.kind != NodeKind::ArgList) return false;

    // Locate the (at most one) function parameter pack. Multiple
    // packs in the same function-param-list are ill-formed per the
    // standard, so we reject that case. Mid-list pack position is
    // supported: head params before the pack are matched against
    // the first N args, tail params after the pack against the
    // last K args, the pack absorbs the middle.
    std::size_t pack_param_idx = SIZE_MAX;
    for (std::size_t i = 0; i < param_decls.size(); ++i) {
        if (param_decls[i]->is_pack) {
            if (pack_param_idx != SIZE_MAX) return false;  // 2+ packs
            pack_param_idx = i;
        }
    }
    const std::size_t head_count = (pack_param_idx == SIZE_MAX)
        ? param_decls.size() : pack_param_idx;
    const std::size_t tail_count = (pack_param_idx == SIZE_MAX)
        ? 0 : (param_decls.size() - pack_param_idx - 1);
    if (pack_param_idx == SIZE_MAX) {
        // Trailing defaulted params (`T f(A, B, C = C{})`) let the
        // caller pass fewer args than the template declares. Per
        // [temp.deduct.call]/4 deduction operates only on the supplied
        // arg/param pairs — the trailing default-init params don't
        // participate in deduction at all.
        std::size_t trailing_defaults = 0;
        for (auto it = param_decls.rbegin(); it != param_decls.rend(); ++it) {
            if ((*it)->children.size() >= 3) ++trailing_defaults;
            else break;
        }
        const std::size_t min_args = param_decls.size() - trailing_defaults;
        if (call_args.children.size() < min_args
            || (!c_ellipsis
                && call_args.children.size() > param_decls.size())) {
            return false;
        }
    } else {
        if (call_args.children.size() < head_count + tail_count) return false;
    }

    // Collect the deducible names AND the template-pack names
    // (`collect_deducible_param_names` — the one collector
    // `reference_param_kind` shares). Non-type template parameters
    // join the set unconditionally: `template<int N> operator&(const
    // B<N>&, const B<N>&)` must deduce `N` from a `B<8>` arg via the
    // TemplateId-vs-TemplateId branch, and for a pure-NTTP template an
    // empty set left `B<N>` unresolved at rank time (CB-45 leftover).
    std::unordered_set<std::string_view> type_param_names;
    std::unordered_set<std::string_view> pack_template_names;
    collect_deducible_param_names(params, type_param_names,
                                  &pack_template_names);
    // No TemplateTypeParam to deduce. Two reasons we still proceed
    // rather than bail: (1) the template may carry NTTPs that the
    // caller pre-seeded in `out_mapping` via explicit template args
    // (`f<0>(x)`); (2) deduction has nothing to find anyway — the
    // mapping is complete or trivially empty. The caller's rank
    // loop does the actual type-match work; deduction's job here
    // is just to ensure every required name has a binding before
    // substitution runs.
    if (type_param_names.empty()) return true;

    // [temp.deduct.call]/4 — "if a parameter type contains no
    // template-parameters that participate in template argument
    // deduction, ... the parameter is not used to determine the
    // deduced values". Such a parameter is matched by ORDINARY
    // implicit conversion at the call, exactly like a non-template
    // function's parameter, which includes a user-defined converting
    // constructor.
    //
    // Without this gate, `deduce_pattern` bottoms out in
    // `types_equal(param, arg)` for a non-dependent parameter and a
    // single mismatch there fails the WHOLE deduction, so the
    // candidate never becomes viable and the call lowers to a
    // Placeholder. That is the function-template half of #516 —
    // e.g. `deque::insert(const_iterator, InputIt, InputIt)` called
    // with `d.begin()`, where `iterator -> const_iterator` is a
    // converting-ctor conversion on a parameter deduction must not
    // even look at. The convertibility check is not lost: the
    // caller's rank loop (`rank_template_candidate`'s `rank_pos`,
    // overload_conversions.cpp) still runs `conversion_rank(..., allow_udc)` on
    // every position and rejects the candidate if any is incompat.
    auto mentions_deducible = [&](const Node& t) {
        // Conservative over-approximation: any NameRef anywhere in
        // the parameter's type tree whose text names a deducible
        // template parameter keeps the position in deduction.
        auto walk = [&](auto&& self, const Node& n) -> bool {
            if (deducible_parameter_name(n, type_param_names)) return true;
            for (const auto& c : n.children) {
                if (c && self(self, *c)) return true;
            }
            return false;
        };
        return walk(walk, t);
    };
    // [temp.arg.explicit]/7, [temp.deduct.call]/4: a parameter whose type
    // mentions no deducible template parameter takes no part in
    // deduction — the argument only has to CONVERT to it, a user-defined
    // conversion included. The structural match below (`deduce_pattern`)
    // accepts identity and arithmetic only, so `template<class U> B(U,
    // Z)` with `Z(int)` refused `B b(2.5, 8)` and every caller that
    // reads deduction as its viability filter (the IR constructor
    // pickers — see `ignore_non_deduced_params` in deduce.h) lost the
    // candidate. Asked only after that match fails, and answered by the
    // one `is_convertible` user-defined leg (`user_conversion_exists`:
    // a non-explicit converting constructor of the parameter's class or
    // conversion function of the argument's, a deleted or ambiguous best
    // refusing), so a candidate whose parameter the argument cannot
    // reach stays out.
    const Scope* param_scope = st.scope_for(&template_decl);
    if (!param_scope) param_scope = scope;
    auto non_deduced_conversion = [&](const Node& param_type, const Node& arg_type, bool arg_is_lvalue,
                                      const Node& arg) {
        if (mentions_deducible(param_type)) return false;
        const Node* p = &param_type;
        bool p_ref = false, p_rvalue = false, p_const = false;
        if (p->kind == NodeKind::ReferenceType && !p->children.empty()
            && p->children[0]) {
            p_ref = true;
            p_rvalue = p->punct_id == PunctuatorId::LogicalAnd;
            p = p->children[0].get();
        }
        while (p->kind == NodeKind::QualifiedType && !p->children.empty()
               && p->children[0]) {
            if (p->keyword_id == KeywordId::Const) p_const = true;
            p = p->children[0].get();
        }
        const Node* a = &arg_type;
        bool a_const = false;
        if (a->kind == NodeKind::ReferenceType && !a->children.empty()
            && a->children[0]) {
            a = a->children[0].get();
        }
        while (a->kind == NodeKind::QualifiedType && !a->children.empty()
               && a->children[0]) {
            if (a->keyword_id == KeywordId::Const) a_const = true;
            a = a->children[0].get();
        }
        auto class_decl_of = [&](const Node& ty) -> const Declaration* {
            if (ty.kind == NodeKind::BuiltinType
                || ty.kind == NodeKind::PointerType
                || ty.kind == NodeKind::MemberPointerType) {
                return nullptr;
            }
            const Declaration* d = resolve_class_decl_for_type(
                &ty, st, scope, st.instance_registry());
            if (!d || d->kind != DeclKind::Type || !d->ast_node
                || d->ast_node->kind != NodeKind::ClassDecl) {
                return nullptr;
            }
            return d;
        };
        const Declaration* to_cls = class_decl_of(*p);
        const Declaration* from_cls = class_decl_of(*a);
        // `nullptr` at `int*`, `int*` at `const void*`: a standard conversion.
        const auto converts = [&](const Node& type, refbind::Category category) {
            return argument_standard_rank(type, param_type, category, st, scope, param_scope) >= 0;
        };
        if (!to_cls && !from_cls) {
            if (converts(arg_type, arg_is_lvalue ? refbind::Category::LValue : refbind::Category::PRValue)) return true;
            if (!ast_helpers::is_zero_literal(arg)) return false;
            const NodePtr null = make_builtin(KeywordId::Nullptr, arg);
            return converts(*null, refbind::Category::PRValue);
        }
        // The standard derived-to-base conversion ([over.best.ics]/6) —
        // a `Z2 : Z` argument at a `Z` / `const Z&` parameter — under
        // the reference-binding rules of [dcl.init.ref]/5: an rvalue
        // reference binds no lvalue, a non-const lvalue reference no
        // rvalue and no const object.
        if (to_cls && from_cls && to_cls != from_cls
            && semantics::derived_to_base_convertible(from_cls, to_cls)) {
            if (!p_ref) return true;
            if (p_rvalue) return !arg_is_lvalue;
            return p_const || (arg_is_lvalue && !a_const);
        }
        // A non-const lvalue reference binds no converted temporary
        // ([dcl.init.ref]/5.2): only a conversion function returning an
        // lvalue reference reaches it.
        return user_conversion_exists(*a, from_cls, *p, to_cls, st, scope,
                                      arg_is_lvalue, a_const,
                                      /*to_lvalue_ref=*/p_ref && !p_rvalue
                                          && !p_const);
    };

    // [temp.deduct.call]/1: a braced list has no expression type.
    // Nonempty std::initializer_list<P> parameters deduce P separately
    // against every element; other list arguments are non-deduced.
    // Keep the preseeded (explicit) bindings distinct from deductions:
    // explicit T permits conversions, deduced T must agree element-wise.
    const bool has_braced_argument = std::any_of(
        call_args.children.begin(), call_args.children.end(),
        [](const NodePtr& arg) { return arg && arg->kind == NodeKind::InitList; });
    const SubstitutionMap explicit_mapping = out_mapping;
    auto merge_deductions = [&](const SubstitutionMap& mapping) {
        for (const auto& binding : mapping) {
            if (explicit_mapping.count(binding.first)) continue;
            auto prior = out_mapping.find(binding.first);
            if (prior != out_mapping.end()
                && !same_deduction(binding.first, *prior->second, *binding.second, st.target_info()))
                return false;
            out_mapping[binding.first] = binding.second;
        }
        return true;
    };
    // The same model for a template parameter PACK ([temp.deduct.type]/2,
    // [temp.deduct.call]/1): every P/A pair that names the pack deduces
    // it from the explicit prefix alone, and two pairs must deduce the
    // SAME sequence. The pack used to live in ONE map that every pair
    // appended to, so `call(R (C::*)(A...), C&, A... a)` deduced `A`
    // from the member pointer, then the function parameter pack took
    // those two entries for an explicit prefix and appended two more:
    // `A = {int, int, int, int}`, and `call(&M::f, m, 40, 2)` had no
    // candidate (#2005, #1349).
    //
    // A deduced sequence is FULL — it starts at the pack's first
    // position and follows the explicit prefix — and the caller trims
    // the entries that stand for the K explicit positions
    // (overload_signature.cpp, [temp.arg.explicit]/9), so two sequences are
    // compared from position K of the deduced part on.
    const SubstitutionPackMap explicit_packs = out_pack_mapping;
    const ExplicitPacksScope explicit_scope(&explicit_packs);
    std::unordered_set<std::string_view> deduced_pack_names;
    auto merge_pack_deductions = [&](const SubstitutionPackMap& position) {
        for (const auto& [name, seq] : position) {
            auto eit = explicit_packs.find(name);
            const std::size_t k =
                eit == explicit_packs.end() ? 0 : eit->second.size();
            const bool deduced_here = seq.size() > k
                || (k == 0 && eit == explicit_packs.end());
            if (!deduced_here) continue;
            auto& out = out_pack_mapping[name];
            if (deduced_pack_names.insert(name).second) {
                out = seq;
                continue;
            }
            if (out.size() != seq.size()) return false;
            for (std::size_t j = std::min(2 * k, seq.size()); j < seq.size(); ++j) {
                if (!out[j] || !seq[j]) return false;
                if (!same_deduction(name, *out[j], *seq[j], st.target_info())) return false;
            }
        }
        return true;
    };
    std::unordered_set<std::string_view> non_deduced_list_names;
    std::unordered_set<std::string_view> other_deduction_names;
    auto remember_names = [&](auto&& self, const Node& n,
                              std::unordered_set<std::string_view>& names) -> void {
        if (!has_braced_argument || !braced_non_deduced_failure) return;
        if (deducible_parameter_name(n, type_param_names))
            names.insert(n.text);
        for (const auto& child : n.children) if (child) self(self, *child, names);
    };
    auto list_element_pattern = [&](const Node& parameter,
                                    const Node** core) -> const Node* {
        *core = nullptr;
        const Node* p = &parameter;
        for (unsigned depth = 0; p && depth < 32; ++depth) {
            const Node* alias = peel_type_alias_chain(
                p, st, param_scope, st.instance_registry());
            if (alias != p) { p = alias; continue; }
            if ((p->kind == NodeKind::ReferenceType
                 || p->kind == NodeKind::QualifiedType)
                && !p->children.empty()) {
                p = p->children[0].get();
                continue;
            }
            if (const Declaration* ad = alias_template_head_decl(*p)) {
                NodePtr expanded = expand_alias_template_pattern(*p, *ad);
                if (!expanded) return nullptr;
                p = expanded.get();
                owned_storage.push_back(std::move(expanded));
                continue;
            }
            *core = p;
            const Node* tid = p;
            if (tid->kind == NodeKind::QualifiedName && !tid->children.empty())
                tid = tid->children.back().get();
            if (!tid || tid->kind != NodeKind::TemplateId
                || tid->children.size() != 2 || !tid->children[0]
                || !tid->children[1] || tid->children[1]->children.size() != 1)
                return nullptr;
            const Node& head = *tid->children[0];
            const Declaration* decl = head.resolved_decl;
            if (!decl && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back())
                decl = head.children.back()->resolved_decl;
            if (!decl) {
                LookupRequest req;
                req.from_scope = const_cast<Scope*>(param_scope);
                req.kind = LookupKind::Ordinary;
                if (head.kind == NodeKind::NameRef) req.path = {head.text};
                else if (head.kind == NodeKind::QualifiedName) {
                    for (const auto& part : head.children) {
                        if (!part || part->kind != NodeKind::NameRef) return nullptr;
                        req.path.push_back(part->text);
                    }
                } else return nullptr;
                apply_global_qualifier(st, head, req);
                LookupResult res = lookup(st, req);
                if (!res.is_ambiguous && res.candidates.size() == 1)
                    decl = res.candidates.front();
            }
            return is_std_initializer_list_template(decl, st)
                ? tid->children[1]->children[0].get() : nullptr;
        }
        return nullptr;
    };
    std::function<bool(const Node&, const Node&)> deduce_list;
    deduce_list = [&](const Node& parameter, const Node& list) {
        const Node* core = nullptr;
        const Node* element = list_element_pattern(parameter, &core);
        // #2631 — [temp.deduct.call]/1, the array leg: P' [N] (or a
        // reference to it) against a NON-EMPTY list deduces P' from
        // every element, like `initializer_list<P'>`, and a deducible
        // N from the number of elements: `f(const T (&)[N])` called as
        // `f({1, 2, 3})` is T = int, N = 3.
        if (!element && core && core->kind == NodeKind::ArrayType
            && !core->children.empty() && core->children[0]
            && !list.children.empty()) {
            element = core->children[0].get();
            if (core->children.size() >= 2 && core->children[1]
                && deducible_parameter_name(*core->children[1],
                                            type_param_names)) {
                const std::string_view bound = core->children[1]->text;
                const auto count =
                    static_cast<std::int64_t>(list.children.size());
                auto prior = out_mapping.find(bound);
                if (prior != out_mapping.end()) {
                    if (explicit_mapping.count(bound) == 0
                        && (prior->second->kind != NodeKind::IntegerLit
                            || prior->second->int_value != count))
                        return false;
                } else {
                    auto size = std::make_unique<Node>();
                    size->kind = NodeKind::IntegerLit;
                    size->start_loc = list.start_loc;
                    size->end_loc = list.end_loc;
                    size->int_value = count;
                    owned_storage.push_back(std::move(size));
                    out_mapping[bound] = owned_storage.back().get();
                }
                remember_names(remember_names, *core->children[1],
                               other_deduction_names);
            }
        }
        if (!element) {
            // Only the known bare-T shape is a diagnostic proof. A
            // failed alias/array/pattern lookup may be a modelling gap.
            if (core && deducible_parameter_name(*core, type_param_names))
                non_deduced_list_names.insert(core->text);
            else
                remember_names(remember_names, parameter, other_deduction_names);
            return true;
        }
        if (list.children.empty()) {
            remember_names(remember_names, *element, non_deduced_list_names);
            return true;
        }
        for (const auto& arg : list.children) {
            if (!arg) return false;
            if (arg->kind == NodeKind::InitList) {
                if (!deduce_list(*element, *arg)) return false;
                continue;
            }
            NodePtr inferred = infer_operand_type(*arg, st, scope);
            if (!inferred || arg_type_is_void(inferred.get(), st)) return false;
            const bool lvalue =
                arg_is_lvalue_for_deduction(*arg, *inferred, st, scope);
            inferred = adjust_arg_for_param(*arg, std::move(inferred), element,
                                            st, scope);
            remember_names(remember_names, *element, other_deduction_names);
            SubstitutionMap element_mapping = explicit_mapping;
            SubstitutionPackMap element_packs = explicit_packs;
            const DerivedBaseCtx ctx{derived_base_top_pattern(element), &st, scope};
            DerivedBaseCtxScope derived_scope(&ctx);
            if (!deduce_pattern(*element, *inferred, type_param_names,
                    element_mapping, owned_storage, st.target_info(), lvalue, false, false,
                    &element_packs)) return false;
            if (!merge_deductions(element_mapping)) return false;
            if (!merge_pack_deductions(element_packs)) return false;
        }
        return true;
    };
    // Each argument deduces independently. Only explicitly supplied
    // template arguments permit conversion; earlier deductions must
    // agree by type identity, just as list elements do (#2267).

    // [temp.arg.explicit]/7: a parameter whose template parameters are all given
    // explicitly takes no part in deduction; the ranker judges the conversion of
    // its argument (`pick<long>(nullptr)` with `T*`).
    auto all_given_explicitly = [&](const Node& type) {
        bool names_one = false;
        const auto given = [&](const auto& self, const Node& t) -> bool {
            if (t.kind == NodeKind::NameRef && type_param_names.count(t.text)) {
                names_one = true;
                return explicit_mapping.count(t.text) != 0;
            }
            for (const auto& c : t.children)
                if (c && !self(self, *c)) return false;
            return true;
        };
        return given(given, type) && names_one;
    };
    // [temp.deduct.call]/3: the top-level cv of a parameter is ignored: `const T` and an
    // array of const, which it would match with an array for `T`.
    const auto without_top_level_cv = [](const Node& type) -> const Node& {
        const Node* t = &type;
        while (t->kind == NodeKind::QualifiedType && !t->children.empty() && t->children[0]
               && (t->keyword_id == KeywordId::Const || t->keyword_id == KeywordId::Volatile))
            t = t->children[0].get();
        return *t;
    };
    // Head-position deduction: params [0, head_count) vs args
    // [0, head_count). When the caller supplied fewer args than there
    // are head params (trailing-defaults path), only deduce on the
    // overlap; the missing positions don't participate per
    // [temp.deduct.call]/4.
    const std::size_t deduce_head =
        std::min(head_count, call_args.children.size());
    for (std::size_t i = 0; i < deduce_head; ++i) {
        const Node& pd = *param_decls[i];
        if (pd.children.empty()) continue;
        if (ignore_non_deduced_params && !mentions_deducible(*pd.children[0]))
            continue;

        if (call_args.children[i]->kind == NodeKind::InitList) {
            if (!deduce_list(*pd.children[0], *call_args.children[i]))
                return false;
            continue;
        }
        const NodePtr adjusted_p = adjusted_parameter_pattern(*pd.children[0]);
        const Node& param_type = without_top_level_cv(adjusted_p ? *adjusted_p : *pd.children[0]);

        remember_names(remember_names, param_type, other_deduction_names);
        // L7 (#2049) — the argument's type for deduction is the ONE
        // operand typing (`infer_operand_type`), the same answer the
        // operator's class-operand check and the post-deduction
        // ranker read: a call through a member alias of a
        // specialization (`reverse_iterator<const string_view*>::
        // operator*`, declared `reference` = `typename
        // iterator_traits<It>::reference`) is typed by the type that
        // alias denotes (`const string_view&`, [dcl.typedef]/2), not
        // by its unreduced `iterator_traits<…>::reference` spelling —
        // against which `basic_string_view<C, T>` deduced nothing, so
        // `*s.rbegin() != "zz"` lost its `operator==` and lowered to a
        // built-in Ne on the class value.
        NodePtr inferred = infer_operand_type(*call_args.children[i], st, scope);
        // [temp.deduct.call]/6: with a function template among them, or several that fit, a
        // non-deduced context.
        bool with_template = false;
        if (names_overload_set(*call_args.children[i], st, scope, &with_template)
            && (!inferred || (with_template && !names_template_id(*call_args.children[i])))) continue;
        if (!inferred) return false;
        if (arg_type_is_void(inferred.get(), st)) return false;
        bool arg_is_lvalue =
            arg_is_lvalue_for_deduction(*call_args.children[i], *inferred,
                                        st, scope);
        // d15 — [expr.type]/2: a prvalue of cv-qualified non-class,
        // non-array type has the unqualified type, so `dd(mki())` with
        // `CI mki();` (`using CI = const int;`) deduces `T = int` for
        // `dd(T&&)`, and `f(T&)` cannot bind it. The ranker binds the
        // same answer (`non_class_prvalue_type`).
        if (!arg_is_lvalue
            && argument_value_category(*call_args.children[i],
                                       inferred.get(), st, scope)
                   == refbind::Category::PRValue) {
            if (NodePtr adj = non_class_prvalue_type(*inferred, st, scope))
                inferred = std::move(adj);
        }
        inferred = adjust_arg_for_param(
            *call_args.children[i], std::move(inferred), &param_type,
            st, scope, &type_param_names);
        if (literal_is_array_lvalue(*call_args.children[i], inferred.get())) {
            arg_is_lvalue = true;
        }
        const DerivedBaseCtx derived_ctx{
            derived_base_top_pattern(&param_type), &st, scope};
        DerivedBaseCtxScope derived_scope(&derived_ctx);
        SubstitutionMap position_mapping = explicit_mapping;
        SubstitutionPackMap position_packs = explicit_packs;
        if (!deduce_pattern(param_type, *inferred, type_param_names,
                             position_mapping, owned_storage, st.target_info(), arg_is_lvalue,
                             /*strict_partial_spec=*/false,
                             /*under_reference=*/false,
                             &position_packs)
            || !merge_deductions(position_mapping)
            || !merge_pack_deductions(position_packs)) {
            // [temp.deduct.call]/4: a parameter that names template parameters
            // in non-deduced contexts alone takes no part either; the ranker
            // judges the conversion once the others are deduced.
            if (non_deduced_conversion(param_type, *inferred, arg_is_lvalue, *call_args.children[i])
                || all_given_explicitly(param_type)
                || (mentions_deducible(param_type) && !can_deduce_through(param_type, type_param_names))) {
                continue;
            }
            return false;
        }
    }

    // Tail-position deduction: params [pack_idx+1, end) vs args
    // [args.size()-tail_count, args.size()).
    if (tail_count > 0) {
        const std::size_t tail_arg_base =
            call_args.children.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            const Node& pd = *param_decls[pack_param_idx + 1 + k];
            if (pd.children.empty()) continue;
            if (ignore_non_deduced_params && !mentions_deducible(*pd.children[0]))
                continue;

            if (call_args.children[tail_arg_base + k]->kind == NodeKind::InitList) {
                if (!deduce_list(*pd.children[0],
                                 *call_args.children[tail_arg_base + k]))
                    return false;
                continue;
            }
            const NodePtr adjusted_p = adjusted_parameter_pattern(*pd.children[0]);
            const Node& param_type = without_top_level_cv(adjusted_p ? *adjusted_p : *pd.children[0]);

            remember_names(remember_names, param_type, other_deduction_names);
            NodePtr inferred =
                infer_operand_type(*call_args.children[tail_arg_base + k], st, scope);
            if (!inferred) return false;
            if (arg_type_is_void(inferred.get(), st)) return false;
            inferred = adjust_arg_for_param(
                *call_args.children[tail_arg_base + k], std::move(inferred),
                &param_type, st, scope);
            const DerivedBaseCtx derived_ctx{
                derived_base_top_pattern(&param_type), &st, scope};
            DerivedBaseCtxScope derived_scope(&derived_ctx);
            SubstitutionMap position_mapping = explicit_mapping;
            SubstitutionPackMap position_packs = explicit_packs;
            if (!deduce_pattern(param_type, *inferred, type_param_names,
                                 position_mapping, owned_storage, st.target_info(),
                                 /*arg_is_lvalue=*/false,
                                 /*strict_partial_spec=*/false,
                                 /*under_reference=*/false,
                                 &position_packs)
                || !merge_deductions(position_mapping)
                || !merge_pack_deductions(position_packs)) {
                const Node& targ = *call_args.children[tail_arg_base + k];
                if (non_deduced_conversion(
                        param_type, *inferred,
                        arg_is_lvalue_for_deduction(targ, *inferred, st,
                                                    scope), targ)
                    || (mentions_deducible(param_type) && !can_deduce_through(param_type, type_param_names))) {
                    continue;
                }
                return false;
            }
        }
    }

    // #2813 — [temp.deduct.call]/1: for a trailing function parameter
    // pack, deduction is performed for each remaining argument against
    // the type P of its declarator-id, whatever P is — `const S<T>&...`
    // and `P<T, U>&...` as much as `T&&...`. The loop below reads only
    // the pack's NAME under reference / cv / pointer wrappers, and any
    // other pattern made the whole call undeducible. A COMPOUND pattern
    // deduces every argument the way a non-pack parameter of type P
    // would (`deduce_pattern`, derived-to-base included); each pack the
    // pattern names takes that argument's binding as its next element,
    // and a non-pack parameter it names is merged like any other pair.
    bool compound_pack_done = false;
    if (pack_param_idx != SIZE_MAX && !param_decls[pack_param_idx]->children.empty()
        && param_decls[pack_param_idx]->children[0]) {
        const Node& pattern = *param_decls[pack_param_idx]->children[0];
        const Node* core = &pattern;
        while ((core->kind == NodeKind::ReferenceType
                || core->kind == NodeKind::QualifiedType
                || core->kind == NodeKind::PointerType)
               && !core->children.empty() && core->children[0]) {
            core = core->children[0].get();
        }
        if (core->kind != NodeKind::NameRef) {
            // The packs the pattern expands: names of template parameter
            // packs outside any nested expansion (an inner `Us...`
            // expands on its own).
            std::vector<std::string_view> names;
            auto collect = [&](auto&& self, const Node& n) -> void {
                if (n.kind == NodeKind::PackExpansion) return;
                if (n.kind == NodeKind::NameRef && pack_template_names.count(n.text)
                    && std::find(names.begin(), names.end(), n.text) == names.end()) {
                    names.push_back(n.text);
                }
                for (const auto& c : n.children) if (c) self(self, *c);
            };
            collect(collect, pattern);
            if (names.empty()) return false;
            SubstitutionPackMap sequences;
            for (std::string_view nm : names) {
                auto eit = explicit_packs.find(nm);
                sequences[nm] = eit == explicit_packs.end()
                    ? std::vector<const Node*>{} : eit->second;
            }
            const std::size_t pack_end = call_args.children.size() - tail_count;
            for (std::size_t i = head_count; i < pack_end; ++i) {
                const std::size_t slot = i - head_count;
                // [temp.arg.explicit]/6: a position every pack of the
                // pattern was given explicitly for is not deduced; the
                // ranker checks its conversion against the substituted
                // parameter.
                SubstitutionMap element_mapping = explicit_mapping;
                bool all_explicit = true;
                for (std::string_view nm : names) {
                    auto eit = explicit_packs.find(nm);
                    if (eit != explicit_packs.end() && slot < eit->second.size())
                        element_mapping[nm] = eit->second[slot];
                    else
                        all_explicit = false;
                }
                if (all_explicit) {
                    for (std::string_view nm : names)
                        sequences[nm].push_back(element_mapping[nm]);
                    continue;
                }
                const Node& call_arg = *call_args.children[i];
                if (call_arg.kind == NodeKind::InitList) {
                    if (braced_non_deduced_failure) {
                        bool other = false;
                        for (std::string_view nm : names)
                            other = other || other_deduction_names.count(nm);
                        if (!other) *braced_non_deduced_failure = true;
                    }
                    return false;
                }
                NodePtr inferred = infer_operand_type(call_arg, st, scope);
                if (!inferred || arg_type_is_void(inferred.get(), st)) return false;
                bool elem_is_lvalue =
                    arg_is_lvalue_for_deduction(call_arg, *inferred, st, scope);
                inferred = adjust_arg_for_param(call_arg, std::move(inferred),
                                                &pattern, st, scope,
                                                &type_param_names);
                if (literal_is_array_lvalue(call_arg, inferred.get()))
                    elem_is_lvalue = true;
                const Node* arg_type = inferred.get();
                owned_storage.push_back(std::move(inferred));
                const DerivedBaseCtx derived_ctx{
                    derived_base_top_pattern(&pattern), &st, scope};
                DerivedBaseCtxScope derived_scope(&derived_ctx);
                if (!deduce_pattern(pattern, *arg_type, type_param_names,
                                    element_mapping, owned_storage,
                                    st.target_info(), elem_is_lvalue,
                                    /*strict_partial_spec=*/false,
                                    /*under_reference=*/false, nullptr)) {
                    return false;
                }
                for (std::string_view nm : names) {
                    auto bound = element_mapping.find(nm);
                    if (bound == element_mapping.end() || !bound->second) return false;
                    sequences[nm].push_back(bound->second);
                    element_mapping.erase(bound);
                }
                if (!merge_deductions(element_mapping)) return false;
            }
            if (head_count < pack_end) {
                if (!merge_pack_deductions(sequences)) return false;
            } else {
                for (std::string_view nm : names) out_pack_mapping[nm];
            }
            compound_pack_done = true;
        }
    }

    // Pack deduction. The pack-param's type is a bare NameRef
    // pointing to a template pack name (`Args... args`). Args
    // between head and tail bind into the pack's element list.
    if (pack_param_idx != SIZE_MAX && !compound_pack_done) {
        const Node& pd = *param_decls[pack_param_idx];
        if (pd.children.empty()) return false;
        // Accept both `Args... args` (bare NameRef param type) and
        // `Args&&... args` / `Args&... args` (forwarding /
        // lvalue-reference pack). For the reference forms, peel the
        // outer `ReferenceType` to land on the inner pack template
        // name. A forwarding-ref pack (`Args&&...` with the bare pack
        // name as referent) additionally takes the per-element
        // [temp.deduct.call]/3 rule below — the same `T = T&` for an
        // lvalue arg / `T = T` for an rvalue that the scalar `T&&`
        // branch of `deduce_pattern` applies (#353).
        // Peel reference + cv wrappers to reach the pack's template
        // name: `Args...` (bare NameRef), `Args&&...` / `Args&...`
        // (ReferenceType), and `const Args&...` — which lands on a
        // `QualifiedType const` INSIDE the reference, so a single
        // ReferenceType peel leaves a QualifiedType, not a NameRef, and
        // the `!= NameRef` check below would reject the whole call.
        const Node* pack_param_type = pd.children[0].get();
        bool pack_via_ref = false;
        bool pack_via_pointer = false;
        while (pack_param_type
               && (pack_param_type->kind == NodeKind::ReferenceType
                   || pack_param_type->kind == NodeKind::QualifiedType
                   || pack_param_type->kind == NodeKind::PointerType)
               && !pack_param_type->children.empty()) {
            if (pack_param_type->kind == NodeKind::ReferenceType) {
                pack_via_ref = true;
            }
            if (pack_param_type->kind == NodeKind::PointerType) pack_via_pointer = true;
            pack_param_type = pack_param_type->children[0].get();
        }
        if (!pack_param_type
            || pack_param_type->kind != NodeKind::NameRef) return false;
        const std::string_view pack_name = pack_param_type->text;
        if (!pack_template_names.count(pack_name)) return false;
        // Forwarding-reference pack: the written type is exactly
        // `Args&&...` — an rvalue `ReferenceType` directly over the
        // pack's template name. `const Args&...` and `Args&...` are
        // NOT forwarding references and keep the plain binding.
        const Node& written_pack_type = *pd.children[0];
        const bool pack_is_forwarding_ref =
            written_pack_type.kind == NodeKind::ReferenceType
            && written_pack_type.punct_id == PunctuatorId::LogicalAnd
            && !written_pack_type.children.empty()
            && written_pack_type.children[0].get() == pack_param_type;

        // The pack deduces into its own sequence, seeded with the
        // explicit prefix only, and is merged like every other P/A pair:
        // a pack an earlier parameter already deduced (`R (*)(A...)`
        // before `A... a`) is CHECKED against it, never appended to.
        auto explicit_it = explicit_packs.find(pack_name);
        std::vector<const Node*> pack_list =
            explicit_it == explicit_packs.end()
                ? std::vector<const Node*>{} : explicit_it->second;
        const std::size_t explicit_pack_size = pack_list.size();
        const std::size_t pack_end =
            call_args.children.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            const Node& call_arg = *call_args.children[i];
            if (call_arg.kind == NodeKind::InitList) {
                const std::size_t slot = i - head_count;
                if (slot >= explicit_pack_size) {
                    if (braced_non_deduced_failure
                        && !other_deduction_names.count(pack_name))
                        *braced_non_deduced_failure = true;
                    return false;
                }
                pack_list.push_back(pack_list[slot]);
                continue;
            }
            NodePtr inferred = infer_operand_type(call_arg, st, scope);
            if (!inferred) return false;
            if (arg_type_is_void(inferred.get(), st)) return false;
            bool elem_is_lvalue =
                arg_is_lvalue_for_deduction(call_arg, *inferred, st, scope);
            // `pd.children[0]` is the pack's written parameter type —
            // `Args...` / `Args&&...` / `const Args&...`. Its referent
            // is always the pack's template NameRef, never an array
            // pattern, so only #3114's un-decay fires here: `Args&&...`
            // and `Args&...` see a string literal as the lvalue array it
            // is; `const Args&...` keeps the arg type as-is and the bare
            // form takes the by-value adjustment, exactly as before.
            inferred = adjust_arg_for_param(call_arg, std::move(inferred),
                                            pd.children[0].get(), st, scope,
                                            &type_param_names);
            if (literal_is_array_lvalue(call_arg, inferred.get())) {
                elem_is_lvalue = true;
            }
            if (pack_via_pointer) {
                // Ts*&... deduces the pointee Ts, not the whole C*
                // argument. Use the ordinary structural deduction for
                // each element. The overload ranker checks binding
                // against the expanded concrete parameter afterward.
                SubstitutionMap element_mapping;
                if (!deduce_pattern(written_pack_type, *inferred,
                        type_param_names, element_mapping, owned_storage,
                        st.target_info(), elem_is_lvalue, false, false, nullptr))
                    return false;
                auto bound = element_mapping.find(pack_name);
                if (bound == element_mapping.end() || !bound->second) return false;
                auto element = deep_copy(*bound->second);
                owned_storage.push_back(std::move(element));
                pack_list.push_back(owned_storage.back().get());
                continue;
            }
            if (pack_is_forwarding_ref && inferred) {
                // [temp.deduct.call]/3, per element: an lvalue argument
                // binds `Args_i = arg&` (`arg& &&` collapses to `arg&`
                // at substitution); an rvalue binds the bare type. The
                // declared reference-ness of the arg itself is absorbed
                // by P's reference binding, so peel it first — mirrors
                // the CB-204 peel in the scalar `T&&` branch. Without
                // this every element deduced bare, so a
                // `static_cast<Args&&>(args)...` forward turned every
                // lvalue into an rvalue.
                const Node* arg_for_bound = inferred.get();
                if (arg_for_bound->kind == NodeKind::ReferenceType
                    && !arg_for_bound->children.empty()
                    && arg_for_bound->children[0]) {
                    arg_for_bound = arg_for_bound->children[0].get();
                }
                NodePtr bound;
                if (elem_is_lvalue) {
                    auto rt = std::make_unique<Node>();
                    rt->kind = NodeKind::ReferenceType;
                    rt->punct_id = PunctuatorId::Amp;
                    rt->start_loc = arg_for_bound->start_loc;
                    rt->end_loc = arg_for_bound->end_loc;
                    rt->children.push_back(deep_copy(*arg_for_bound));
                    bound = std::move(rt);
                } else {
                    bound = deep_copy(*arg_for_bound);
                }
                inferred = std::move(bound);
            }
            if (!pack_is_forwarding_ref) {
                // [expr.type]/1: the type of an expression is no reference. And the cv the pattern
                // writes is not deduced again: `T` of `const T&...` is `int` for a `const int`.
                if (inferred->kind == NodeKind::ReferenceType && !inferred->children.empty()
                    && inferred->children[0]) inferred = deep_copy(*inferred->children[0]);
                const Node* w = &written_pack_type;
                if (w->kind == NodeKind::ReferenceType) w = w->children[0].get();
                for (; w->kind == NodeKind::QualifiedType && !w->children.empty() && w->children[0];
                     w = w->children[0].get()) {
                    if (inferred->kind == NodeKind::QualifiedType && inferred->keyword_id == w->keyword_id
                        && !inferred->children.empty() && inferred->children[0])
                        inferred = deep_copy(*inferred->children[0]);
                }
                // [temp.deduct.call]/2.2: `f` at a `T...` that is no reference is a pointer.
                if (!pack_via_ref && inferred->kind == NodeKind::FunctionType) {
                    auto pointer = std::make_unique<Node>();
                    pointer->kind = NodeKind::PointerType;
                    pointer->start_loc = call_arg.start_loc;
                    pointer->end_loc = call_arg.end_loc;
                    pointer->children.push_back(std::move(inferred));
                    inferred = std::move(pointer);
                }
            }
            owned_storage.push_back(std::move(inferred));
            pack_list.push_back(owned_storage.back().get());
        }
        // [temp.deduct.call]/1: deduction is performed for each
        // remaining argument; with none, this parameter deduces nothing
        // and the pack keeps what another pair (or #2631 below) binds.
        if (head_count < pack_end) {
            SubstitutionPackMap position_packs;
            position_packs[pack_name] = std::move(pack_list);
            if (!merge_pack_deductions(position_packs)) return false;
        } else {
            out_pack_mapping[pack_name];
        }
    }

    // #2631 — [temp.arg.explicit]/4: a template parameter pack not
    // otherwise deduced is deduced as an EMPTY sequence. Bind it so,
    // explicitly: left unbound, `sizeof...(U)` in the template's
    // constraint stayed unsubstituted, the constraint read as
    // undecided (= satisfied), and a pack that appears only under a
    // braced argument's non-deduced parameter (`tuple(const
    // tuple<U...>&)` for `tuple<A> t{{4}}`) instantiated `tuple<>` with
    // `sizeof...(U) == sizeof...(T)` unchecked.
    for (std::string_view nm : pack_template_names) {
        if (out_mapping.count(nm) || out_pack_mapping.count(nm)) continue;
        out_pack_mapping[nm];
    }

    // Default-template-arg fallback per [temp.param]/14: a template
    // parameter with a default can be left unbound by both explicit
    // template args and deduction, in which case the default supplies
    // the value. Walk the template's parameter list and, for any name
    // still missing from `out_mapping`, plug in the param's default
    // child if it has one. Done before the "must be covered" check so
    // `f(1, 2)` against `template<class A, class B, class C = D>` can
    // ride a default `C = D` without the caller spelling it out.
    //
    // #349: the default is a *pattern* in terms of the template's own
    // parameters (`class A = allocator<T>`), so it must be substituted
    // through the bindings deduced so far before it goes into the
    // mapping — otherwise `f(1)` against `template<class T,
    // class U = Wrap<T>>` binds U to a still-dependent `Wrap<T>` and
    // the instance is keyed/lowered as `f<int, Wrap<T>>`. Params are
    // walked in declaration order, so a default may also name an
    // earlier parameter that this very loop just defaulted.
    const auto references_bound_param = [&](const Node& n) {
        bool found = false;
        std::function<void(const Node&)> walk = [&](const Node& cur) {
            if (found) return;
            if (cur.kind == NodeKind::NameRef && cur.is_dependent
                && (out_mapping.count(cur.text)
                    || out_pack_mapping.count(cur.text))) {
                found = true;
                return;
            }
            for (const auto& c : cur.children) {
                if (c) walk(*c);
            }
        };
        walk(n);
        return found;
    };
    for (std::size_t pi = 0; pi < params.children.size(); ++pi) {
        const auto& p = params.children[pi];
        if (!p) continue;
        const Node* name_node = ast_helpers::template_param_name_node(*p);
        const Node* default_node = ast_helpers::template_param_default(*p);
        if (!name_node) continue;
        if (out_mapping.count(name_node->text)) continue;
        if (!default_node) continue;
        NodePtr filled;
        if (references_bound_param(*default_node)) {
            // #2141 / w118 r4 — the ONE substituted-default rule
            // (`substitute_template_param_default`, shared with the
            // unnamed parameter's key synthesis in instantiate_values.cpp).
            filled = substitute_template_param_default(
                *default_node, template_decl, out_mapping,
                out_pack_mapping, st);
        }
        // #2874 — a non-type default is a VALUE in the key
        // (instantiate.h `fold_deduced_nttp_default`).
        if (p->kind == NodeKind::TemplateNonTypeParam) {
            if (NodePtr value = fold_deduced_nttp_default(
                    filled ? *filled : *default_node, params, pi,
                    out_mapping, st)) {
                filled = std::move(value);
            }
        }
        if (filled) {
            owned_storage.push_back(std::move(filled));
            out_mapping[name_node->text] = owned_storage.back().get();
            continue;
        }
        out_mapping[name_node->text] = default_node;
    }
    // All non-pack type params must be covered. Pack params may be
    // empty (zero-arg pack expansion is legal C++).
    bool complete = true;
    for (std::string_view nm : type_param_names) {
        if (pack_template_names.count(nm) || out_mapping.count(nm)) continue;
        complete = false;
        if (braced_non_deduced_failure && non_deduced_list_names.count(nm)
            && !other_deduction_names.count(nm))
            *braced_non_deduced_failure = true;
    }
    return complete;
}
