// Types of expressions and deduction: operator expressions — promotions, the conversions of a class operand, member and
// non-member operators, assignment, comparison, `?:`.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"
#include "semantics/operand_validity.h"

namespace deduce_internal {

// Normalise an operand's type for the [expr.arith.conv] ladder in
// `infer_type`: peel `using` / `typedef` chains, then resolve the one
// shape an alias chain can bottom out in that is NOT itself a type
// node — `decltype(sizeof …)`, which is how <cstddef> spells `size_t`
// (`using size_t = decltype(sizeof(0));`).
//
// #864: without the second step the ladder's `rank_of` saw a
// `DecltypeExpr`, answered -1, and `infer_type` returned NULL for
// every arithmetic expression built out of a `size_t` — so `i + 1`
// was untyped, `rank_args_vec` rejected `operator[](size_type)` as
// incompatible, `resolve_operator` never pinned `v[i + 1]`, and the
// enclosing `std::move(v[i + 1])` had no argument type to deduce
// from, lowering to `Placeholder "call target unresolved"`. The bare
// `v[i]` form dodged all of it because a NameRef arg ranks by name
// equality against the parameter without ever entering the ladder.
// `conversion_rank`'s own alias peel (overload_types.cpp
// `alias_target_type`) already answers `unsigned long` for this
// shape; this is the same verdict on the inference side.
void peel_arith_operand_type(NodePtr& t, const Node& loc_src, const target::TargetInfo& ti) {
    if (!t) return;
    // #1041 — the usual arithmetic conversions act on PRVALUES: the
    // lvalue-to-rvalue conversion ([conv.lval]/2) drops the reference
    // and the TOP-LEVEL cv-qualifiers before [expr.arith.conv] runs,
    // so `const std::size_t k` is an `unsigned long` operand. Without
    // this peel `arith_operand_kind` saw a `QualifiedType` / `ReferenceType`
    // node, answered -1, and the whole BinaryOp came back UNTYPED —
    // `v[i + k]` then ranked identically against both `operator[]`
    // overloads, `resolve_operator` pinned neither, and the enclosing
    // `std::min(x, v[i + k])` had no second argument type to deduce
    // from and lowered to `Placeholder "call target unresolved"`.
    // The bare `v[k]` form dodged it because a NameRef argument ranks
    // by conversion_rank, which peels cv itself.
    //
    // The peel alternates with the alias unwrap and is bounded: an
    // alias can expand to a cv-qualified type, and `unwrap_alias` only
    // fires on a NameRef / QualifiedName at the TOP of the type, so
    // `const size_type&` hides its alias behind two wrappers.
    const Node* v = t.get();
    for (int i = 0; i < 16 && v; ++i) {
        if (const Node* u = unwrap_alias(v); u && u != v) {
            v = u;
            continue;
        }
        if ((v->kind == NodeKind::ReferenceType
             || v->kind == NodeKind::QualifiedType)
            && !v->children.empty() && v->children[0]) {
            v = v->children[0].get();
            continue;
        }
        break;
    }
    if (!v) return;
    if (v != t.get()) t = deep_copy(*v);
    if (is_sizeof_decltype(*t)) t = make_size_t_builtin(loc_src, ti);
}

// c6f7 — the alias-TEMPLATE half of the operand normaliser above, which
// needs the SymbolTable `peel_arith_operand_type` does not have. Hoisted
// from `infer_type`'s conditional-operator arm (where it reduced
// `remove_reference_t<unique_ptr<…>&>` to the class it names) so the
// BinaryOp ladder runs the SAME reduction on its operands:
// `try_reduce_alias_template_id` is the reduction the registry key and
// `lower_type` already run, bounded at 8 hops, re-peeled after each hop
// because the alias target may itself be a reference / cv-qualified /
// another alias. A decltype alias uses the same type-inference authority;
// leaving it opaque loses nullptr_t in comma and conditional expressions.
void reduce_arith_operand_aliases(NodePtr& ty, SymbolTable& st,
                                     const Node& loc_src) {
    for (int i = 0; i < 8; ++i) {
        if (!ty) break;
        // A member alias can arrive without a leaf pin, e.g. the
        // allocator_traits alias underlying vector::iterator. The
        // inferred-type walker resolves that qualified name through
        // its owning class, just as it does for auto variables.
        if (ty->kind == NodeKind::QualifiedName) {
            const Node* before = ty.get();
            reduce_inferred_alias_ids(ty, st);
            if (ty.get() == before) break;
            peel_arith_operand_type(ty, loc_src, st.target_info());
            continue;
        }
        NodePtr reduced;
        if (ty->kind == NodeKind::TemplateId) {
            reduced = try_reduce_alias_template_id(*ty, st);
        } else if (ty->kind == NodeKind::DecltypeExpr) {
            reduced = infer_decltype_type(*ty, st, nullptr);
        }
        if (!reduced) break;
        ty = std::move(reduced);
        peel_arith_operand_type(ty, loc_src, st.target_info());
    }
}

// The arithmetic kind of a (peeled) operand type, or nullopt when the
// ladder does not apply: not an arithmetic BuiltinType (`void`, a class).
std::optional<ArithOperandKind> arith_operand_kind(const Node& t, const target::TargetInfo& ti) {
    if (const std::optional<target::IntKind> k = semantics::int_kind_of(t)) {
        ArithOperandKind a;
        a.ik = *k;
        return a;
    }
    if (t.kind == NodeKind::BuiltinType) {
        // every floating kind, the extended ones included (#2300 T6 S4):
        // the ranks are `usual_arithmetic_float_kind`'s
        if (const std::optional<target::FloatKind> f = semantics::float_kind_of(
                t, ti)) {
            ArithOperandKind a;
            a.is_float = true;
            a.fk = *f;
            return a;
        }
    }
    return std::nullopt;
}

// The PROMOTED type of one arithmetic operand ([conv.prom] for an
// integer kind; a floating one is unchanged), as a fresh node.
NodePtr promoted_arith_type(const ArithOperandKind& a, const Node& loc_src, const target::TargetInfo& ti) {
    if (a.is_float) return semantics::float_kind_type_node(a.fk, loc_src);
    return semantics::int_kind_type_node(
        semantics::promoted_int_kind(a.ik, ti),
        loc_src);
}

// The composite type of two operands under the usual arithmetic
// conversions, spelled as a fresh `BuiltinType` node. Null when the ladder
// does not apply (either operand is not a fundamental arithmetic type).
//
// `l` / `r` must already have been through `peel_arith_operand_type`.
NodePtr usual_arith_result_type(const Node& l, const Node& r,
                                const Node& loc_src, const target::TargetInfo& ti) {
    const std::optional<ArithOperandKind> a = arith_operand_kind(l, ti);
    const std::optional<ArithOperandKind> b = arith_operand_kind(r, ti);
    if (!a || !b) return nullptr;
    if (a->is_float || b->is_float) {
        // [expr.arith.conv]/1.2-1.4: the floating operand of greater
        // rank; an integer operand converts to the floating one.
        // Two floating operands: THE floating ladder
        // (`usual_arithmetic_float_kind`: [conv.rank]/2 with the extended
        // kinds — the one the IR and the executor use); null where the
        // ranks are unordered, as the IR refuses them.
        if (a->is_float && b->is_float) {
            const std::optional<target::FloatKind> k =
                semantics::usual_arithmetic_float_kind(a->fk, b->fk, ti);
            if (!k) return nullptr;
            return semantics::float_kind_type_node(*k, loc_src);
        }
        return semantics::float_kind_type_node(a->is_float ? a->fk : b->fk,
                                               loc_src);
    }
    return semantics::int_kind_type_node(
        semantics::usual_arithmetic_int_kind(a->ik, b->ik,
                                             ti),
        loc_src);
}

// The EnumDecl a type node names through its own pin (`E`) or the last
// component of a qualified name (`N::E`), else null. One predicate for
// "does this type name an enumeration" across infer_type's arms (#1052):
// operand promotion, the enum target of a conversion and the reversed
// built-in subscript (#2761) all ask it.
const Node* enum_decl_named_by_type(const Node* n) {
    if (!n) return nullptr;
    const Declaration* d = n->resolved_decl;
    if (!d && n->kind == NodeKind::QualifiedName
        && !n->children.empty() && n->children.back()) {
        d = n->children.back()->resolved_decl;
    }
    if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
        return d->ast_node;
    }
    return nullptr;
}

namespace {

// [expr.arith.conv]/1 + [conv.prom]/3-4 — an operand of UNSCOPED
// enumeration type undergoes the integral promotions before the usual
// arithmetic conversions run. `arith_operand_kind` knows only BuiltinTypes,
// so before this every `K + 2` over an enumerator came back UNTYPED —
// and with it the `auto` return of any function or lambda returning one
// (#1606: `[] { return K + z; }` inside a class, template or not). The
// type it promotes from is `enum_promotion_type`'s (fold_constants.h) —
// the SAME answer the IR's enumeration type promotes by (its
// `enum_promotion` decoration, #2300 T3): the written enum-base (an alias
// base peeled by `peel_arith_operand_type`, so `: u64` is `unsigned long
// long` and `: short` then promotes to `int` in the ladder), or for no
// fixed type the first of int / unsigned / long holding every value of
// the range — not the storage type, which is the ABI's (#2314); an enum whose
// values do not fold stays UNTYPED (loud), never a guessed `int`. The
// operand EXPRESSION is read too: a name pinned to an enumerator names
// its EnumDecl even where the inferred type is missing (before #1648 an
// unnamed enum had no name `type_slot_of_enumerator` could spell; the
// parser now mints one, so this is the fallback, not the only route). A scoped enum (`enum class`) does not promote — its
// arithmetic is ill-formed — and keeps the ladder's null.
//
//
// `unscoped_enum_of_operand` answers which enumeration that is (its
// EnumDecl, or null) for an operand of type `t` (possibly null) and
// expression `e`; `promote_unscoped_enum_operand` replaces `t` by the
// promoted type.
const Node* unscoped_enum_of_operand(const Node* t, const Node& e) {
    auto enum_of_type = [](const Node* n) -> const Node* {
        return enum_decl_named_by_type(n);
    };
    const Node* ed = t ? enum_of_type(t) : nullptr;
    if (!ed && (e.kind == NodeKind::NameRef
                || e.kind == NodeKind::QualifiedName)) {
        const Declaration* d = e.resolved_decl;
        if (!d && e.kind == NodeKind::QualifiedName
            && !e.children.empty() && e.children.back()) {
            d = e.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Enumerator && d->enum_decl_node
            && d->enum_decl_node->kind == NodeKind::EnumDecl) {
            // Only when the type is missing or IS that enum: a pin to
            // an enumerator whose inferred type is something else is
            // not this rule's to override.
            if (!t || enum_of_type(t) == d->enum_decl_node) {
                ed = d->enum_decl_node;
            }
        }
    }
    if (!ed) return nullptr;
    if (ed->keyword_id == KeywordId::Class
        || ed->keyword_id == KeywordId::Struct) {
        return nullptr;
    }
    return ed;
}

}  // namespace

void promote_unscoped_enum_operand(NodePtr& t, const Node& e,
                                   const Node& loc_src, const target::TargetInfo& ti) {
    const Node* ed = unscoped_enum_of_operand(t.get(), e);
    if (!ed) return;
    // [conv.prom]/3-4 — the type the enumeration promotes FROM: by its
    // value range when it has no fixed type (NOT its storage type, which
    // is the ABI's — `enum { a = 1 }` is stored in `unsigned int` and
    // promotes to `int`, #2314), its fixed type otherwise.
    NodePtr storage;
    const Node* under = semantics::enum_promotion_type(*ed, storage, ti);
    if (!under) return;   // values do not fold: no guess, the ladder declines
    NodePtr u = deep_copy(*under);
    peel_arith_operand_type(u, loc_src, ti);
    if (!u || !arith_operand_kind(*u, ti)) return;
    t = std::move(u);
}

// [conv.prom]/5 — an operand that NAMES a bit-field (`s.x`, `p->x`, an
// implicit-`this` member `x`, cv / parens peeled by the caller) promotes
// by its WIDTH, not by its declared type: to `int` if `int` holds every
// value of the field, else `unsigned int` if that does, else not at all
// (`promoted_bit_field_kind`, the ONE rule — T2, #2300). So `unsigned x :
// 3` is an `int` in arithmetic, where its declared `unsigned` made the
// ladder answer `unsigned` (g++: int). `t` is the operand's inferred,
// already-peeled type; it is replaced only for an integer kind (a
// bit-field of enumeration type promotes as its type does, /5 last
// sentence) whose width folds. Every other operand is left alone.
void promote_bit_field_operand(NodePtr& t, const Node& e, SymbolTable& st,
                               const Scope* scope,
                               const InstanceRegistry* registry) {
    const Node* const field = t ? bit_field_named_by(e, st, scope, registry) : nullptr;
    if (!field) return;
    const Node& bf = *field;   // (Type, Name, Width)
    if (bf.children.size() < 3 || !bf.children[1] || !bf.children[2]
        || bf.children[1]->kind != NodeKind::NameRef) {
        return;
    }
    const std::optional<std::int64_t> w = semantics::nttp_value(*bf.children[2], st.target_info());
    if (!w || *w <= 0) return;
    const std::optional<target::IntKind> k = semantics::int_kind_of(*t);
    if (!k) return;
    if (const std::optional<target::IntKind> p = semantics::promoted_bit_field_kind(
            *k, static_cast<unsigned>(*w), st.target_info())) {
        t = semantics::int_kind_type_node(*p, e);
    }
}

}  // namespace deduce_internal

// The declaration of the bit-field that `e` names, null when it names none.
const Node* bit_field_named_by(const Node& e, SymbolTable& st, const Scope* scope, const InstanceRegistry* registry) {
    const Node* x = &e;
    while (x && x->kind == NodeKind::ParenExpr && !x->children.empty()) {
        x = x->children[0].get();
    }
    if (!x) return nullptr;
    const Declaration* d = nullptr;
    if (x->kind == NodeKind::MemberAccess) {
        d = member_access_field_decl(*x, st, scope, registry);
    } else if (x->kind == NodeKind::NameRef) {
        d = x->resolved_decl;
    } else if (x->kind == NodeKind::QualifiedName && !x->children.empty()
               && x->children.back()) {
        d = x->resolved_decl ? x->resolved_decl
                             : x->children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Variable || !d->ast_node
        || d->ast_node->kind != NodeKind::BitFieldDecl) {
        return nullptr;
    }
    return d->ast_node;
}

// See deduce.h. The class is found by ordinary qualified lookup from
// the global scope — the same lookup `std::strong_ordering` written in
// the program performs — and the node is pinned so every consumer
// (`lower_type`, the canonical speller, overload ranking) resolves it
// from ANY scope, as the synthesized `initializer_list` head is.
NodePtr rewrite_reversed_builtin_spaceship(const Node& expr, SymbolTable& st,
                                           const Scope* scope,
                                           const InstanceRegistry* registry) {
    if (expr.kind != NodeKind::BinaryOp || expr.punct_id != PunctuatorId::Spaceship
        || !expr.is_rewritten_spaceship || !expr.is_reversed_operands
        || expr.rewritten_zero_cmp || !expr.resolved_decl) return nullptr;
    NodePtr call = deep_copy(expr);
    call->is_rewritten_spaceship = false;
    call->rewritten_zero_cmp = nullptr;
    NodePtr type = infer_operand_type(*call, st, scope, registry);
    const Node* core = type.get();
    for (int hop = 0; core && hop < 16; ++hop) {
        if (core->kind == NodeKind::QualifiedType || core->kind == NodeKind::ReferenceType)
            core = core->children.empty() ? nullptr : core->children[0].get();
        else if (const Node* alias = value_category::alias_hop_through_pin(core)) core = alias;
        else break;
    }
    if (!core) return nullptr;
    const auto integer = semantics::int_kind_of(*core);
    // Mixed bool/integer spaceship is ill-formed; 0 is an int.
    if ((!integer || *integer == target::IntKind::Bool)
        && !semantics::float_kind_of(*core, st.target_info())) return nullptr;
    auto zero = std::make_unique<Node>();
    zero->kind = NodeKind::IntegerLit;
    zero->int_value = 0;
    zero->start_loc = expr.start_loc;
    zero->end_loc = expr.end_loc;
    auto rewritten = std::make_unique<Node>();
    rewritten->kind = NodeKind::BinaryOp;
    rewritten->punct_id = PunctuatorId::Spaceship;
    rewritten->start_loc = expr.start_loc;
    rewritten->end_loc = expr.end_loc;
    rewritten->tu_index = expr.tu_index;
    rewritten->children.push_back(std::move(zero));
    rewritten->children.push_back(std::move(call));
    return rewritten;
}

namespace deduce_internal {

// A fresh `std::<cat>` QualifiedName for the class the program's own
// header declares, pinned as `std_comparison_category_type` documents
// (deduce.h); null when that header was not included.
NodePtr std_class_type(SymbolTable& st, std::string_view cat,
                       const Node& loc_src) {
    LookupRequest req;
    req.path = {std::string_view("std"), cat};
    req.from_scope = &st.root();
    req.kind = LookupKind::Ordinary;
    const Declaration* cls = nullptr;
    for (const Declaration* d : lookup(st, req).candidates) {
        if (d && d->kind == DeclKind::Type) { cls = d; break; }
    }
    if (!cls) return nullptr;
    const Declaration* ns = nullptr;
    {
        LookupRequest nreq;
        nreq.path = {std::string_view("std")};
        nreq.from_scope = &st.root();
        nreq.kind = LookupKind::Ordinary;
        for (const Declaration* d : lookup(st, nreq).candidates) {
            if (d && d->kind == DeclKind::Namespace) { ns = d; break; }
        }
    }
    auto name = [&](std::string_view text, const Declaration* pin) {
        auto n = std::make_unique<Node>();
        n->kind = NodeKind::NameRef;
        n->text = text;
        n->start_loc = loc_src.start_loc;
        n->end_loc = loc_src.start_loc;
        n->resolved_decl = pin;
        return n;
    };
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedName;
    q->start_loc = loc_src.start_loc;
    q->end_loc = loc_src.end_loc;
    q->resolved_decl = cls;
    q->children.push_back(name("std", ns));
    q->children.push_back(name(cat, cls));
    return q;
}

}  // namespace deduce_internal

NodePtr std_comparison_category_type(SymbolTable& st, bool partial,
                                     const Node& loc_src) {
    return std_class_type(st,
                          partial ? std::string_view("partial_ordering")
                                  : std::string_view("strong_ordering"),
                          loc_src);
}

namespace deduce_internal {

std::vector<NonmemberOperatorMemo>& nonmember_operator_memos() {
    static thread_local std::vector<NonmemberOperatorMemo> memos;
    return memos;
}

}  // namespace deduce_internal

// w118 r4 (#2136) — see deduce.h.
NodePtr unevaluated_member_operator_type(const Node& expr, SymbolTable& st,
                                         const Scope* scope,
                                         const InstanceRegistry* registry,
                                         bool comparison) {
    if (!scope || expr.resolved_decl) return nullptr;
    const bool postfix = expr.kind == NodeKind::PostfixUnaryOp;
    const bool unary = expr.kind == NodeKind::UnaryOp;
    const bool comma = expr.kind == NodeKind::CommaExpr;
    const bool binary = expr.kind == NodeKind::BinaryOp || comma;
    // w118 r6 — `a[i]` over a class is `(a).operator[](i)`, and
    // `operator[]` must be a member ([over.sub]/1): its candidate set
    // is member-only by definition.
    const bool subscript = expr.kind == NodeKind::SubscriptExpr;
    if (!postfix && !unary && !binary && !subscript) return nullptr;
    if (subscript ? expr.children.size() < 2
                  : expr.children.size() != (binary ? 2u : 1u)) {
        return nullptr;
    }
    for (const auto& c : expr.children) {
        if (!c) return nullptr;
    }
    // [over.match.oper]/3.4: an equality / relational / three-way
    // operator also has REWRITTEN and synthesized candidates (`b == a`,
    // `(a <=> b) < 0`), which a member lookup of the written name does
    // not see — not answered here, unless the caller asked for the
    // written-name selection alone (#2869 `comparison`; never `<=>`).
    if (!subscript) {
        switch (expr.punct_id) {
        case PunctuatorId::Equal: case PunctuatorId::NotEqual:
        case PunctuatorId::Less: case PunctuatorId::Greater:
        case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
            if (!comparison || !binary) return nullptr;
            break;
        case PunctuatorId::Spaceship: {
            // #3029 — `x <=> y` with x and y of ONE type (the same type,
            // the same value category: `a <=> b` over two `const C&`
            // requires-parameters): the synthesized reversed candidates
            // `y <=> x` ([over.match.oper]/3.4.3) are the written ones
            // with the argument positions swapped, so none is better than
            // the written best — that would make all four conversion
            // sequences equal, and a non-rewritten candidate wins that
            // tie ([over.match.best.general]/2.8). When the expression
            // is well-formed it calls the written-name selection,
            // answered as a #2869 comparison's (the re-entry below,
            // `comparison` set); an ambiguity with a reversal (`using
            // B::operator<=>;` in `D : B`) is typed too — the permissive
            // direction, the well-formedness check owns it. Any
            // other pair of operands stays declined, and so does an
            // answer that still holds a placeholder: a defaulted `auto
            // operator<=>` whose category is not deduced yet is no type
            // (a `static_assert` folded before the deduction would commit
            // it); the pin answers it later.
            if (comparison) break;
            if (!binary) return nullptr;
            NodePtr lt = infer_type(*expr.children[0], st, scope, registry);
            NodePtr rt = lt ? infer_type(*expr.children[1], st, scope, registry)
                            : nullptr;
            // One type: the same reference form, the same cv set (a
            // repeated `const` — `const remove_reference_t<const S&>&`
            // reduces to `const const S&` — is one `const`) and the same
            // core.
            struct Shape { const Node* core; int ref; bool c, v; };
            auto shape = [](const Node* t) {
                Shape s{t, 0, false, false};
                if (s.core && s.core->kind == NodeKind::ReferenceType
                    && !s.core->children.empty()) {
                    s.ref = s.core->punct_id == PunctuatorId::LogicalAnd ? 2 : 1;
                    s.core = s.core->children[0].get();
                }
                while (s.core && s.core->kind == NodeKind::QualifiedType
                       && !s.core->children.empty()) {
                    if (s.core->keyword_id == KeywordId::Const) s.c = true;
                    else if (s.core->keyword_id == KeywordId::Volatile) s.v = true;
                    else return Shape{nullptr, 0, false, false};
                    s.core = s.core->children[0].get();
                }
                return s;
            };
            if (!lt || !rt) return nullptr;
            const Shape ls = shape(lt.get()), rs = shape(rt.get());
            if (!ls.core || !rs.core) return nullptr;
            const bool one_type = ls.ref == rs.ref && ls.c == rs.c
                && ls.v == rs.v && types_equal(*ls.core, *rs.core);
            // A CLASS: an enumeration operand has a built-in `<=>`
            // candidate the written-name selection does not weigh (with
            // `operator<=>(T, E7) requires …` beside scoped `E7`, the
            // built-in wins, [over.match.best]/2.4).
            const auto is_class = [](const Declaration* c) {
                return c && c->ast_node
                    && c->ast_node->kind == NodeKind::ClassDecl;
            };
            const Declaration* lc = class_decl_for_type(*lt, st, scope, registry);
            const Declaration* rcls = class_decl_for_type(*rt, st, scope, registry);
            if (one_type ? !is_class(lc) || lc != rcls : !is_class(lc) && !is_class(rcls)) return nullptr;
            // `s <=> 1`, `s <=> "x"`: the built-in candidates are no better where the class converts to
            // no operand of theirs ([over.match.oper]/3.3).
            if (is_class(lc) != is_class(rcls)
                && !class_provably_converts_to_no_operand_with(is_class(lc) ? *lc : *rcls, is_class(lc) ? *rs.core : *ls.core,
                                                               st, scope)) return nullptr;
            std::function<bool(const Node&)> placeholder = [&](const Node& n) {
                if (n.kind == NodeKind::BuiltinType
                    && n.keyword_id == KeywordId::Auto) {
                    return true;
                }
                if (n.kind == NodeKind::DecltypeExpr) return true;
                for (const auto& c : n.children)
                    if (c && placeholder(*c)) return true;
                return false;
            };
            NodePtr ans = unevaluated_member_operator_type(
                expr, st, scope, registry, /*comparison=*/true);
            // A defaulted friend of a class template instance returns the
            // `decltype` of its members' comparisons.
            // `common_comparison_category_t<decltype(…), …>` of a defaulted one of a plain class too.
            const auto name_decltypes = [&](auto& self, NodePtr& n) -> void {
                if (n->kind != NodeKind::DecltypeExpr) {
                    for (auto& c : n->children)
                        if (c) self(self, c);
                } else if (NodePtr type = infer_decltype_type(*n, st, scope, registry)) {
                    n = std::move(type);
                }
            };
            if (ans) name_decltypes(name_decltypes, ans);
            if (ans && placeholder(*ans)) ans = nullptr;
            if (one_type) return ans;
            // #3037 — operands of two class types (`W<B>` and `W<D>`, two
            // durations): the reversed candidates are those of `y <=> x`,
            // no longer the written ones swapped, so the selection is
            // among both sets ([over.match.oper]/3.4.3). The written-name
            // selection of each order answers it where the other order
            // cannot change the type:
            //   - both orders select, with ONE type: whichever is best
            //     ([over.match.best]/2.1 or the /2.8 tie-break), the
            //     expression has that type — `0 <=> (y <=> x)` of a
            //     comparison category is that category ([cmp.categories]);
            //     a reversed result of any other type stays declined;
            //   - one order selects and the other order's set PROVABLY
            //     holds no viable candidate (`operator_order_provably_
            //     unviable`: the resolver's own lookup, argument ranking
            //     and, for a non-member template, deduction): that
            //     selection.
            // Anything else — two different types, an order nothing
            // types — stays declined, as before. Like the one-type arm,
            // an ambiguity is typed (the permissive direction; the
            // requirement's well-formedness check owns it).
            Node swapped;
            swapped.kind = NodeKind::BinaryOp;
            swapped.punct_id = PunctuatorId::Spaceship;
            swapped.start_loc = expr.start_loc;
            swapped.end_loc = expr.end_loc;
            swapped.tu_index = expr.tu_index;
            swapped.children.push_back(deep_copy(*expr.children[1]));
            swapped.children.push_back(deep_copy(*expr.children[0]));
            NodePtr rev = unevaluated_member_operator_type(
                swapped, st, scope, registry, /*comparison=*/true);
            if (rev && placeholder(*rev)) rev = nullptr;
            const auto category_of = [&](const Node& t) -> bool {
                const Declaration* c = class_decl_for_type(t, st, scope, registry);
                if (!c) return false;
                for (std::string_view cat : {std::string_view("strong_ordering"),
                                             std::string_view("weak_ordering"),
                                             std::string_view("partial_ordering")}) {
                    LookupRequest req;
                    req.path = {std::string_view("std"), cat};
                    req.from_scope = &st.root();
                    req.kind = LookupKind::Ordinary;
                    for (const Declaration* d : lookup(st, req).candidates)
                        if (d == c) return true;
                }
                return false;
            };
            const auto same_answer = [&](const Node& a, const Node& b) {
                if (types_equal(a, b)) return true;
                const Declaration* ca = class_decl_for_type(a, st, scope, registry);
                return ca && a.kind != NodeKind::ReferenceType
                    && b.kind != NodeKind::ReferenceType
                    && a.kind != NodeKind::QualifiedType
                    && b.kind != NodeKind::QualifiedType
                    && ca == class_decl_for_type(b, st, scope, registry);
            };
            const auto none_viable = [&](const Node& a, const Node& b) {
                return operator_order_provably_unviable(
                    st, {&a, &b}, scope, "operator<=>", registry);
            };
            if (ans && rev) {
                return same_answer(*ans, *rev) && category_of(*rev) ? std::move(ans)
                                                                    : nullptr;
            }
            if (ans) {
                return none_viable(*expr.children[1], *expr.children[0])
                    ? std::move(ans) : nullptr;
            }
            if (rev && category_of(*rev)
                && none_viable(*expr.children[0], *expr.children[1])) {
                return rev;
            }
            return nullptr;
        }
        default:
            if (comparison) return nullptr;
            break;
        }
    }
    const std::string_view name = subscript
        ? std::string_view("operator[]")
        : comma ? std::string_view("operator,") : op_name_for_punct(expr.punct_id);
    if (name.empty()) return nullptr;
    KnownOperands operands_of_this(expr);
    // Only a CLASS left operand has a member `operator@`; a fundamental
    // or pointer one (seen through references and cv) is the built-in
    // arms' below, untouched — or, for a #2869 comparison (whose right
    // operand may be the class), the non-member half alone.
    bool left_has_members = true;
    {
        NodePtr lt = infer_type(*expr.children[0], st, scope, registry);
        const Node* l = lt.get();
        while (l && (l->kind == NodeKind::ReferenceType
                     || l->kind == NodeKind::QualifiedType)) {
            l = l->children.empty() ? nullptr : l->children[0].get();
        }
        if (!l) return nullptr;
        if (l->kind == NodeKind::BuiltinType
            || l->kind == NodeKind::PointerType
            || l->kind == NodeKind::ArrayType) {
            // `n + x` of a class `x` has the non-member candidates.
            const NodePtr rt = binary && !comparison && expr.punct_id != PunctuatorId::Assign
                ? infer_type(*expr.children[1], st, scope, registry) : nullptr;
            const Declaration* const right =
                rt ? class_decl_for_type(*rt, st, scope, registry) : nullptr;
            if (!comparison && (!right || !right->ast_node
                                || right->ast_node->kind != NodeKind::ClassDecl)) return nullptr;
            left_has_members = false;
        }
        // #2935 / #2839 — `a = b` over a class whose OWN lookup set of
        // `operator=` holds no declaration: every class declares its
        // copy and move assignment ([class.copy.assign]/2, /4), so the
        // implicit pair hides each base `operator=` and is the whole
        // candidate set ([class.member.lookup]/4). The member call
        // below would walk on into the bases (`decltype(d = d2)` read a
        // base `template<class T> long operator=(const T&)`'s `long`).
        // Declined: the implicit-assignment arm (`select_implicit_
        // assignment`) answers `X&` where it can prove the pick, and an
        // unproven one stays untyped rather than typed as a hidden base's.
        if (binary && expr.punct_id == PunctuatorId::Assign) {
            const Declaration* cls = class_decl_for_type(*lt, st, scope, registry);
            if (cls && cls->introduced_scope
                && cls->introduced_scope->kind == ScopeKind::Class) {
                std::vector<Declaration*> own;
                class_own_member_set(cls->introduced_scope, name, own);
                bool declared = false;
                for (const Declaration* d : own)
                    if (d && d->kind == DeclKind::Function) declared = true;
                if (!declared) return nullptr;
            }
        }
    }
    // No operand of class type and an ENUMERATION one: the non-member
    // ranking below sees every `operator@` as a call would, converting
    // constructors included, where [over.match.oper]/3.2 admits only a
    // function taking the enumeration. When no user candidate can apply
    // the expression is the built-in operator, answered by the arms
    // below.
    if ((unary || binary)
        && enum_operator_reading(
               st, expr,
               binary ? std::vector<const Node*>{expr.children[0].get(),
                                                 expr.children[1].get()}
                      : std::vector<const Node*>{expr.children[0].get()},
               scope, name, registry) == EnumOperatorReading::Builtin) {
        return nullptr;
    }
    // The non-member half of the candidate set ([over.match.oper]/3.2):
    // unqualified lookup of `operator@` in the context of the
    // expression (class members dropped, exactly as resolve_operator
    // drops them) and ADL over the operands' associated entities. An
    // operand nothing types declines.
    bool non_member = false;
    bool members_hide = false;   // the class around has an `operator@` of its own
    {
        LookupRequest req;
        req.path.push_back(name);
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        for (const Declaration* d : res.candidates) {
            if (subscript) break;   // [over.sub]/1: members only
            if (d && !(d->owning_scope
                       && d->owning_scope->kind == ScopeKind::Class)) {
                non_member = true;
                break;
            }
            members_hide = d != nullptr;
        }
        std::vector<const Node*> args;
        for (const auto& c : expr.children) {
            const NodePtr type = infer_type(*c, st, scope, registry);
            // Which one takes a `T` is a question for each instance.
            if (!type || tree_has_dependent_name_ref(*type)) return nullptr;
            args.push_back(c.get());
        }
        if (!non_member && !subscript) {
            AdlAssociated assoc =
                associated_entities(args, st, scope, registry);
            non_member = !adl_lookup_functions(name, assoc.namespaces,
                                               assoc.classes, scope).empty();
        }
    }
    // The member half: `a @ b` is `(a).operator@(b)`, `@a` is
    // `(a).operator@()`, and `a@` (postfix `++` / `--`) is
    // `(a).operator@(0)` ([over.match.oper]/2 table, [over.inc]/1) —
    // answered as that member call, by the one member ranker. A left
    // operand of non-class type has no member and answers null.
    const Node& obj = *expr.children[0];
    auto mname = std::make_unique<Node>();
    mname->kind = NodeKind::NameRef;
    mname->text = name;
    mname->start_loc = obj.start_loc;
    mname->end_loc = obj.end_loc;
    auto access = std::make_unique<Node>();
    access->kind = NodeKind::MemberAccess;
    access->punct_id = PunctuatorId::Dot;
    access->start_loc = obj.start_loc;
    access->end_loc = obj.end_loc;
    access->children.push_back(deep_copy(obj));
    access->children.push_back(std::move(mname));
    auto arglist = std::make_unique<Node>();
    arglist->kind = NodeKind::ArgList;
    arglist->start_loc = expr.start_loc;
    arglist->end_loc = expr.end_loc;
    if (subscript) {
        for (std::size_t i = 1; i < expr.children.size(); ++i) {
            arglist->children.push_back(deep_copy(*expr.children[i]));
        }
    } else if (binary) {
        arglist->children.push_back(deep_copy(*expr.children[1]));
    } else if (postfix) {
        auto zero = std::make_unique<Node>();
        zero->kind = NodeKind::IntegerLit;
        zero->text = "0";
        zero->int_value = 0;
        zero->start_loc = expr.start_loc;
        zero->end_loc = expr.end_loc;
        arglist->children.push_back(std::move(zero));
    }
    NodePtr free_args = deep_copy(*arglist);
    operands_of_this.add_copy(*access->children[0], obj);
    if (!postfix)
        for (std::size_t i = 0; i < arglist->children.size() && i + 1 < expr.children.size(); ++i) {
            operands_of_this.add_copy(*arglist->children[i], *expr.children[i + 1]);
            operands_of_this.add_copy(*free_args->children[i], *expr.children[i + 1]);
        }
    Node member_call;
    member_call.kind = NodeKind::CallExpr;
    member_call.start_loc = expr.start_loc;
    member_call.end_loc = expr.end_loc;
    member_call.children.push_back(std::move(access));
    member_call.children.push_back(std::move(arglist));
    UnevaluatedOperandScope unevaluated(scope);
    NodePtr member_answer;
    if (left_has_members) {
        const Node* saved_op_call = t_operator_member_call;
        t_operator_member_call = member_call.children[1].get();
        member_answer = infer_type(member_call, st, scope, registry);
        t_operator_member_call = saved_op_call;
    }
    if (!non_member) return member_answer;
    // A set with BOTH halves is compared whole (`choose_operator`). One
    // whose non-member half is provably not viable for these
    // operands (`operator_candidates`, the resolver's own lookup and
    // ranking) is the member half alone, and the other way round.
    std::vector<const Node*> operands;
    for (const auto& c : expr.children) operands.push_back(c.get());
    if (postfix) operands.push_back(free_args->children[0].get());   // `0`
    const OperatorCandidates both = operator_candidates(st, operands, scope, name, registry, &expr);
    // Every function is declared after the expression.
    if (!member_answer && both.complete && !both.any()) return nullptr;
    if (left_has_members) {
        if (member_answer && operator_non_members_provably_unviable(st, both, operands, scope, registry))
            return member_answer;
        if (member_answer || !both.complete || both.any_member_viable) {
            const OperatorChoice choice = choose_operator(expr, st, scope);
            if (!choice.function || choice.rewritten) return nullptr;
            if (choice.member) return member_answer;
        }
    }
    // The non-member half alone: `a @ b` is `operator@(a, b)`, `@a`
    // `operator@(a)`, `a@` `operator@(a, 0)` — ranked by the one
    // unevaluated call ranker over the set `resolve_callee` collects
    // for that call (lookup here plus the ADL merge, #2031).
    free_args->children.insert(free_args->children.begin(),
                               deep_copy(obj));
    operands_of_this.add_copy(*free_args->children[0], obj);
    Node callee;
    callee.kind = NodeKind::NameRef;
    callee.text = name;
    callee.start_loc = expr.start_loc;
    callee.end_loc = expr.end_loc;
    UnevaluatedPick up = members_hide
        ? pick_unevaluated_operator(st, name, const_cast<Scope*>(scope), *free_args)
        : pick_unevaluated_call(st, callee, const_cast<Scope*>(scope), *free_args);
    if (up.owned_return) return std::move(up.owned_return);
    return up.return_type ? deep_copy(*up.return_type) : nullptr;
}

namespace deduce_internal {
namespace {

// w118 r6 — the function's parameter list as written (a template's
// wrapped declaration), or null.
const Node* operator_param_list(const Declaration& d) {
    const Node* fn = d.ast_node;
    if (fn && fn->kind == NodeKind::TemplateDecl) {
        fn = template_wrapped_decl(*fn);
    }
    if (!fn || (fn->kind != NodeKind::FuncDef
                && fn->kind != NodeKind::FuncDecl)) {
        return nullptr;
    }
    for (const auto& c : fn->children) {
        if (c && c->kind == NodeKind::ParamList) return c.get();
    }
    return nullptr;
}

// w118 r6 — can the operator function `d` take `n` arguments? An
// operator function has no default arguments ([over.oper]/8), so its
// arity is its parameter count; a pack, a `...` or a list nothing can
// read answers "may" (it stays a candidate).
bool operator_may_take(const Declaration& d, std::size_t n) {
    const Node* pl = operator_param_list(d);
    if (!pl) return true;
    std::size_t params = 0;
    for (const auto& c : pl->children) {
        if (!c) return true;
        if (c->kind == NodeKind::VariadicEllipsis) return true;
        if (c->kind != NodeKind::ParamDecl) continue;
        if (c->is_pack) return true;
        ++params;
    }
    return params == n;
}

// w118 r7 — does ANY non-member operator function `op` that may take
// `n` arguments exist anywhere in the TU? A non-member is every
// Declaration whose owning scope is not a class: a namespace-scope or
// block-scope function, a function template, and a friend (a friend is
// filed in its enclosing namespace scope, the hidden ones too — they
// stay in `all_decls` after `by_name` drops them). This over-
// approximates BOTH halves of the non-member candidate set of
// [over.match.oper]/3.2 — unqualified lookup at the definition and ADL
// — for a caller that has no scope to look either up from: "no" here
// PROVES the set empty. Memoised per table and name; declarations only
// append, so the scan resumes where it stopped.
bool tu_declares_nonmember_operator(const SymbolTable& st,
                                    std::string_view op, std::size_t n) {
    std::vector<NonmemberOperatorMemo>& memos = nonmember_operator_memos();
    const auto& decls = st.all_decls();
    NonmemberOperatorMemo* m = nullptr;
    for (NonmemberOperatorMemo& e : memos) {
        if (e.st == &st && e.n == n && e.op == op) { m = &e; break; }
    }
    if (!m) {
        memos.push_back(NonmemberOperatorMemo{&st, std::string(op), n, 0, false});
        m = &memos.back();
    }
    if (m->scanned > decls.size()) { m->scanned = 0; m->found = false; }
    for (; !m->found && m->scanned < decls.size(); ++m->scanned) {
        const Declaration* d = decls[m->scanned].get();
        if (!d || d->name != op || d->kind != DeclKind::Function) continue;
        if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class) {
            continue;
        }
        if (operator_may_take(*d, n)) m->found = true;
    }
    return m->found;
}

// #2869 — the arity key `tu_declares_non_bool_operator` files its memo
// entries under: no operator function takes this many arguments.
constexpr std::size_t kNonBoolOperatorQuery = static_cast<std::size_t>(-1);

// #2869 — does ANY function named `op` declared in the TU (a member or a
// non-member, a template, a friend — hidden ones included) have a declared
// return type that is not provably `bool` (`operator_returns_bool`)? False
// PROVES that every user candidate of an `x @ y` spelled with `op` yields
// a `bool`, whichever is selected. Same memo and resumption as above.
bool tu_declares_non_bool_operator(const SymbolTable& st,
                                   std::string_view op) {
    std::vector<NonmemberOperatorMemo>& memos = nonmember_operator_memos();
    const auto& decls = st.all_decls();
    NonmemberOperatorMemo* m = nullptr;
    for (NonmemberOperatorMemo& e : memos) {
        if (e.st == &st && e.n == kNonBoolOperatorQuery && e.op == op) {
            m = &e;
            break;
        }
    }
    if (!m) {
        memos.push_back(NonmemberOperatorMemo{
            &st, std::string(op), kNonBoolOperatorQuery, 0, false});
        m = &memos.back();
    }
    if (m->scanned > decls.size()) { m->scanned = 0; m->found = false; }
    for (; !m->found && m->scanned < decls.size(); ++m->scanned) {
        const Declaration* d = decls[m->scanned].get();
        if (!d || d->name != op || d->kind != DeclKind::Function) continue;
        if (!operator_returns_bool(*d)) m->found = true;
    }
    return m->found;
}

}  // namespace
}  // namespace deduce_internal

// #2509 — see deduce.h.
bool tu_may_declare_nonmember_operator(const SymbolTable& st,
                                       std::string_view op, std::size_t n) {
    return tu_declares_nonmember_operator(st, op, n);
}

namespace deduce_internal {

// `type`, an operand's, with the name under its reference and cv replaced until it finds a class:
// `ar<X>::type` is `It&` for an `It` nested in an instance, `using B = ar<X>::type;` too, and
// `ar<B&>::type` is `B&`. Left as it is when there is no class.
void read_to_class(NodePtr& type, SymbolTable& st, const InstanceRegistry* registry) {
    for (int step = 0; step < 8; ++step) {
        NodePtr* leaf = &type;
        while (*leaf && ((*leaf)->kind == NodeKind::ReferenceType || (*leaf)->kind == NodeKind::QualifiedType)) {
            if ((*leaf)->children.empty()) return;
            leaf = &(*leaf)->children[0];
        }
        const Node* path = leaf->get();
        if (!path || (path->kind != NodeKind::NameRef && path->kind != NodeKind::QualifiedName)) return;
        if (const Declaration* cls = resolve_class_decl_for_type(path, st, nullptr, registry)) {
            // `Pl::It` made by a substitution: `It` is not bound.
            if (path->kind == NodeKind::QualifiedName && !path->resolved_decl && path->children.size() == 2
                && path->children[0] && path->children[0]->kind == NodeKind::NameRef)
                (*leaf)->resolved_decl = const_cast<Declaration*>(cls);
            return;
        }
        for (int hop = 0; path && path->kind == NodeKind::NameRef && hop < 16; ++hop)
            path = path->resolved_decl && path->resolved_decl->ast_node
                ? ast_helpers::alias_target_of(*path->resolved_decl->ast_node) : nullptr;
        NodePtr next = path && path->kind == NodeKind::QualifiedName
            ? member_alias_type_as_written(*path, st) : nullptr;
        if (!next) return;
        *leaf = std::move(next);
    }
}

}  // namespace deduce_internal

// w118 r6 (#2136) — see deduce.h.
NodePtr selected_operator_return_type(const Node& expr, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry) {
    const Scope* sc = scope ? scope
        : (t_unevaluated_operand ? t_unevaluated_operand->scope() : nullptr);
    if (sc) return unevaluated_member_operator_type(expr, st, sc, registry);
    // No scope (the scope-less key hook, a decltype typed before its
    // scope is known): the unqualified half of [over.match.oper]/3.2
    // cannot be looked up, so the set is not known and nothing is
    // ranked. ONE case is still a selection without a ranking — the
    // one `infer_type`'s #729 arm answers by name: a unary `*` whose
    // class declares exactly ONE `operator*`, a non-template taking no
    // argument with no ref-qualifier (viable for every object category
    // and the only member candidate), and for which the non-member
    // candidate set is PROVABLY empty: no non-member `operator*` taking
    // one argument is declared anywhere in the TU (w118 r7 — ADL alone
    // is not the set: ordinary unqualified lookup at the definition
    // finds a global `int& operator*(A::X&)` ADL over `A::X` never
    // reaches, and it may be the better candidate).
    if (expr.resolved_decl || expr.kind != NodeKind::UnaryOp
        || expr.punct_id != PunctuatorId::Star
        || expr.children.size() != 1 || !expr.children[0]) {
        return nullptr;
    }
    if (tu_declares_nonmember_operator(st, "operator*", 1)) return nullptr;
    NodePtr t = infer_operand_type(*expr.children[0], st, nullptr, registry);
    if (!t) return nullptr;
    reduce_inferred_alias_ids(t, st);
    read_to_class(t, st, registry);
    const Node* d = t.get();
    while (d && (d->kind == NodeKind::ReferenceType
                 || d->kind == NodeKind::QualifiedType)) {
        d = d->children.empty() ? nullptr : d->children[0].get();
    }
    if (!d || (d->kind != NodeKind::NameRef
               && d->kind != NodeKind::QualifiedName
               && d->kind != NodeKind::TemplateId)) {
        return nullptr;
    }
    const Declaration* cd =
        resolve_class_decl_for_type(d, st, nullptr, registry);
    const Scope* cs = cd ? class_scope_of(*cd) : nullptr;
    if (!cs) return nullptr;
    const auto* hit = cs->find_direct(std::string_view("operator*"));
    if (!hit) return nullptr;
    const Declaration* only = nullptr;
    for (const Declaration* m : *hit) {
        if (!m || m->kind != DeclKind::Function) continue;
        if (only && only->ast_node == m->ast_node) continue;
        if (only) return nullptr;            // overloaded: not ranked here
        only = m;
    }
    if (!only || only->is_template || !only->ast_node
        || only->ast_node->punct_id == PunctuatorId::Amp
        || only->ast_node->punct_id == PunctuatorId::LogicalAnd
        || !operator_may_take(*only, 0)) {
        return nullptr;
    }
    {
        std::vector<const Node*> args{expr.children[0].get()};
        AdlAssociated assoc = associated_entities(args, st, nullptr, registry);
        for (const Declaration* f : adl_lookup_functions(
                 "operator*", assoc.namespaces, assoc.classes, scope)) {
            if (f && operator_may_take(*f, 1)) return nullptr;
        }
    }
    return member_return_type(*cs, "operator*");
}

// #1685 — the TYPE side of [over.match.oper]/3's built-in candidates
// for a CLASS operand: replace `t` (a class type) by the scalar type its
// conversion function yields. The RULE is `builtin_operand_conversion::
// pick` — the one implementation the IR's #619 funnel
// (`pick_builtin_operand_conversion`) runs too; this supplies the AST
// representation of a target only: the conversion function's declared
// target with cv peeled (a REFERENCE to a scalar yields an lvalue of
// that scalar, so its target is the referent — #3017, as the IR's
// `builtin_operand_target`) and every alias chased
// (`peel_alias_by_name`, looked up from the class's own scope — the
// scope the conversion function was declared in), accepted when it
// bottoms out in a non-void builtin, a pointer or an ENUMERATION (what
// the IR's `is_scalar_kind` holds after lowering). Identity is the one
// conversion-name speller (`spell_conversion_target`) over that peeled
// target. Declines (leaves `t` alone) on no / an ambiguous pick.
static const Node* builtin_scalar_target(const Node* ty, SymbolTable& st,
                                         const Scope* scope,
                                         const InstanceRegistry* registry) {
    for (int i = 0; ty && i < 16; ++i) {
        // cv is not part of the IR type; a REFERENCE is not a scalar
        // there (`is_scalar_kind`), so it is not one here either. A
        // conversion function's reference target is peeled by its
        // caller (`builtin_operand_class_conversion`, #3017).
        if (ty->kind == NodeKind::QualifiedType && !ty->children.empty()) {
            ty = ty->children[0].get();
            continue;
        }
        if (ty->kind == NodeKind::PointerType) return ty;
        if (ty->kind == NodeKind::BuiltinType) {
            return ty->keyword_id == KeywordId::Void ? nullptr : ty;
        }
        if (ty->kind != NodeKind::NameRef
            && ty->kind != NodeKind::QualifiedName) {
            return nullptr;
        }
        const Declaration* d = ty->resolved_decl;
        if (!d && ty->kind == NodeKind::QualifiedName
            && !ty->children.empty() && ty->children.back()) {
            d = ty->children.back()->resolved_decl;
        }
        if (!d && ty->kind == NodeKind::NameRef) {
            d = lookup_single_decl(ty->text, st, scope, ty);
        }
        if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
            return ty;
        }
        const Node* u = peel_alias_by_name(ty, st, scope, registry);
        if (!u || u == ty) return nullptr;
        ty = u;
    }
    return nullptr;
}

// H5 r1 / #2509 — [over.match.conv]/1: the conversion functions of `cls`
// AND its bases that lookup finds — a nearer class's function of the same
// name (the same conversion-type-id) hides a base's — each with the scope
// its target type is looked up in. The IR side's
// `pick_builtin_operand_conversion` walks the same hierarchy
// (`conversion_functions_in_hierarchy` there), so `d <=> 4` with
// `B::operator int` on `D : B` has a type here too (#1841). Returns false
// when the walk cannot be complete (a base that does not resolve, or a
// cycle guard reached): the list is then a lower bound only.
static bool conversion_functions_in_hierarchy(
        const Declaration* cls, SymbolTable& st,
        std::vector<std::pair<const Declaration*, const Scope*>>& out) {
    bool complete = true;
    std::vector<const Declaration*> tier{cls};
    std::vector<const Declaration*> visited{cls};
    std::vector<std::string_view> seen_names;
    int guard = 0;
    for (; !tier.empty() && guard < 16; ++guard) {
        std::vector<const Declaration*> next;
        std::vector<std::string_view> tier_names;
        for (const Declaration* c : tier) {
            const Scope* s = c ? c->introduced_scope : nullptr;
            // A template (a base the scope builder answers with the
            // PRIMARY, CB-211) has a template-parameter scope, not its
            // instance's members: the list cannot be complete.
            if (!s || c->is_template) { complete = false; continue; }
            for (const auto& [name, decls] : s->by_name) {
                if (name.substr(0, 9) != "operator ") continue;
                if (name.substr(9, 3) == "new" || name.substr(9, 6) == "delete")
                    continue;
                if (std::find(seen_names.begin(), seen_names.end(), name)
                    != seen_names.end()) {
                    continue;
                }
                tier_names.push_back(name);
                for (const Declaration* d : decls) {
                    if (d && d->kind == DeclKind::Function && d->ast_node && !conversion_refused(*d, st)) {
                        out.emplace_back(d, s);
                    }
                }
            }
            for (const Declaration* b : c->bases) {
                if (!b) { complete = false; continue; }
                if (std::find(visited.begin(), visited.end(), b)
                              != visited.end()) {
                    continue;
                }
                visited.push_back(b);
                next.push_back(b);
            }
        }
        for (std::string_view nm : tier_names) seen_names.push_back(nm);
        tier = std::move(next);
    }
    if (!tier.empty()) complete = false;
    return complete;
}

void builtin_operand_class_conversion(
        NodePtr& t, const Node* other, SymbolTable& st, const Scope* scope,
        const InstanceRegistry* registry, const Node& loc_src) {
    if (!t) return;
    if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::TemplateId) {
        return;
    }
    const Declaration* cls =
        resolve_class_decl_for_type(t.get(), st, scope, registry);
    if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope) return;
    const Scope* cs = cls->introduced_scope;
    std::vector<const Declaration*> cands;
    // H5 r1 — [over.match.conv]/1: the conversion functions of the class
    // AND its bases (`conversion_functions_in_hierarchy`).
    std::vector<std::pair<const Declaration*, const Scope*>> cand_scope;
    (void)conversion_functions_in_hierarchy(cls, st, cand_scope);
    for (const auto& cs_pair : cand_scope) cands.push_back(cs_pair.first);
    auto scope_of = [&](const Declaration* d) -> const Scope* {
        for (const auto& [cd, s] : cand_scope) {
            if (cd == d) return s;
        }
        return cs;
    };
    auto target_of = [&](const Declaration* d) -> const Node* {
        for (const auto& c : d->ast_node->children) {
            if (c && c->kind == NodeKind::OperatorName) {
                const Node* tgt = conv_target_of_operator_name(*c);
                // #3017 — `operator const int&()`: the built-in operand
                // is an lvalue of the referent ([over.match.oper]/7).
                if (const Node* p = ast_helpers::peel_cv(tgt);
                    p && p->kind == NodeKind::ReferenceType
                    && !p->children.empty()) {
                    tgt = p->children[0].get();
                }
                return tgt ? builtin_scalar_target(tgt, st, scope_of(d),
                                                   registry)
                           : nullptr;
            }
        }
        return nullptr;
    };
    auto same = [](const Node* a, const Node* b) {
        std::string sa, sb;
        return spell_conversion_target(*a, sa)
            && spell_conversion_target(*b, sb) && sa == sb;
    };
    const Node* other_t =
        other ? builtin_scalar_target(other, st, scope, registry) : nullptr;
    auto p = builtin_operand_conversion::pick<const Node*,
                                              const Declaration*>(
        cands, other_t,
        builtin_operand_conversion::allows_explicit(/*contextual=*/false),
        target_of, [](const Declaration* d) { return d->is_explicit; },
        same);
    if (!p.target) return;
    t = deep_copy(*p.target);
    // The converted operand is an operand like any other: the same
    // promotion ([conv.prom]/3 — an unscoped-enumeration target) and
    // alias / cv peel the arithmetic ladder ran on the originals.
    promote_unscoped_enum_operand(t, loc_src, loc_src, st.target_info());
    peel_arith_operand_type(t, loc_src, st.target_info());
    reduce_arith_operand_aliases(t, st, loc_src);
}

// See deduce.h.
const Scope* scope_of_named_variable(const Node& e) {
    if (e.kind == NodeKind::NameRef && e.resolved_decl && e.resolved_decl->kind == DeclKind::Variable)
        return e.resolved_decl->owning_scope;
    for (const NodePtr& c : e.children)
        if (const Scope* const s = c ? scope_of_named_variable(*c) : nullptr) return s;
    return nullptr;
}

// #2764 — `converted_for_built_in_operator` where one of the types `types` of the operands is a class. Without a
// `scope` (the declared type `decltype(-t)` of a function) the operator is looked up where `t` is declared.
bool class_operands_converted(const Node& expr, const std::vector<NodePtr*>& types, SymbolTable& st,
                              const Scope* scope, const InstanceRegistry* registry) {
    const Scope* at = scope ? scope : scope_of_named_variable(expr);
    if (!at && t_unevaluated_operand) at = t_unevaluated_operand->scope();
    return at && !expr.resolved_decl && std::any_of(types.begin(), types.end(), [&](const NodePtr* t) {
        const Node* const core = *t ? strip_wrappers_and_aliases(t->get(), st, scope, registry) : nullptr;
        if (!core || (core->kind != NodeKind::NameRef && core->kind != NodeKind::QualifiedName
                      && core->kind != NodeKind::TemplateId)) return false;
        const Declaration* const cls = resolve_class_decl_for_type(core, st, scope, registry);
        return cls && cls->kind == DeclKind::Type && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl;
    }) && converted_for_built_in_operator(expr, types, st, at);
}

// [over.match.oper]/1 — is `t` provably no class and no enumeration, so
// that an operand of it takes the built-in operator? One-sided: a type that
// is not known answers false.
bool type_takes_no_user_operator(const Node* t) {
    for (int hops = 0; t && hops < 32; ++hops) {
        if (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        if (const Node* const aliased = canonical::peel_alias_target(*t)) {
            t = aliased;
            continue;
        }
        return t->kind == NodeKind::BuiltinType || t->kind == NodeKind::PointerType
            || t->kind == NodeKind::ArrayType || t->kind == NodeKind::FunctionType
            || t->kind == NodeKind::MemberPointerType;
    }
    return false;
}

// L7 (#1776) — does the class an operand of type `t` names declare a
// unary member `operator&` (no parameter, [over.oper.unary]) directly in
// its own scope? One-sided: a non-class or unresolvable type, an
// inherited or a non-member `operator&` answer false (the built-in
// reading stays, as before).
bool class_declares_unary_member_amp(const Node* t, SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry) {
    const Declaration* cls =
        resolve_class_decl_for_type(t, st, scope, registry);
    if (!cls || !cls->introduced_scope) return false;
    auto it = cls->introduced_scope->by_name.find("operator&");
    if (it == cls->introduced_scope->by_name.end()) return false;
    for (const Declaration* d : it->second) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) continue;
        const Node& fn = *d->ast_node;
        if ((fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl)
            || fn.children.size() < 3 || !fn.children[2]
            || fn.children[2]->kind != NodeKind::ParamList) {
            continue;
        }
        bool has_param = false;
        for (const auto& c : fn.children[2]->children) {
            if (c && c->kind == NodeKind::ParamDecl) {
                has_param = true;
                break;
            }
        }
        if (!has_param) return true;
    }
    return false;
}

// #2509 — the ONE answer to "what is `!x`?" ([expr.unary.op]/9: the
// built-in `!` contextually converts its operand to `bool`; [over.match.
// oper]/1: a user `operator!` is a candidate only for a class or
// enumeration operand). Asked by infer_type (`Builtin` => the type is
// `bool`) and by the expression-SFINAE oracle (`IllFormed` => a
// substitution failure); a user `operator!` the resolver already pinned on
// the node is answered by its return type before either asks.
//   - an arithmetic (incl. `bool`, `__int128`, floating), pointer, pointer
//     to member, array or function operand: Builtin (no user operator can
//     take one);
//   - a class or enumeration operand: whether a user `operator!` could be a
//     candidate is asked of the operator resolution's OWN candidate
//     assembly (overload.h `operator_candidates`: members, unqualified
//     lookup and ADL — associated namespaces of bases and template
//     arguments, hidden friends of associated classes — each kept unless
//     the resolver's argument ranking proves it non-viable). Any such
//     candidate, or a set that cannot be known here, is Undecided: an
//     unproven "no user operator" must never yield IllFormed (that prunes
//     a viable candidate) or Builtin (that answers the wrong type);
//   - with provably no candidate: an UNSCOPED enumeration is Builtin, a
//     SCOPED one IllFormed ([conv.bool]: no contextual conversion). A
//     class: IllFormed when no conversion function of it or a base
//     (hidden ones included) could be a candidate, otherwise
//     BuiltinIfWellFormed — no [over.match.best] model (the class arm's
//     own comment says why).
// A class (or a base of it) whose body still holds an `operator` name the
// parser did not fold into a member declaration: its member set is not
// known (`int operator!(this const S&)`, C++23, is one today, #2531; a
// constrained conversion function was another until #2530 folded it).
bool class_has_unfolded_operator_member(const Declaration* cls) {
    std::vector<const Declaration*> todo{cls};
    std::vector<const Declaration*> seen;
    while (!todo.empty() && seen.size() < 64) {
        const Declaration* c = todo.back();
        todo.pop_back();
        if (!c || std::find(seen.begin(), seen.end(), c) != seen.end())
            continue;
        seen.push_back(c);
        if (c->ast_node)
            for (const auto& body : c->ast_node->children)
                if (body && body->kind == NodeKind::ClassBody)
                    for (const auto& m : body->children)
                        if (m && m->kind == NodeKind::OperatorName) return true;
        for (const Declaration* b : c->bases) todo.push_back(b);
    }
    return false;
}

LogicalNotVerdict logical_not_verdict(const Node* t, const Node& operand,
                                      const Node& loc_src, SymbolTable& st,
                                      const Scope* scope,
                                      const InstanceRegistry* registry,
                                      const Node* definition_point) {
    using V = LogicalNotVerdict;
    if (!t) return V::Undecided;
    const target::TargetInfo& ti = st.target_info();
    NodePtr a = deep_copy(*t);
    peel_arith_operand_type(a, loc_src, ti);
    if (a && arith_operand_kind(*a, ti)) return V::Builtin;
    const Node* v = t;
    while (v && (v->kind == NodeKind::ReferenceType
                 || v->kind == NodeKind::QualifiedType)) {
        if (v->children.empty() || !v->children[0]) return V::Undecided;
        v = v->children[0].get();
    }
    if (!v) return V::Undecided;
    // #2509 review 11 — a type NAMED through an alias or typedef
    // (`using EA = E`, `typedef enum {…} Color`, `typename T::K`) is read
    // through the alias, as the -/~/+ leg of the SFINAE oracle does:
    // otherwise the alias's own Declaration answers every kind test.
    if (v->kind == NodeKind::NameRef || v->kind == NodeKind::QualifiedName
        || v->kind == NodeKind::TemplateId) {
        const Node* pv = peel_type_alias_chain(v, st, scope, registry);
        while (pv && (pv->kind == NodeKind::ReferenceType
                      || pv->kind == NodeKind::QualifiedType)
               && !pv->children.empty())
            pv = pv->children[0].get();
        if (pv) v = pv;
    }
    if (v->kind == NodeKind::PointerType
        || v->kind == NodeKind::MemberPointerType
        || v->kind == NodeKind::ArrayType
        || v->kind == NodeKind::FunctionType)
        return V::Builtin;
    if (v->kind == NodeKind::BuiltinType && v->keyword_id == KeywordId::Void)
        return V::IllFormed;
    // A class or an enumeration: the operator resolution's own candidates.
    const OperatorCandidates cands = operator_candidates(
        st, std::vector<const Node*>{&operand}, scope, "operator!", registry,
        definition_point);
    if (!cands.complete || cands.any_viable) return V::Undecided;
    // An enumeration (the type, or the enumerator the operand names).
    const Declaration* ed = v->resolved_decl;
    if (!ed && v->kind == NodeKind::QualifiedName && !v->children.empty()
        && v->children.back())
        ed = v->children.back()->resolved_decl;
    const Node* enum_node =
        ed && ed->ast_node && ed->ast_node->kind == NodeKind::EnumDecl
            ? ed->ast_node.get() : nullptr;
    if (!enum_node && operand.resolved_decl
        && operand.resolved_decl->kind == DeclKind::Enumerator
        && operand.resolved_decl->enum_decl_node
        && operand.resolved_decl->enum_decl_node->kind == NodeKind::EnumDecl)
        enum_node = operand.resolved_decl->enum_decl_node;
    if (enum_node)
        return enum_node->keyword_id == KeywordId::Class
                       || enum_node->keyword_id == KeywordId::Struct
                   ? V::IllFormed : V::Builtin;
    const Declaration* cls = resolve_class_decl_for_type(v, st, scope, registry);
    // A closure that converts to a pointer to function has no declared function for it.
    if (closure_pointer_type(*v, operand, st, scope, registry)) return V::BuiltinIfWellFormed;
    // A CLASS only: an enumeration (or anything else) that reached here
    // through a name this did not read is not decided.
    if (!cls || cls->kind != DeclKind::Type || !cls->introduced_scope
        || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl)
        return V::Undecided;
    // A member the parser left unfolded (C++23 `operator!(this const S&)`
    // is one today, #2531) is a member this cannot see: neither the `operator!`
    // candidates nor the conversion functions are then known.
    if (class_has_unfolded_operator_member(cls)) return V::Undecided;
    // The class arm decides only what follows from the DECLARED conversion
    // functions, never from a model of [over.match.best]: that selection
    // needs the operand's cv and value category (which `t` does not
    // reliably carry — a member of a const object, `this` in a const
    // member, a const alias, a structured binding lose it) and hiding by
    // TYPE (`operator INT()` hides `operator int()`). Reviews 6, 8 and 10
    // of #2509 each found valid code a selection model called ill-formed.
    // So, over EVERY conversion function of the class and its bases —
    // hidden ones included, cv / ref-qualifier / access / deletedness
    // ignored:
    //   IllFormed  no candidate conceivable: no function whose target can
    //              reach `bool` ([over.match.conv]/1: a class target would
    //              need a second user-defined conversion; `void`, a scoped
    //              enumeration convert to nothing; an EXPLICIT function is
    //              a candidate only when it yields `bool`, /1.1 — a
    //              property of its declaration alone);
    //   BuiltinIfWellFormed  otherwise: no user `operator!` can be
    //              selected (above), so the expression IS the built-in —
    //              `bool` if well-formed; the well-formedness is not
    //              decided, and the oracle keeps it. (A narrower "provably
    //              well-formed" answer — one own, public, const, unqualified,
    //              non-deleted candidate — would type and keep exactly the
    //              same: nothing consumes the difference.)
    std::vector<std::pair<const Declaration*, const Scope*>> convs;
    {
        std::vector<const Declaration*> todo{cls};
        std::vector<const Declaration*> seen;
        while (!todo.empty()) {
            const Declaration* c = todo.back();
            todo.pop_back();
            if (!c) return V::Undecided;   // a base that does not resolve
            if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
            if (seen.size() >= 64) return V::Undecided;
            seen.push_back(c);
            const Scope* s = c->introduced_scope;
            // A template base (the PRIMARY, CB-211) has no instance members.
            if (!s || c->is_template) return V::Undecided;
            for (const auto& [name, decls] : s->by_name) {
                if (name.substr(0, 9) != "operator ") continue;
                if (name.substr(9, 3) == "new" || name.substr(9, 6) == "delete")
                    continue;
                for (const Declaration* d : decls)
                    if (d && d->kind == DeclKind::Function && d->ast_node && !conversion_refused(*d, st))
                        convs.emplace_back(d, s);
            }
            for (const Declaration* base : c->bases) todo.push_back(base);
        }
    }
    // A CLASS (struct / class / union) — not an enumeration or an alias,
    // which `DeclKind::Type` also covers.
    auto is_class = [](const Declaration* d) {
        return d && d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl;
    };
    int candidates = 0;
    for (const auto& [d, s] : convs) {
        const Node* fn = d->ast_node;
        // Whether this function CAN be a candidate; `exact` when its
        // target is known (the explicit rule below needs to know it).
        bool exact = !d->is_template
                     && !ast_helpers::has_explicit_object_parameter(*fn);
        for (const auto& c : fn->children)
            if (c && c->kind == NodeKind::RequiresClause) exact = false;
        const Node* tgt = nullptr;
        for (const auto& c : fn->children)
            if (c && c->kind == NodeKind::OperatorName)
                tgt = conv_target_of_operator_name(*c);
        bool is_bool = false;
        // The target is KNOWN not to be `bool` (a non-bool builtin, a
        // pointer, an enumeration — `enum E : bool` included): what the
        // explicit rule below needs, independent of `exact`.
        bool not_bool = false;
        // A scalar target's enumeration, scoped or not (null otherwise).
        auto enum_of = [](const Node* scalar) -> const Node* {
            if (!scalar || scalar->kind == NodeKind::BuiltinType
                || scalar->kind == NodeKind::PointerType)
                return nullptr;
            return enum_decl_named_by_type(scalar);
        };
        if (d->is_template || !tgt) {
            exact = false;           // a deduced or unknown target
        } else {
            const Node* peeled = ast_helpers::peel_cv(tgt);
            if (!peeled) {
                exact = false;
            } else if (peeled->kind == NodeKind::ReferenceType) {
                // Binds, then reads: not modelled — unless it refers to a
                // class, which would need a second user-defined conversion.
                const Node* r = peeled->children.empty()
                    ? nullptr : ast_helpers::peel_cv(peeled->children[0].get());
                const Node* rs = r ? builtin_scalar_target(r, st, s, registry) : nullptr;
                if (rs) {
                    if (const Node* en = enum_of(rs)) {
                        if (en->keyword_id == KeywordId::Class
                            || en->keyword_id == KeywordId::Struct)
                            continue;   // a scoped enumeration's glvalue
                        not_bool = true;
                    } else if (rs->kind == NodeKind::PointerType
                               || rs->keyword_id != KeywordId::Bool) {
                        not_bool = true;
                    } else {
                        is_bool = true;
                    }
                } else if (r && is_class(resolve_class_decl_for_type(r, st, s, registry))) {
                    continue;
                }
                exact = false;
            } else if (const Node* scalar = builtin_scalar_target(tgt, st, s, registry)) {
                if (scalar->kind == NodeKind::BuiltinType) {
                    is_bool = scalar->keyword_id == KeywordId::Bool;
                    not_bool = !is_bool;
                } else if (scalar->kind == NodeKind::PointerType) {
                    not_bool = true;
                } else {
                    if (enum_of(scalar)) not_bool = true;
                    // An enumeration.
                    const Declaration* te = scalar->resolved_decl;
                    if (!te && scalar->kind == NodeKind::QualifiedName
                        && !scalar->children.empty() && scalar->children.back())
                        te = scalar->children.back()->resolved_decl;
                    if (!te || !te->ast_node) {
                        exact = false;
                    } else if (te->ast_node->keyword_id == KeywordId::Class
                               || te->ast_node->keyword_id == KeywordId::Struct) {
                        continue;    // a scoped enumeration: no conversion to bool
                    } else if (const Node* eb =
                                   ast_helpers::enum_decl_parts(*te->ast_node).base) {
                        // [conv.prom]/4: a fixed base PROMOTES; `bool` is
                        // reached by a promotion, which is not modelled.
                        const Node* bt = ast_helpers::peel_cv(eb);
                        if (!bt || bt->kind != NodeKind::BuiltinType
                            || bt->keyword_id == KeywordId::Bool)
                            exact = false;
                    }
                }
            } else {
                // Not a scalar: a class (it would need a second user-
                // defined conversion), `void`, or a shape not modelled
                // (a member pointer, `nullptr_t`, an unresolved name).
                if (is_class(resolve_class_decl_for_type(peeled, st, s, registry)))
                    continue;
                if (peeled->kind == NodeKind::BuiltinType
                    && peeled->keyword_id == KeywordId::Void)
                    continue;
                exact = false;
            }
        }
        // [over.match.conv]/1.1: an EXPLICIT conversion function is a
        // candidate of `bool t(e);` only when it yields `bool` — decided by
        // its declared target alone, so only a target KNOWN not to be bool
        // drops it (an `enum E : bool` is not bool).
        if (d->is_explicit && ((exact && !is_bool) || not_bool)) continue;
        ++candidates;
    }
    if (candidates == 0) return V::IllFormed;
    // No user `operator!` can be selected (above), so the expression IS
    // the built-in: `bool` if well-formed — which is not decided here.
    return V::BuiltinIfWellFormed;
}

// #2741 — the type of an unpinned `x = y` whose left operand is of
// class type X when the implicitly-declared copy / move assignment is
// PROVABLY the selected function: no user-declared `operator=` of X (or
// a base) and no non-member is viable (`operator_candidates`, the
// resolver's own lookup and ranking), X declares an implicit copy or
// move assignment, and `y` is an X or of a class derived from X (the
// reference binding [class.copy.assign] takes without a user-defined
// conversion). The result is `X&`, an lvalue naming the left operand.
// Null when any of it is not known — a const receiver, an unresolved
// class or a converting right operand included.
//
// #2741 r2 — without a USE SITE (`scope`; a decltype typed early
// through the scope-less key hook) `operator_candidates` ranks the
// operands in each candidate's own scope, where a LOCAL operand is
// invisible and reads Incompat, so "nothing viable" is a proof there
// only when there was nothing to rank: an EMPTY candidate set. And
// only when the implicit function the resolution would pick is USABLE for the right operand's value category
// ([over.match.funcs]/8 drops a defaulted-as-deleted move): an lvalue
// needs a non-deleted copy whose `const X&` (or `X&`, then a non-const
// operand) binds it; a provable rvalue the move, else that copy with a
// `const X&` parameter. Anything else — a deleted copy, a volatile
// operand, a category not proven — declines, so an ill-formed `a = b`
// is never typed `X&`.
NodePtr implicit_class_assignment_type(const Node& expr,
                                       const NodePtr& l,
                                       const NodePtr& r,
                                       SymbolTable& st,
                                       const Scope* scope,
                                       const InstanceRegistry* registry) {
    if (!l || !r || expr.children.size() != 2 || !expr.children[0]
        || !expr.children[1])
        return nullptr;
    if (value_category::is_cv_qualified_type(l.get(), KeywordId::Const, {})
        || value_category::is_cv_qualified_type(l.get(), KeywordId::Volatile, {}))
        return nullptr;
    const Declaration* cls = class_decl_for_type(*l, st, scope, registry);
    const Declaration* rhs_cls = class_decl_for_type(*r, st, scope, registry);
    if (!cls || !rhs_cls || cls->kind != DeclKind::Type || !cls->ast_node
        || cls->ast_node->kind != NodeKind::ClassDecl)
        return nullptr;
    if (rhs_cls != cls && !is_derived_from(rhs_cls, cls)) return nullptr;
    const OperatorCandidates cands = operator_candidates(
        st, std::vector<const Node*>{expr.children[0].get(),
                                     expr.children[1].get()},
        scope, "operator=", registry);
    if (!cands.complete || cands.any_viable || (!scope && cands.any()))
        return nullptr;
    const semantics::ImplicitAssignmentSignatures sig =
        semantics::implicit_assignment_signatures(cls, st);
    if (!sig.known || (!sig.copy_present && !sig.move_present))
        return nullptr;
    if (value_category::is_cv_qualified_type(r.get(), KeywordId::Volatile, {}))
        return nullptr;
    const bool rhs_const =
        value_category::is_cv_qualified_type(r.get(), KeywordId::Const, {});
    const bool copy_usable = sig.copy_present && !sig.copy_deleted;
    // An explicit type conversion in functional notation, `M{…}` /
    // `M(…)` ([expr.type.conv]/2), is a prvalue too: the callee names a
    // TYPE, which `is_rvalue_expr_shape_proven` does not read.
    auto functional_cast = [](const Node& e) {
        const Node* c = e.kind == NodeKind::CallExpr && !e.children.empty()
            ? e.children[0].get() : nullptr;
        return c && c->resolved_decl
            && c->resolved_decl->kind == DeclKind::Type;
    };
    const Node& rhs = *expr.children[1];
    // A call not pinned yet, `dv<const T&>()`: its return type says it
    // ([expr.call]/14).
    const bool typed_call = rhs.kind == NodeKind::CallExpr && !rhs.resolved_decl;
    const Node* const returned =
        typed_call && r->kind == NodeKind::ReferenceType ? r.get() : nullptr;
    if (value_category::is_lvalue_expr_shape(rhs)
        || (returned && returned->punct_id == PunctuatorId::Amp)) {
        if (!copy_usable || (rhs_const && !sig.copy_const)) return nullptr;
    } else if (value_category::is_rvalue_expr_shape_proven(rhs) || functional_cast(rhs)
               || (returned && returned->punct_id == PunctuatorId::LogicalAnd)) {
        const bool move_picked = sig.move_present && !rhs_const;
        if (!move_picked && (!copy_usable || !sig.copy_const)) return nullptr;
    } else {
        return nullptr;
    }
    return class_assignment_result_type(expr, l);
}

// The type of a class assignment that calls the implicitly-declared
// copy / move assignment `X& X::operator=(…)`: `X&`, an lvalue naming
// the left operand (typed `l`). Null for a malformed reference.
NodePtr class_assignment_result_type(const Node& expr, const NodePtr& l) {
    if (!l) return nullptr;
    if (l->kind == NodeKind::ReferenceType) {
        if (l->children.size() != 1 || !l->children[0]) return nullptr;
        if (l->punct_id == PunctuatorId::Amp) return deep_copy(*l);
    }
    auto ref = std::make_unique<Node>();
    ref->kind = NodeKind::ReferenceType;
    ref->punct_id = PunctuatorId::Amp;
    ref->start_loc = expr.start_loc;
    ref->end_loc = expr.end_loc;
    ref->children.push_back(deep_copy(
        l->kind == NodeKind::ReferenceType ? *l->children[0] : *l));
    return ref;
}

// [over.match.oper]/1-3 — how may the operator expression `expr` (operands
// `operands`, typed `types`, peeled to prvalue types) be read, when an
// operand is of unscoped-enumeration type (`enum_operator_reading`)?
//   Builtin      no user `operator@` can be selected: the operand promotes
//                ([conv.prom]/3-4) as the prvalue it is read as — `E`,
//                `E&`, `const E&` and an alias of `E` alike;
//   User         a user `operator@` taking the enumeration is provably
//                viable, and it beats the built-in's promotion (or the
//                expression is ambiguous): the expression is left untyped
//                here and the pin the resolver puts on it answers its type;
//   otherwise    (undecided, a class operand, no enumeration operand) the
//                arms answer exactly as before this rule existed.
// `types` may be empty: the operands are then typed here, once a user
// `operator@` is known to exist at all.
EnumOperatorReading enum_operands_reading(
        const Node& expr, const std::vector<const Node*>& operands,
        const std::vector<const Node*>& types, SymbolTable& st,
        const Scope* scope, const InstanceRegistry* registry,
        const Declaration** selected) {
    if (selected) *selected = nullptr;
    std::string name = "operator";
    name += punct_spelling(expr.punct_id);
    // No non-member `operator@` of this arity anywhere in the TU (hidden
    // friends included): no user candidate can exist.
    if (!tu_may_declare_nonmember_operator(st, name, operands.size()))
        return EnumOperatorReading::Builtin;
    bool any_enum = false;
    for (std::size_t i = 0; i < operands.size(); ++i) {
        if (!operands[i]) continue;
        NodePtr own;
        const Node* t = i < types.size() ? types[i] : nullptr;
        if (types.empty()) {
            own = infer_type(*operands[i], st, scope, registry);
            peel_arith_operand_type(own, expr, st.target_info());
            t = own.get();
        }
        // Residue 289 — an alias-template spelling hides the enumeration
        // (`add_rvalue_reference_t<const E&>`, the type of
        // `std::declval<const E&>()` called through the primary): read it
        // reduced, as `operands_are_enum_only` does.
        if (t && t->kind == NodeKind::TemplateId) {
            if (!own || own.get() != t) own = deep_copy(*t);
            reduce_arith_operand_aliases(own, st, expr);
            t = own.get();
        }
        if (unscoped_enum_of_operand(t, *operands[i]) || (t && enum_decl_named_by_type(t))) any_enum = true;
    }
    if (!any_enum) return EnumOperatorReading::NotEnumOnly;
    const Scope* sc = scope ? scope
        : (t_unevaluated_operand ? t_unevaluated_operand->scope() : nullptr);
    const EnumOperatorReading rd =
        enum_operator_reading(st, expr, operands, sc, name, registry, selected);
    // Once the resolver is done, an expression reaching here carries no
    // pin (a pinned one is typed by its function above), so the resolver
    // selected the built-in operator: a User reading left untyped would
    // stay untyped for good. It is read as the operands' prvalue
    // promotion then, the reading an Undecided answer gets.
    // Residue 289 — except where the caller asked for the selection (an
    // operand of `decltype`, which the resolver never pins: the premise
    // does not hold there) and the user candidate is proven selected.
    if (rd == EnumOperatorReading::User) {
        if (st.operator_pins_final()) {
            if (selected && *selected) return rd;
            return EnumOperatorReading::Undecided;
        }
        st.note_operator_typing_deferred();
    }
    return rd;
}

// Residue 289 — the type of an UNPINNED operator expression over
// enumeration operands inside an unevaluated operand, whose user
// candidate `enum_operator_reading` proved selected (`sel`): that
// function's declared return type. Nothing pins an operand of `decltype`
// (it is a type, never resolved as a call), so without this a copy of
// `decltype(a <=> b)` in an instance stayed untyped, and once the
// resolver was done read as the built-in operator — `std::strong_ordering`
// for an `E` whose `operator<=>(E, E)` returns `std::weak_ordering`.
// Only a non-template whose declared return type is written out (no
// placeholder, no `decltype`); anything else stays the pin's question.
NodePtr selected_enum_operator_return_type(const Declaration* sel) {
    if (!sel || sel->is_template || !sel->ast_node) return nullptr;
    const Node& fn = *sel->ast_node;
    if ((fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl)
        || fn.children.empty() || !fn.children[0])
        return nullptr;
    const Node& ret = *fn.children[0];
    std::vector<const Node*> work{&ret};
    while (!work.empty()) {
        const Node* n = work.back();
        work.pop_back();
        if (n->kind == NodeKind::DecltypeExpr
            || (n->kind == NodeKind::BuiltinType
                && n->keyword_id == KeywordId::Auto))
            return nullptr;
        for (const auto& c : n->children)
            if (c) work.push_back(c.get());
    }
    return resolved_return_type(*sel, fn);
}

// #2869 — [over.match.oper]/2 and [expr.call]/14: a comparison, `&&` or `||`
// that selects a user `operator@` IS that call, and its type is the
// function's return type. Every other reading yields `bool`: a built-in
// candidate ([over.built]), a rewritten `!(x == y)` or reversed `y == x`
// (/9 requires the selected `==` to return `bool`), and a rewritten
// `(x <=> y) @ 0`. So an UNPINNED comparison over an operand of class (or
// unknown) type — a pinned one is typed by the pinned-call block — reads:
//   null, `pending` false  `bool`: no candidate of the written name that
//                          it may select yields anything else
//                          (`tu_declares_non_bool_operator`, then
//                          `operator_may_select_non_bool` over the set
//                          the resolver assembles), or the resolver is
//                          done and left it unpinned — the built-in;
//   a type                 inside an unevaluated operand, which nothing
//                          pins: the return type of the written-name
//                          candidate the unevaluated ranker selects
//                          (`unevaluated_member_operator_type`), else
//                          `bool` as above;
//   null, `pending` true   the type of an operand is dependent or not known,
//                          the unevaluated ranker cannot tell, or
//                          the resolver has not decided it yet: left
//                          untyped for the pin to answer, with the
//                          deferral `enum_operands_reading` uses, so a
//                          comparison it leaves unpinned is typed `bool`
//                          in the fixpoint's final round.
NodePtr class_comparison_reading(const Node& expr, SymbolTable& st,
                                 const Scope* scope,
                                 const InstanceRegistry* registry,
                                 bool& pending) {
    pending = false;
    std::string name = "operator";
    name += punct_spelling(expr.punct_id);
    if (!tu_declares_non_bool_operator(st, name)) return nullptr;
    std::vector<const Node*> args;
    bool class_or_unknown = false;
    for (const auto& c : expr.children) {
        if (!c) return nullptr;
        args.push_back(c.get());
        NodePtr t = infer_type(*c, st, scope, registry);
        pending |= t ? tree_has_dependent_name_ref(*t) : t_unevaluated_operand != nullptr;
        peel_arith_operand_type(t, expr, st.target_info());
        reduce_arith_operand_aliases(t, st, expr);
        // [over.match.oper]/1: no operand of class or enumeration type is
        // the built-in operator; an enumeration-only one is the rule above.
        if (!t || (t->kind != NodeKind::BuiltinType
                   && t->kind != NodeKind::PointerType
                   && t->kind != NodeKind::ArrayType
                   && t->kind != NodeKind::MemberPointerType
                   && t->kind != NodeKind::FunctionType
                   && !enum_decl_named_by_type(t.get())))
            class_or_unknown = true;
    }
    pending = pending && class_or_unknown;
    if (pending || !class_or_unknown || !operator_may_select_non_bool(st, args, scope, name, registry))
        return nullptr;
    if (t_unevaluated_operand) {
        const Scope* sc = scope ? scope : t_unevaluated_operand->scope();
        // A rewritten candidate is asked first: the written name alone may select a template that it beats.
        const OperatorChoice choice = choose_operator(expr, st, sc, &expr);
        if (choice.rewritten || choice.built_in) return nullptr;
        NodePtr selected = unevaluated_member_operator_type(expr, st, sc, registry,
                                                            /*comparison=*/true);
        pending = !selected;
        return selected;
    }
    if (st.operator_pins_final()) return nullptr;
    st.note_operator_typing_deferred();
    pending = true;
    return nullptr;
}

namespace deduce_internal {
namespace {

// #1854 — [expr.type]/4, the COMPOSITE POINTER TYPE of two pointer
// operands, for the conditional's [expr.cond]/7.3 (the `nullptr` arms,
// /4.1-4.2, are answered by the caller). The pointer chain of each operand
// is read as its cv decomposition ([conv.qual]/1): `cv[i]` qualifies the
// (i+1)-th pointee, `base` is what the last pointer points to with its cv
// removed. An alias standing for a cv-qualified or pointer type is read
// through, so `using CP = const int*; CP* q` decomposes like `const int**`.
struct PointerChain {
    std::vector<unsigned> cv;   // 1 = const, 2 = volatile
    const Node* base = nullptr;
};

const Node* peel_pointee_cv(const Node* t, unsigned& bits, SymbolTable& st,
                            const Scope* scope,
                            const InstanceRegistry* registry) {
    for (int guard = 0; t && guard < 32; ++guard) {
        if (t->kind == NodeKind::QualifiedType && !t->children.empty()
            && t->children[0]) {
            if (t->keyword_id == KeywordId::Const) bits |= 1u;
            if (t->keyword_id == KeywordId::Volatile) bits |= 2u;
            t = t->children[0].get();
            continue;
        }
        if (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName
            || t->kind == NodeKind::TemplateId) {
            const Node* peeled = peel_type_alias_chain(t, st, scope, registry);
            if (peeled && peeled != t
                && (peeled->kind == NodeKind::QualifiedType
                    || peeled->kind == NodeKind::PointerType)) {
                t = peeled;
                continue;
            }
        }
        break;
    }
    return t;
}

}  // namespace

ArrayPair array_pair(const Node& a, unsigned aq, const Node& b, unsigned bq, SymbolTable& st,
                     const Scope* scope, const InstanceRegistry* registry) {
    const Node* x = &a;
    const Node* y = &b;
    while (x && y && x->kind == NodeKind::ArrayType && y->kind == NodeKind::ArrayType) {
        const Node* const xn = x->children.size() > 1 ? x->children[1].get() : nullptr;
        const Node* const yn = y->children.size() > 1 ? y->children[1].get() : nullptr;
        if (!xn || !yn || !x->children[0] || !y->children[0]) return ArrayPair::Unknown;
        const bool literals = xn->kind == NodeKind::IntegerLit && yn->kind == NodeKind::IntegerLit;
        if (literals ? xn->int_value != yn->int_value : !types_equal(*xn, *yn))
            return literals ? ArrayPair::Other : ArrayPair::Unknown;
        x = peel_pointee_cv(x->children[0].get(), aq, st, scope, registry);
        y = peel_pointee_cv(y->children[0].get(), bq, st, scope, registry);
    }
    if (!x || !y || !(types_equal(*x, *y) || same_canonical_type(*x, *y, st.target_info())))
        return ArrayPair::Unknown;
    if ((bq & ~aq) == 0) return ArrayPair::First;
    return (aq & ~bq) == 0 ? ArrayPair::Second : ArrayPair::Other;
}

namespace {

bool pointer_chain_of(const Node* t, PointerChain& out, SymbolTable& st,
                      const Scope* scope, const InstanceRegistry* registry) {
    while (t && t->kind == NodeKind::PointerType && !t->children.empty()
           && t->children[0]) {
        if (out.cv.size() >= 32) return false;
        unsigned bits = 0;
        t = peel_pointee_cv(t->children[0].get(), bits, st, scope, registry);
        out.cv.push_back(bits);
    }
    out.base = t;
    return t && !out.cv.empty();
}

}  // namespace
}  // namespace deduce_internal

// The composite pointer type of the pointer (prvalue) types `t` and `e`,
// or null when [expr.type]/4 names none or the shape is not one read
// here (a function pointer pair differing in `noexcept`, a pointer to
// member). Arms:
//   /4.3 `cv1 void*` and a pointer to an object type → `cv12 void*`;
//   /4.5 `cv1 C1*` and `cv2 C2*`, C1 and C2 a class and its base →
//        the base, `cv12 Base*`;
//   /4.7 similar types (same depth, same base type) → their
//        qualification-combined type ([conv.qual]/3): each level the
//        union of the two cvs, and `const` added at every shallower
//        level once a level gained a qualifier from the other side, so
//        `int**` and `const int**` meet at `const int* const*`.
NodePtr composite_pointer_type(const Node& t, const Node& e,
                               SymbolTable& st, const Scope* scope,
                               const InstanceRegistry* registry) {
    PointerChain a;
    PointerChain b;
    if (!pointer_chain_of(&t, a, st, scope, registry)
        || !pointer_chain_of(&e, b, st, scope, registry)) {
        return nullptr;
    }
    const auto same_base = [&](const Node& x, const Node& y) {
        return types_equal(x, y) || same_canonical_type(x, y, st.target_info());
    };
    const auto is_void = [](const PointerChain& c) {
        return c.cv.size() == 1 && c.base->kind == NodeKind::BuiltinType
               && c.base->keyword_id == KeywordId::Void;
    };
    const Node* base = nullptr;
    std::vector<unsigned> cv;
    if (a.cv.size() == b.cv.size() && same_base(*a.base, *b.base)) {
        base = a.base;
        cv.resize(a.cv.size());
        for (std::size_t i = 0; i < cv.size(); ++i) {
            cv[i] = a.cv[i] | b.cv[i];
            if (cv[i] != a.cv[i] || cv[i] != b.cv[i]) {
                for (std::size_t k = 0; k < i; ++k) cv[k] |= 1u;
            }
        }
    } else if (is_void(a) || is_void(b)) {
        const PointerChain& other = is_void(a) ? b : a;
        // A pointer to a FUNCTION converts to no `void*` ([conv.ptr]/2).
        if (other.cv.size() == 1 && other.base->kind == NodeKind::FunctionType) {
            return nullptr;
        }
        base = is_void(a) ? a.base : b.base;
        cv = {a.cv[0] | b.cv[0]};
    } else if (a.cv.size() == 1 && b.cv.size() == 1) {
        const Declaration* ac = class_decl_for_type(*a.base, st, scope, registry);
        const Declaration* bc = class_decl_for_type(*b.base, st, scope, registry);
        if (!ac || !bc || ac == bc) return nullptr;
        if (derives_from(bc, ac, st)) {
            base = a.base;
        } else if (derives_from(ac, bc, st)) {
            base = b.base;
        } else {
            return nullptr;
        }
        cv = {a.cv[0] | b.cv[0]};
    } else {
        return nullptr;
    }
    NodePtr out = deep_copy(*base);
    const auto wrap = [&](NodeKind kind, KeywordId kw) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->keyword_id = kw;
        n->start_loc = t.start_loc;
        n->end_loc = t.end_loc;
        n->children.push_back(std::move(out));
        out = std::move(n);
    };
    for (std::size_t i = cv.size(); i-- > 0;) {
        // `const volatile T` parses as `const (volatile T)`.
        if (cv[i] & 2u) wrap(NodeKind::QualifiedType, KeywordId::Volatile);
        if (cv[i] & 1u) wrap(NodeKind::QualifiedType, KeywordId::Const);
        wrap(NodeKind::PointerType, KeywordId::Invalid);
    }
    return out;
}

// w12-r2 — see deduce.h. [expr.cond]/4: two glvalue arms make an
// lvalue conditional only when they have the SAME type, cv aside; for
// NON-class types nothing else can make one arm bind directly to the
// other's type (/4.1 needs a class conversion or a cv difference). So
// the answer is "different" only when both arms are typed, both peeled
// types are provably non-class (a builtin, a pointer / member pointer,
// an array, a function, or a name pinned to an ENUMERATION), and the
// canonical registry-key speller — the one "two spellings, one type"
// engine, aliases peeled at any depth — spells them differently.
// Everything else (an untyped arm, a class, an unspellable node)
// answers false: the caller's previous reading stands.
bool ternary_arm_types_provably_differ(const Node& ternary, SymbolTable& st) {
    if (ternary.kind != NodeKind::TernaryExpr || ternary.children.size() < 3
        || !ternary.children[1] || !ternary.children[2]) {
        return false;
    }
    const Node& a = *ternary.children[1];
    const Node& b = *ternary.children[2];
    // #1853 — a throw arm is not a result arm ([expr.cond]/2.1) and never
    // differs, as `value_category::ternary_arms_provably_differ_in_type`
    // already reads it; asked directly (resolve_auto.cpp), it compared
    // the other arm's type against `void`.
    if (a.kind == NodeKind::ThrowExpr || b.kind == NodeKind::ThrowExpr) return false;
    auto scope_of = [&](const Node& n) -> const Scope* {
        if (const Scope* sc = st.scope_for(&n)) return sc;
        return st.scope_for(&ternary);
    };
    NodePtr ta = infer_type(a, st, scope_of(a));
    NodePtr tb = infer_type(b, st, scope_of(b));
    if (!ta || !tb) return false;
    if (value_category::cv_qualifiers_incomparable(ta.get(), tb.get())
        || conditional_of_two_scalar_types(ta.get(), tb.get(), st, scope_of(ternary))) return true;

    auto peel = [](const Node* t) {
        while (t && (t->kind == NodeKind::ReferenceType
                     || t->kind == NodeKind::QualifiedType)
               && !t->children.empty() && t->children[0]) {
            t = t->children[0].get();
        }
        return t;
    };
    const Node* pa = peel(ta.get());
    const Node* pb = peel(tb.get());
    if (!pa || !pb) return false;
    if (pa->kind == NodeKind::ArrayType && pb->kind == NodeKind::ArrayType) {
        const ArrayPair pair = array_pair(*pa, 0, *pb, 0, st, scope_of(a), st.instance_registry());
        if (pair == ArrayPair::First || pair == ArrayPair::Second) return false;
    }
    auto provably_non_class = [](const Node& t) {
        switch (t.kind) {
            case NodeKind::BuiltinType:
            case NodeKind::PointerType:
            case NodeKind::MemberPointerType:
            case NodeKind::ArrayType:
            case NodeKind::FunctionType:
                return true;
            case NodeKind::NameRef:
            case NodeKind::QualifiedName: {
                const Declaration* d = t.resolved_decl;
                if (!d && t.kind == NodeKind::QualifiedName
                    && !t.children.empty() && t.children.back()) {
                    d = t.children.back()->resolved_decl;
                }
                return d && d->ast_node
                       && d->ast_node->kind == NodeKind::EnumDecl;
            }
            default:
                return false;
        }
    };
    // #2374: syntactically lvalue operands can produce a class prvalue
    // through a converting constructor or a by-value conversion function.
    // Preserve reference-returning conversions and leave unknown picks alone.
    if (!same_canonical_type(*pa, *pb, st.target_info())) {
        const Declaration* ac = class_decl_for_type(*pa, st, scope_of(a), st.instance_registry());
        const Declaration* bc = class_decl_for_type(*pb, st, scope_of(b), st.instance_registry());
        // A class and its base: the reference binds the derived object ([expr.cond]/4.1),
        // whatever constructors the base has.
        if (const ConditionalConversion to = conditional_conversion(ternary, *ta, *tb, st, scope_of(ternary)); to.arm)
            return to.type->kind != NodeKind::ReferenceType;
        if ((ac && (bc || provably_non_class(*pb))) || (bc && provably_non_class(*pa))) {
            if (const auto category = category_of_converted_conditional(ternary, st, scope_of(ternary));
                category != refbind::Category::Unknown) return category != refbind::Category::LValue;
            const Declaration* ab = nullptr;
            const Declaration* ba = nullptr;
            const bool to_b = user_conversion_exists(*ta, ac, *tb, bc, st, scope_of(a),
                true, value_category::is_const_qualified_type(ta.get()), false, false, &ab);
            const bool to_a = user_conversion_exists(*tb, bc, *ta, ac, st, scope_of(b),
                true, value_category::is_const_qualified_type(tb.get()), false, false, &ba);
            const Declaration* conversion = to_b != to_a ? (to_b ? ab : ba) : nullptr;
            if (conversion && conversion->ast_node) {
                const Node& fn = *conversion->ast_node;
                if (semantics::is_ctor_node(fn)) return true;
                // Only an lvalue the conversion yields is bound by the
                // reference to the lvalue arm's type; `operator A&&()` gives
                // the prvalue form of /4.3.
                if (!fn.children.empty() && fn.children[0]) {
                    const auto yields = value_category::return_type_category(fn.children[0].get());
                    if (yields == value_category::OpCallCategory::PRValue
                        || yields == value_category::OpCallCategory::XValue) return true;
                }
            }
        }
    }
    if (!provably_non_class(*pa) || !provably_non_class(*pb)) return false;
    if (types_equal(*pa, *pb)) return false;
    std::string sa;
    std::string sb;
    if (!canonical::spell(*pa, sa, st.target_info()) || sa.empty()) return false;
    if (!canonical::spell(*pb, sb, st.target_info()) || sb.empty()) return false;
    auto unspellable = [](const std::string& s) {
        return s.find("<expr>") != std::string::npos
               || s.find(canonical::kAliasDepthExceeded) != std::string::npos;
    };
    if (unspellable(sa) || unspellable(sb)) return false;
    return sa != sb;
}
