#include "parser/rules/all.h"

#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"
#include "parser/rules/intrinsic_names.h"

#include <vector>

using namespace rules;

namespace {

// C-style function-pointer declarators and types:
//
//   `Type (*Name)(Params) [= Init] ;`         → VarDecl with type
//                                               PointerType(FunctionType(R, Params))
//   `Type (*)(Params)`  in a type-position    → PointerType(FunctionType)
//
// The declarator shape parses with the inner `(*p)` being lifted to
// `ParenExpr(UnaryOp(*, NameRef p))` and the trailing `(params)` as a
// ParenGroup of its own. The unnamed type shape parses as
// `ParenGroup{TokenPunct *}` for the `(*)` slot.
//
// Param lists inside the trailing `(...)` may already have folded into
// a `ParamList` (via param-list rule) or remain as a single bare
// `Type` / empty. We normalise to a `ParamList` child of the synth
// `FunctionType`.

NodePtr build_function_type(NodePtr return_type, Node& params_pg) {
    auto fnt = std::make_unique<Node>();
    fnt->kind = NodeKind::FunctionType;
    fnt->start_loc = return_type->start_loc;
    fnt->end_loc = params_pg.end_loc;
    fnt->children.push_back(std::move(return_type));
    fnt->children.push_back(take_param_list_from(params_pg));
    return fnt;
}

NodePtr wrap_in_pointer(NodePtr fn_type) {
    auto ptr = std::make_unique<Node>();
    ptr->kind = NodeKind::PointerType;
    ptr->start_loc = fn_type->start_loc;
    ptr->end_loc = fn_type->end_loc;
    ptr->children.push_back(std::move(fn_type));
    return ptr;
}

// Is the `,` at `k` a DECLARATOR separator, or the parameter separator
// of an unfolded `template < … >` head? `template <int (*F)(int), int
// (*G)(int)>` presents the exact `Type (*Name)(Params) ,` silhouette a
// multi-declarator list does, and template-param-list (408) runs long
// after us — claiming the first parameter as a VarDecl there loses `G`
// entirely (tests/unit/tree_interp/nttp_function_pointer_declarator).
// Reuse walk W5 of #318: any unmatched `<` to our left, `;` / `{`
// stopping the scan, means we are inside a template-argument list.
// Never hand-roll an angle walk — see docs/maps/parser.md. #567.
bool comma_separates_declarators(const Node& p, std::size_t i) {
    return !angle::find_enclosing_angle(p, i,
                                        angle::kBackPointerTypeInTemplate)
                .found;
}

// The `(*…)` declarator slot, matched. Three shapes reach us — the
// third one is the ARRAY-of-function-pointers declarator a dispatch
// table spells, `void (*ops[2])()`. #620.
//
//   ParenExpr{UnaryOp(*, NameRef)}                  — plain fn ptr
//   ParenExpr{UnaryOp(*, SubscriptExpr(name, N))}   — sized array
//   ParenGroup{UnaryOp(*, NameRef), BracketGroup…}  — `[]`, unsized:
//       an empty bracket never folds into a SubscriptExpr, so the slot
//       stays a raw group and paren-expr can't lift it.
//
// `dims` comes back INNERMOST-FIRST, i.e. the order a type must wrap
// them in: `ops[2][3]` is an array of 2 arrays of 3, so the `[3]`
// wrap goes on first. A subscript chain nests left
// (`SubscriptExpr(SubscriptExpr(ops, 2), 3)`), so walking it outward-in
// already yields that order; trailing BracketGroups are in source
// order and get reversed. Each dim node is a SubscriptExpr (size at
// child 1) or a BracketGroup (size at child 0); either may be empty
// for an unsized dimension.
struct PtrDeclarator {
    Node* name_parent = nullptr;  // its children[0] is the NameRef
    std::vector<Node*> dims;
    // #2733 — the ptr-operators of the group, OUTSIDE-IN: `{*}` for
    // `(*p)`, `{*, *}` for `(**pp)`, `{&}` / `{&&}` for a reference to
    // function `(&r)`, `{*, &}` for `(*&rp)`. Outermost first is the
    // order the type wraps them in — the operator nearest the name
    // binds last and is the outermost type node.
    std::vector<PunctuatorId> ops;
};

bool is_declarator_op_unary(const Node* n) {
    return n && n->kind == NodeKind::UnaryOp && n->children.size() == 1
        && (n->punct_id == PunctuatorId::Star
            || n->punct_id == PunctuatorId::Amp
            || n->punct_id == PunctuatorId::LogicalAnd);
}

bool match_ptr_declarator(Node& declarator, PtrDeclarator* out) {
    Node* unary = nullptr;
    if (declarator.kind == NodeKind::ParenExpr
        && declarator.children.size() == 1) {
        unary = declarator.children[0].get();
    } else if (declarator.kind == NodeKind::ParenGroup
               && declarator.children.size() >= 2) {
        unary = declarator.children[0].get();
        for (std::size_t j = declarator.children.size(); j-- > 1;) {
            Node* bg = declarator.children[j].get();
            if (!bg || bg->kind != NodeKind::BracketGroup) return false;
            if (bg->children.size() > 1) return false;
            if (bg->children.size() == 1
                && !is_expr_kind(bg->children[0]->kind)) return false;
            out->dims.push_back(bg);
        }
    } else {
        return false;
    }
    if (!is_declarator_op_unary(unary)) return false;

    Node* name_parent = unary;
    out->ops.push_back(unary->punct_id);
    Node* cur = unary->children[0].get();
    while (is_declarator_op_unary(cur)) {
        out->ops.push_back(cur->punct_id);
        name_parent = cur;
        cur = cur->children[0].get();
    }
    // [dcl.ref]/5: no pointer to, or array of, references — a `&` /
    // `&&` may only be the operator nearest the name, with no subscript.
    for (std::size_t j = 0; j + 1 < out->ops.size(); ++j) {
        if (out->ops[j] != PunctuatorId::Star) return false;
    }
    const bool is_ref = out->ops.back() != PunctuatorId::Star;
    if (is_ref && (!out->dims.empty()
                   || (cur && cur->kind == NodeKind::SubscriptExpr))) {
        return false;
    }
    while (cur && cur->kind == NodeKind::SubscriptExpr) {
        if (cur->children.empty() || cur->children.size() > 2) return false;
        if (cur->children.size() == 2
            && !is_expr_kind(cur->children[1]->kind)) return false;
        out->dims.push_back(cur);
        name_parent = cur;
        cur = cur->children[0].get();
    }
    if (!cur || cur->kind != NodeKind::NameRef) return false;
    out->name_parent = name_parent;
    return true;
}

// Wrap `elem` in one ArrayType per collected dimension. Consumes the
// size expressions out of the (owned) declarator nodes, so this must
// run before the NameRef is moved out of `name_parent`.
NodePtr wrap_in_array_dims(NodePtr elem, const std::vector<Node*>& dims) {
    for (Node* d : dims) {
        const std::size_t size_at =
            (d->kind == NodeKind::SubscriptExpr) ? 1 : 0;
        auto arr = fresh(NodeKind::ArrayType, *elem, *d);
        arr->children.push_back(std::move(elem));
        if (d->children.size() > size_at) {
            arr->children.push_back(std::move(d->children[size_at]));
        }
        elem = std::move(arr);
    }
    return elem;
}

// `Type (*Name)(Params) [= Init] ;` → VarDecl.
class FuncPointerDeclRule : public Rule {
public:
    std::string_view name() const override { return "func-pointer-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    // ParenGroup joins ParenExpr for the unsized-array declarator
    // `T (*ops[])(…)`, whose empty bracket keeps the slot unfolded.
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block || k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind == NodeKind::ParenGroup && !is_statement_header(p)) return {};
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const std::size_t decl_at = index_alive_offset(p, i, 1);
        if (decl_at == static_cast<std::size_t>(-1)) return {};
        PtrDeclarator declr;
        if (!match_ptr_declarator(*p.children[decl_at], &declr)) return {};
        const Node* params_pg = peek(p, i, 2);
        // #2822 — `void (*d)(N* p);`: a sole named pointer / reference
        // parameter of a bare-name type reaches us lifted to
        // `ParenExpr(BinaryOp(*, N, p))`. After the `(*d)` declarator
        // that group is the parameter clause; `take_param_list_from`
        // decodes exactly this shape (and nothing else a ParenExpr holds).
        // `int (*p)(int());`: the parameter is a functional cast by its shape.
        // After a type that is no name the group cannot be a call's.
        const bool type_id_param = params_pg && params_pg->kind == NodeKind::ParenExpr
            && params_pg->children.size() == 1 && !is_expr_kind(t->kind)
            && params_pg->children[0]->kind != NodeKind::NameRef
            && reads_as_type_id(params_pg->children[0].get());
        if (!params_pg
            || (params_pg->kind != NodeKind::ParenGroup && !type_id_param
                && !is_vexing_param_paren_expr(params_pg))) return {};

        // Optional `noexcept` / `throw(...)` exception spec between
        // the params paren and the `= Init` / `;` terminator. The
        // spec is part of the function's type per [dcl.fct]/13 and
        // feeds the overload-rank tie-break for fn-ptr conversions.
        std::size_t k = index_alive_offset(p, i, 3);
        if (k == static_cast<std::size_t>(-1)) return {};
        bool spec_noexcept = false;
        NodePtr exception_condition;
        k = absorb_exception_spec(p, k, &spec_noexcept, &exception_condition);
        if (k == static_cast<std::size_t>(-1)) return {};
        std::vector<std::size_t> attributes;
        while (p.children[k]->kind == NodeKind::AttributeList) {
            attributes.push_back(k);
            k = index_alive_offset(p, k, 1);
            if (k == static_cast<std::size_t>(-1)) return {};
        }
        std::size_t init_idx = SIZE_MAX;
        bool brace_init = false;
        if (is_punct(p.children[k].get(), PunctuatorId::Assign)) {
            const Node* init = peek(p, k, 1);
            if (!init || !is_expr_kind(init->kind)) return {};
            init_idx = index_alive_offset(p, k, 1);
            k = index_alive_offset(p, k, 2);
            if (k == static_cast<std::size_t>(-1)) return {};
        } else if (p.children[k]->kind == NodeKind::InitList
                   || p.children[k]->kind == NodeKind::Block) {
            // #2733 — a braced initialiser, `(*q)(){two}`. A pointer
            // or reference declarator never owns a body, so a `{…}`
            // here is the initialiser; `init-list` has no
            // `Type Name` to its left to recognise it by, so a raw
            // Block is folded here, once its elements have.
            if (p.children[k]->kind == NodeKind::Block) {
                for (const auto& c : p.children[k]->children) {
                    if (!c || is_punct(c.get(), PunctuatorId::Comma)) continue;
                    if (!is_expr_kind(c->kind)
                        && c->kind != NodeKind::Block) return {};
                }
                brace_init = true;
            }
            init_idx = k;
            k = index_alive_offset(p, k, 1);
            if (k == static_cast<std::size_t>(-1)) return {};
        }
        // A `,` here ends this declarator inside a MULTI-DECLARATOR
        // list — `int (*fp)(void) = f, n = 1;`. `multi-decl` cannot
        // start such a list (its second slot must be a NameRef, and
        // here it is the parenthesised declarator), so we perform the
        // same split ourselves: claim through the comma and re-emit
        // the declaration's base type — the fn-ptr's RETURN type is
        // exactly it — so the rest reads `int n = 1;`. #567.
        const bool multi = is_punct(p.children[k].get(), PunctuatorId::Comma)
                           && comma_separates_declarators(p, i);
        if (!multi
            && !is_punct(p.children[k].get(), PunctuatorId::Semicolon)) return {};
        NodePtr base_clone;
        std::vector<NodePtr> mods;
        if (multi) {
            base_clone = deep_copy(*p.children[i]);
            mods = clone_leading_decl_modifiers(p, i);
        }

        auto fn_type = build_function_type(std::move(p.children[i]),
                                             *p.children[index_alive_offset(p, i, 2)]);
        fn_type->is_noexcept = spec_noexcept;
        attach_exception_condition(*fn_type, std::move(exception_condition));
        NodePtr ptr = std::move(fn_type);
        for (PunctuatorId op : declr.ops) {
            if (op == PunctuatorId::Star) {
                ptr = wrap_in_pointer(std::move(ptr));
                continue;
            }
            auto ref = fresh(NodeKind::ReferenceType, *ptr, *ptr);
            ref->punct_id = op;  // stamped: CLAUDE.md `&` vs `&&`
            ref->children.push_back(std::move(ptr));
            ptr = std::move(ref);
        }

        // `(*ops[2])(…)` declares an ARRAY of function pointers — wrap
        // the pointer type in one ArrayType per dimension. #620.
        ptr = wrap_in_array_dims(std::move(ptr), declr.dims);

        auto vd = fresh(NodeKind::VarDecl, *ptr, *p.children[k]);
        vd->declaration_continues = multi;
        vd->children.push_back(std::move(ptr));
        // Extract the NameRef out of the `(*name…)` declarator shape.
        vd->children.push_back(std::move(declr.name_parent->children[0]));
        if (brace_init) {
            Node& b = *p.children[init_idx];
            auto il = fresh(NodeKind::InitList, b, b);
            for (auto& c : b.children) {
                if (!c || is_punct(c.get(), PunctuatorId::Comma)) continue;
                il->children.push_back(fold_brace_init_element(std::move(c)));
            }
            vd->children.push_back(std::move(il));
        } else if (init_idx != SIZE_MAX) {
            vd->children.push_back(std::move(p.children[init_idx]));
        }
        RuleResult r;
        r.consumed = k + 1 - i;
        if (!attributes.empty()) {
            auto modified = fresh(NodeKind::DeclModifierList, *vd, *vd);
            for (std::size_t at : attributes)
                modified->children.push_back(std::move(p.children[at]));
            modified->children.push_back(std::move(vd));
            vd = std::move(modified);
        }
        r.replacement = std::move(vd);
        if (multi) emit_multi_decl_tail(r, p, i, k, std::move(mods), std::move(base_clone));
        return r;
    }
};

// `Type (*)(Params)` — unnamed function-pointer type, used in casts,
// template args, and conversion-operator return slots. The `(*)` slot
// parses as a `ParenGroup` whose only child is the bare `*` punctuator.
// `take_param_list_from` reads only the FIRST live child of the
// parameter group: a group already collapsed by `param-list` /
// `arg-list` (or holding a single unnamed type) is lossless, a group
// still holding the raw `[Type, `,`, Type]` run is NOT — it would
// yield a ONE-parameter FunctionType with the rest of the list
// silently dropped. The main fixpoint carries `param-list` and
// `arg-list` and collapses the group before these rules claim it; the
// SKELETON composer carries neither, so the composer registrations of
// the two abstract type rules gate on this (#1395;
// tests/unit/parser/alias_forms pins the loss —
// `using StrCmp = int (*)(const char*, const char*);`).
bool params_group_collapsed(const Node& pg) {
    std::size_t live = 0;
    for (const auto& c : pg.children) {
        if (c) ++live;
    }
    return live <= 1;
}

class FuncPointerTypeRule : public Rule {
public:
    explicit FuncPointerTypeRule(bool composer) : composer_(composer) {}
    std::string_view name() const override { return "func-pointer-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        // #2968 — a name right after `::` is the tail of a qualified
        // name still to fold (`typename id<int>::type (*)(int)`): the
        // declarator belongs to the whole QualifiedName, as in
        // `grouped-declarator`.
        if (is_punct(peek_prev_alive(p, i), PunctuatorId::ScopeResolution)) {
            return {};
        }
        const Node* star_pg = peek(p, i, 1);
        if (!star_pg || star_pg->kind != NodeKind::ParenGroup) return {};
        if (star_pg->children.size() != 1) return {};
        // `(*)` — or the abstract REFERENCE declarator `(&)` / `(&&)`
        // of a function-reference type (`using RV = int (&)(int);`,
        // `(int (&)(int))f`, `S<void (&)()>`). Neither is a
        // well-formed expression in any context either, so it is the
        // same unambiguous slot; unfolded, the whole declaration that
        // spelled it stayed loose tokens (`RV` undeclared).
        const Node* decl_op = star_pg->children[0].get();
        const bool is_ref = is_punct(decl_op, PunctuatorId::Amp)
                         || is_punct(decl_op, PunctuatorId::LogicalAnd);
        if (!is_ref && !is_punct(decl_op, PunctuatorId::Star)) return {};
        const PunctuatorId ref_form = decl_op->punct_id;
        const Node* params_pg = peek(p, i, 2);
        // ParenGroup (raw params) OR ParenExpr — #1225. When every
        // element of the trailing `(...)` is expression-SHAPED as well
        // as type-shaped (a bare template-parameter name `(A)`, a pack
        // expansion `(Args...)`), `paren-expr` folds the group into a
        // ParenExpr before this rule runs and the old ParenGroup-only
        // test declined forever: `R(*)(Args...)` stayed a raw
        // `[NameRef R, ParenGroup{*}, ParenExpr]` run, which is why
        // std/functional's `function(R(*)(Args...)) -> …` deduction
        // guide never folded. `take_param_list_from` already
        // normalises both node kinds, and slot 1 is the abstract
        // `(*)` declarator — not a well-formed expression in ANY
        // context — so widening the slot-2 test cannot claim an
        // expression. `func-pointer-param` (the NAMED twin below)
        // has accepted both kinds since it was written.
        if (!params_pg
            || (params_pg->kind != NodeKind::ParenGroup
                && params_pg->kind != NodeKind::ParenExpr)) return {};
        if (composer_ && !params_group_collapsed(*params_pg)) return {};

        auto fn_type = build_function_type(std::move(p.children[i]),
                                             *p.children[index_alive_offset(p, i, 2)]);
        std::size_t consumed = index_alive_offset(p, i, 2) + 1 - i;
        // Step past an optional trailing exception specification
        // (`int(*)(int) noexcept` / `… throw()`). Stamped onto the
        // FunctionType so [conv.fctptr] noexcept ranks can fire in
        // overload picking; the tree-interp IR continues to ignore
        // the bit at call sites — only the type identity is used.
        std::size_t after_params = index_alive_offset(p, i, 3);
        if (after_params != static_cast<std::size_t>(-1)) {
            bool spec_noexcept = false;
            NodePtr exception_condition;
            std::size_t after_spec = absorb_exception_spec(p, after_params,
                                                            &spec_noexcept,
                                                            &exception_condition);
            if (after_spec != static_cast<std::size_t>(-1)
                && after_spec > after_params) {
                fn_type->is_noexcept = spec_noexcept;
                attach_exception_condition(*fn_type, std::move(exception_condition));
                consumed = after_spec - i;
            }
        }
        if (is_ref) {
            auto ref = fresh(NodeKind::ReferenceType, *fn_type, *fn_type);
            // `&` vs `&&` lives only in `punct_id` — an unstamped
            // ReferenceType is undefined (CLAUDE.md landmine).
            ref->punct_id = ref_form;
            ref->children.push_back(std::move(fn_type));
            return {consumed, std::move(ref)};
        }
        auto ptr = wrap_in_pointer(std::move(fn_type));
        return {consumed, std::move(ptr)};
    }

private:
    bool composer_;
};

// True when the sibling is the ABSTRACT declarator slot of a
// function-pointer / pointer-to-member-function TYPE — `(*)` or
// `(Cls::*)`. Both spellings survive the whole fixpoint as a raw
// `ParenGroup` (there is no name for `unary-prefix` / `paren-expr` to
// lift), which is what lets the rule below key on them safely: neither
// is a well-formed expression in ANY context, so no expression reading
// competes for the shape.
bool is_abstract_fn_ptr_declarator(const Node* g) {
    if (!g || g->kind != NodeKind::ParenGroup) return false;
    if (g->children.size() == 1) {
        // `(&)` / `(&&)` — the function-REFERENCE spelling that
        // `func-pointer-type` folds as well (`int& (&)(int)`).
        return is_punct(g->children[0].get(), PunctuatorId::Star)
            || is_punct(g->children[0].get(), PunctuatorId::Amp)
            || is_punct(g->children[0].get(), PunctuatorId::LogicalAnd);
    }
    // `(Cls::*)` — exactly `[Class, ::, *]`, the shape
    // `member-func-pointer-type` matches.
    if (g->children.size() == 3) {
        const Node* cls = g->children[0].get();
        return cls && is_type_kind(cls->kind)
            && is_punct(g->children[1].get(), PunctuatorId::ScopeResolution)
            && is_punct(g->children[2].get(), PunctuatorId::Star);
    }
    return false;
}

// `Type * (*)(Params)` / `Type & (*)(Params)` — a function-pointer TYPE
// whose RETURN type carries a `*` / `&` / `&&` declarator suffix. #1118.
//
// The four `func-pointer-*` rules all start their window at a single
// type-shaped sibling, so a decorated return type leaves the suffix
// punctuator stranded between the type and the `(*)` group and every one
// of them declines — `using F = int* (*)(int);` stayed a run of loose
// tokens, and with it std/iostream's pre-#1515 alias
// `using __ostream_manip = __ostream& (*)(__ostream&);`. Its
// `operator<<(__ostream&, __ostream_manip)` then had an unresolvable
// parameter type, never ranked viable, and `std::cout << std::endl`
// silently degraded to the BUILT-IN `<<` — the newline was simply lost.
//
// `pointer-type` / `reference-type` cannot claim the suffix themselves:
// both are `skeleton_only` and their name-less branches only accept a
// PUNCTUATOR terminator, never a following ParenGroup. So fold just the
// `[Type, * | & | &&]` prefix here, ahead of the family, and let the
// existing rules see the composed return type on the next pass. Repeats
// naturally for `int** (*)(int)` / `int*& (*)(int)`.
//
// Deliberately restricted to the ABSTRACT declarator: the NAMED form
// (`int* (*fp)(int);`) is the classic declaration-vs-expression
// ambiguity — `a * (*fp)(x)` is a valid multiply — and by the time this
// fixpoint runs `unary-prefix` has already folded its `*` into a deref,
// so the shape is not even visible here. That gap is tracked separately
// (#1138).
//
// Not to be confused with `func-pointer-return-decl` below, which is the
// semantically OPPOSITE shape — a FUNCTION whose return type is a
// function pointer (`int (*f(int))(int)`); this rule folds the RETURN
// TYPE of an abstract function-pointer TYPE.
class FuncPointerReturnTypeRule : public Rule {
public:
    std::string_view name() const override { return "func-pointer-return-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::Star || pid == PunctuatorId::Amp
            || pid == PunctuatorId::LogicalAnd;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* suffix = peek(p, i, 1);
        if (!is_punct(suffix, PunctuatorId::Star)
            && !is_punct(suffix, PunctuatorId::Amp)
            && !is_punct(suffix, PunctuatorId::LogicalAnd)) return {};
        if (!is_abstract_fn_ptr_declarator(peek(p, i, 2))) return {};
        // The parameter list of the function being pointed to.
        const Node* params_pg = peek(p, i, 3);
        if (!params_pg || params_pg->kind != NodeKind::ParenGroup) return {};
        // #748 — an unfolded `E<…> :: type * (*)(…)` must let
        // `qualified-name` join the prefix first, or the `E<…>::` head
        // is stranded when we fold `PointerType(type)`.
        if (i > 0 && is_punct(peek(p, i, -1), PunctuatorId::ScopeResolution)) {
            return {};
        }
        NodePtr rep;
        if (is_punct(suffix, PunctuatorId::Star)) {
            rep = fresh(NodeKind::PointerType, *t, *suffix);
        } else {
            rep = fresh(NodeKind::ReferenceType, *t, *suffix);
            // `&` vs `&&` lives only in `punct_id` — see the landmine
            // note in CLAUDE.md; an unstamped ReferenceType is undefined,
            // not defaulted.
            rep->punct_id = suffix->punct_id;
        }
        rep->children.push_back(std::move(p.children[i]));
        return {index_alive_offset(p, i, 1) + 1 - i, std::move(rep)};
    }
};

// The declarator suffix a POINTER-TO-MEMBER-FUNCTION type may carry
// after its parameter list — `cv-qualifier-seq_opt ref-qualifier_opt
// noexcept-specifier_opt` ([dcl.fct]/1, [dcl.mptr]). Plain function
// pointers can only carry the exception spec (`int (*)() const` is
// ill-formed), which is why this leg lives with the two member rules
// rather than in `absorb_exception_spec` itself.
//
// #795: without the cv leg, `int (S::*g)() const = &S::get;` never
// reached its `=` / `;` terminator, member-func-pointer-decl declined,
// and the ENTIRE declaration survived as unfolded tokens — the name
// `g` was then undeclared at every use. The non-const spelling worked,
// which is what made the gap look like a semantic bug.
//
// Returns the index of the first sibling past the suffix, or -1 when
// the scan walks off the end of the child list.
//
// #835: "walks off the end" is not an error in PARAMETER position — a
// parameter's suffix legitimately ENDS the enclosing parameter
// ParenGroup (`f(int (S::*g)() const)` has the `const` as its last
// live child), and there is no sibling past it to name. `out_hit_end`
// distinguishes that from "no suffix here": it is set only on a -1
// return, and a -1 return can ONLY happen after at least one suffix
// token was consumed, so every live child from `idx` on belongs to the
// suffix and the caller can claim through the last one. Both cv and
// noexcept verdicts are recorded BEFORE that return, which the
// pre-#835 ordering dropped on exactly this path.
// #1983 — everything the suffix spells, recorded for the POINTED-TO
// function type. `ref` is `Amp` (`&`), `LogicalAnd` (`&&`) or
// `Invalid` — the same encoding a member FuncDef's `punct_id` uses.
struct MemberFnSuffix {
    bool is_const = false;
    bool is_volatile = false;
    bool is_noexcept = false;
    // `noexcept(condition)` as written (`absorb_exception_spec`).
    NodePtr condition;
    PunctuatorId ref = PunctuatorId::Invalid;
};

// #1983 — stamp a parsed suffix onto the member pointer's FunctionType
// with the carriers a member FuncDef / FuncDecl already uses for its
// own qualifiers (`keyword_id` = Const, `is_volatile_method`,
// `punct_id` = the ref-qualifier, `is_noexcept`), so "which cv / ref
// does this member function type carry" reads the same on both sides
// of [over.over]. Before #1983 only `const` and `noexcept` were
// recorded, `volatile` / `&` / `&&` were absorbed and DROPPED, and
// nothing downstream read the `const` either — so
// `int (M::*b)() const = &M::im;` bound the non-const overload.
void stamp_member_fn_suffix(Node& fn_type, const MemberFnSuffix& s) {
    fn_type.is_noexcept = s.is_noexcept;
    attach_exception_condition(fn_type, s.condition ? deep_copy(*s.condition) : nullptr);
    if (s.is_const) fn_type.keyword_id = KeywordId::Const;
    if (s.is_volatile) fn_type.is_volatile_method = true;
    if (s.ref != PunctuatorId::Invalid) fn_type.punct_id = s.ref;
}

std::size_t absorb_member_fn_suffix(const Node& p, std::size_t idx,
                                    MemberFnSuffix* out,
                                    bool* out_hit_end = nullptr) {
    bool* out_is_noexcept = &out->is_noexcept;
    const auto hit_end = [&]() {
        if (out_hit_end) *out_hit_end = true;
        return static_cast<std::size_t>(-1);
    };
    // cv-qualifier-seq: `const` and/or `volatile`, either order, at
    // most one of each ([dcl.fct]/7). Shared with the three member-
    // declarator rules since #852 — `absorb_cv_qualifier_seq` also
    // records the const verdict before reporting the walked-off-the-
    // end -1, which is what this site needs.
    idx = absorb_cv_qualifier_seq(p, idx, &out->is_const, &out->is_volatile);
    if (idx == static_cast<std::size_t>(-1)) return hit_end();
    // ref-qualifier `&` / `&&`, between cv-seq and exception-spec.
    if (is_punct(p.children[idx].get(), PunctuatorId::Amp)
        || is_punct(p.children[idx].get(), PunctuatorId::LogicalAnd)) {
        out->ref = p.children[idx]->punct_id;
        idx = index_alive_offset(p, idx, 1);
        if (idx == static_cast<std::size_t>(-1)) return hit_end();
    }
    // A BARE `noexcept` that ends the child list: `absorb_exception_spec`
    // needs a sibling after the keyword to classify the spec, so it
    // reports -1 without recording the verdict. Recognise the tail
    // spelling here — the same special case `func-pointer-param`
    // carries for `int (*fp)(int) noexcept`. #835.
    if (is_kw(p.children[idx].get(), KeywordId::Noexcept)
        && index_alive_offset(p, idx, 1) == static_cast<std::size_t>(-1)) {
        if (out_is_noexcept) *out_is_noexcept = true;
        return hit_end();
    }
    const std::size_t after = absorb_exception_spec(p, idx, out_is_noexcept,
                                                    &out->condition);
    if (after == static_cast<std::size_t>(-1)) return hit_end();
    return after;
}

// `Type (Class::*)(Params)` — unnamed function-pointer-to-member
// type, used in `using A = int (Cls::*)(int);` aliases and
// trait-intrinsic arguments. Same shape as MemberFuncPointerDecl
// minus the declarator name slot; the inner `(Cls::*)` keeps four
// `ParenGroup` children (`[Class, ::, *]`) because no name follows
// to trigger the variable-decl rule.
class MemberFuncPointerTypeRule : public Rule {
public:
    explicit MemberFuncPointerTypeRule(bool composer) : composer_(composer) {}
    std::string_view name() const override { return "member-func-pointer-type"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i, 1);
        if (!declarator || declarator->kind != NodeKind::ParenGroup) return {};
        // `(Cls::*)` has exactly three children: Class, `::`, `*`.
        if (declarator->children.size() != 3) return {};
        const Node* cls = declarator->children[0].get();
        const Node* sep = declarator->children[1].get();
        const Node* star = declarator->children[2].get();
        if (!cls || !is_type_kind(cls->kind)) return {};
        if (!is_punct(sep, PunctuatorId::ScopeResolution)) return {};
        if (!is_punct(star, PunctuatorId::Star)) return {};
        const Node* params_pg = peek(p, i, 2);
        // #2822 — `(S::*)(N* p)`: a sole named pointer / reference
        // parameter of a bare-name type arrives as a vexing ParenExpr.
        if (!params_pg
            || (params_pg->kind != NodeKind::ParenGroup
                && !is_vexing_param_paren_expr(params_pg))) return {};
        if (composer_ && !params_group_collapsed(*params_pg)) return {};

        auto fn_type = build_function_type(std::move(p.children[i]),
                                             *p.children[index_alive_offset(p, i, 2)]);
        std::size_t consumed = index_alive_offset(p, i, 2) + 1 - i;
        // Optional trailing cv-/ref-qualifier and exception spec —
        // `int (Cls::*)(int) const noexcept`. #795.
        std::size_t after_params = index_alive_offset(p, i, 3);
        if (after_params != static_cast<std::size_t>(-1)) {
            MemberFnSuffix suffix;
            bool hit_end = false;
            std::size_t after_spec = absorb_member_fn_suffix(
                p, after_params, &suffix, &hit_end);
            if (hit_end) {
                // #1983 — the suffix ENDS the enclosing group: an
                // unnamed parameter `void f(int (M::*)() const)`, a
                // template argument `T<int (M::*)() const>`, a
                // `sizeof(int (M::*)() const)`. Every remaining live
                // child is the suffix (`absorb_member_fn_suffix`'s
                // #835 contract), so claim through the last one —
                // before, the rule declined the tail and a later rule
                // folded the `const` as a top-level
                // `QualifiedType const` on the member POINTER, so
                // `pick(int (M::*)())` / `pick(int (M::*)() const)`
                // were one overload.
                stamp_member_fn_suffix(*fn_type, suffix);
                consumed = p.children.size() - i;
            } else if (after_spec != static_cast<std::size_t>(-1)
                && after_spec > after_params) {
                stamp_member_fn_suffix(*fn_type, suffix);
                consumed = after_spec - i;
            }
        }
        auto mpt = std::make_unique<Node>();
        mpt->kind = NodeKind::MemberPointerType;
        mpt->start_loc = fn_type->start_loc;
        mpt->end_loc = fn_type->end_loc;
        mpt->children.push_back(std::move(fn_type));
        mpt->children.push_back(
            std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
        return {consumed, std::move(mpt)};
    }

private:
    bool composer_;
};

// `match_member_ptr_declarator` (rule_helpers.h) matches the
// `(Class::*Name)` declarator slot of a pointer-to-member-FUNCTION.

// Move the NameRef out of a declarator `match_member_ptr_declarator`
// accepted; `unary_form` says which of the two shapes it is.
NodePtr take_member_ptr_name(Node& declarator, bool unary_form) {
    return unary_form
        ? std::move(declarator.children[2]->children[0])
        : std::move(declarator.children[3]);
}

// Build `MemberPointerType(FunctionType(R, Params), Class)` out of a
// matched `Type (Class::*…)(Params)` window: `return_type` is the
// declaration's base type, `class_type` the class slot the caller
// matched inside the `(Class::*…)` group, `params_pg` the trailing
// parameter paren. The class arrives as a moved-in NodePtr rather than
// being dug out of `declarator.children[0]` so callers that locate it
// by an ALIVE-offset walk (`func-pointer-return-decl`) share the
// builder with the two that know it sits at raw index 0.
NodePtr build_member_pointer_type(NodePtr return_type, NodePtr class_type,
                                  Node& params_pg) {
    auto fn_type = build_function_type(std::move(return_type), params_pg);
    auto mpt = std::make_unique<Node>();
    mpt->kind = NodeKind::MemberPointerType;
    mpt->start_loc = fn_type->start_loc;
    mpt->end_loc = fn_type->end_loc;
    mpt->children.push_back(std::move(fn_type));
    mpt->children.push_back(std::move(class_type));
    return mpt;
}

// `Type (Class::*Name)(Params) [= Init] ;` → VarDecl of
// MemberPointerType(FunctionType(R, Params), Class). The inner
// `(Class::*Name)` stays as a 4-child ParenGroup — paren-expr can't
// lift it (multiple non-Expr children) and member-pointer-type can't
// fire across the ParenGroup boundary. We snipe the whole shape here.
class MemberFuncPointerDeclRule : public Rule {
public:
    std::string_view name() const override { return "member-func-pointer-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i, 1);
        if (!declarator) return {};
        bool unary_form = false;
        if (!match_member_ptr_declarator(*declarator, &unary_form)) return {};
        const Node* params_pg = peek(p, i, 2);
        // #2822 — `int (S::*mf)(N* p) = …`: the vexing ParenExpr a sole
        // named pointer / reference parameter folds into (see
        // `func-pointer-decl`). The `(S::*mf)` declarator is no
        // expression, so this cannot claim a call. Nor can a lone type-id
        // that reads as a cast, `(int())`.
        if (!params_pg
            || (params_pg->kind != NodeKind::ParenGroup
                && !is_vexing_param_paren_expr(params_pg)
                && !(params_pg->kind == NodeKind::ParenExpr && params_pg->children.size() == 1
                     && reads_as_type_id(params_pg->children[0].get())))) return {};

        std::size_t k = index_alive_offset(p, i, 3);
        if (k == static_cast<std::size_t>(-1)) return {};
        // `cv ref-qualifier noexcept` between the parameter list and
        // the `= Init` / `;` terminator — the const in
        // `int (S::*g)() const = &S::get;`. #795 / #828 gap 1.
        MemberFnSuffix suffix;
        k = absorb_member_fn_suffix(p, k, &suffix);
        if (k == static_cast<std::size_t>(-1)) return {};
        std::size_t init_idx = SIZE_MAX;
        if (is_punct(p.children[k].get(), PunctuatorId::Assign)) {
            const Node* init = peek(p, k, 1);
            if (!init || !is_expr_kind(init->kind)) return {};
            init_idx = index_alive_offset(p, k, 1);
            k = index_alive_offset(p, k, 2);
            if (k == static_cast<std::size_t>(-1)) return {};
        }
        // A `,` ends this declarator inside a multi-declarator list —
        // `int (A::*p)() = &A::f, (A::*q)() = &A::g;`. Same split as
        // `func-pointer-decl`: the re-emitted base type is the member
        // function's RETURN type, so the rest reads `int (A::*q)() …`
        // and this rule claims it on the next firing. Without it the
        // whole declaration stayed loose tokens. #2646.
        const bool multi = is_punct(p.children[k].get(), PunctuatorId::Comma)
                           && comma_separates_declarators(p, i);
        if (!multi
            && !is_punct(p.children[k].get(), PunctuatorId::Semicolon)) return {};
        NodePtr base_clone;
        std::vector<NodePtr> mods;
        if (multi) {
            base_clone = deep_copy(*p.children[i]);
            mods = clone_leading_decl_modifiers(p, i);
        }

        Node& decl_slot = *p.children[index_alive_offset(p, i, 1)];
        auto mpt = build_member_pointer_type(
            std::move(p.children[i]), std::move(decl_slot.children[0]),
            *p.children[index_alive_offset(p, i, 2)]);
        stamp_member_fn_suffix(*mpt->children[0], suffix);

        auto vd = fresh(NodeKind::VarDecl, *mpt, *p.children[k]);
        vd->declaration_continues = multi;
        vd->children.push_back(std::move(mpt));
        vd->children.push_back(take_member_ptr_name(decl_slot, unary_form));
        if (init_idx != SIZE_MAX) {
            vd->children.push_back(std::move(p.children[init_idx]));
        }
        RuleResult r;
        r.consumed = k + 1 - i;
        r.replacement = std::move(vd);
        if (multi) emit_multi_decl_tail(r, p, i, k, std::move(mods), std::move(base_clone));
        return r;
    }
};

// `Type (Class::*Name)(Params)` AS A FUNCTION PARAMETER — the same
// declarator `member-func-pointer-decl` folds, but sitting inside the
// enclosing function's parameter ParenGroup, so there is no `;` to
// terminate on and the result is a `ParamDecl`, not a `VarDecl`. The
// twin of `func-pointer-param` for the member spelling.
//
// #835: without this rule `int call(S& s, int (S::*f)())` left the
// `int`, `ParenGroup{S, ::, UnaryOp(*, f)}` and `ParenGroup{}` siblings
// raw inside the parameter group, `param-list` bailed, the enclosing
// function declaration never formed, and every call of it reported
// `use of undeclared identifier`. The UNNAMED spelling
// (`int (S::*)()`) already worked: with no name after the `*` the
// declarator is the 3-child `[Class, ::, *]` group that
// `member-func-pointer-type` matches, and that rule has no
// parent-kind filter.
//
// Terminator (after the optional `cv ref noexcept` suffix): `,` (next
// parameter), `=` (default argument), or the end of the parameter
// ParenGroup. As in `func-pointer-param` / `array-pointer-param`, a
// default argument's payload is left in place for the surrounding
// `param-list` to attach — and as of #835 `param-list` still cannot:
// its pre-folded-ParamDecl slot path (param_list.cpp, the
// `t->kind == NodeKind::ParamDecl` branch) accepts only `,` or
// end-of-group after the slot, so `f(int (S::*g)() = &S::h)` does not
// fold. That gap is this rule's *consumer*, not this rule, and it is
// identical for the plain spelling `f(int (*p)(int) = h)` on stock
// HEAD; filed separately rather than papered over here.
class MemberFuncPointerParamRule : public Rule {
public:
    std::string_view name() const override { return "member-func-pointer-param"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // Explicit parent gate as well as the dispatcher filter — the
        // same belt-and-braces `func-pointer-param` carries.
        if (p.kind != NodeKind::ParenGroup) return {};
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i, 1);
        if (!declarator) return {};
        bool unary_form = false;
        if (!match_member_ptr_declarator(*declarator, &unary_form)) return {};
        const Node* params_pg = peek(p, i, 2);
        // ParenGroup (raw params) or ParenExpr (a single type argument
        // already lifted by paren-expr); `take_param_list_from` reads
        // both.
        if (!params_pg || (params_pg->kind != NodeKind::ParenGroup
                            && params_pg->kind != NodeKind::ParenExpr)) return {};

        // `cv ref-qualifier noexcept` between the parameter list and
        // the terminator — `void f(int (S::*g)() const)`. Unlike every
        // decl-scope caller, ours may run to the END of the child list,
        // which `absorb_member_fn_suffix` reports via `hit_end`. #835.
        const std::size_t params_at = index_alive_offset(p, i, 2);
        std::size_t consumed = params_at + 1 - i;
        MemberFnSuffix suffix;
        const std::size_t suffix_at = index_alive_offset(p, i, 3);
        if (suffix_at != static_cast<std::size_t>(-1)
            && !is_terminator(p.children[suffix_at].get())) {
            bool hit_end = false;
            const std::size_t after = absorb_member_fn_suffix(
                p, suffix_at, &suffix, &hit_end);
            if (hit_end) {
                // The suffix is the tail of the parameter group: every
                // remaining slot is ours.
                consumed = p.children.size() - i;
            } else if (after != suffix_at
                       && after != static_cast<std::size_t>(-1)
                       && is_terminator(p.children[after].get())) {
                consumed = after - i;
            } else {
                // Neither a suffix nor a terminator follows the
                // parameter list — this window is not a parameter.
                return {};
            }
        }

        Node& decl_slot = *p.children[index_alive_offset(p, i, 1)];
        auto mpt = build_member_pointer_type(std::move(p.children[i]),
                                             std::move(decl_slot.children[0]),
                                             *p.children[params_at]);
        stamp_member_fn_suffix(*mpt->children[0], suffix);

        auto pd = fresh(NodeKind::ParamDecl, *mpt, *p.children[params_at]);
        pd->children.push_back(std::move(mpt));
        pd->children.push_back(take_member_ptr_name(decl_slot, unary_form));
        return {consumed, std::move(pd)};
    }

private:
    // What may follow one parameter inside the parameter ParenGroup.
    static bool is_terminator(const Node* n) {
        return is_punct(n, PunctuatorId::Comma)
            || is_punct(n, PunctuatorId::Assign);
    }
};

// The RETURN-position sibling of the two declarator families above: a
// FUNCTION whose return type is a function pointer / pointer-to-member-
// function — `int (*pick())(int) { … }`, `int (S::*B())() const;` (#850).
//
// The declarator group differs from `func-pointer-decl` /
// `member-func-pointer-decl` in exactly one place: the name inside the
// `(*…)` slot carries its OWN parameter list, so what sits there is a
// function declarator, not a bare NameRef. Four spellings arrive:
//
//   plain,  empty : ParenExpr {UnaryOp(*, CallExpr(Name, ArgList))}
//   plain,  split : ParenGroup{UnaryOp(*, Name), ParenGroup{params}}
//   member, empty : ParenGroup{Cls, ::, UnaryOp(*, CallExpr(Name, ArgList))}
//   member, split : ParenGroup{Cls, ::, UnaryOp(*, Name), ParenGroup{params}}
//
// Which one arrives is `func-call`'s decision, not a source distinction:
// it folds `pick ( … )` into a CallExpr whenever every element of the
// paren reads as an expression (an empty list, or an all-bare-name list
// like `w(MyC)`), and declines the moment a parameter shows a declarator
// (`b(int n)`), leaving the paren as a sibling ParenGroup. Both readings
// name the same parameters, so both are decoded here.
//
// `out->name` / `out->cls` / `out->args` are slots (NodePtr*) rather
// than raw nodes because the caller moves those children out; moving
// out of a slot never resizes the owning child list, so every other
// slot pointer stays valid.
struct RetFnPtrDeclarator {
    NodePtr* name = nullptr;    // the declarator's NameRef
    NodePtr* cls = nullptr;     // member spelling: the class type
    NodePtr* args = nullptr;    // CallExpr spelling: the ArgList
    Node* params_pg = nullptr;  // split spelling: the parameter ParenGroup
};

bool match_ret_fn_ptr_declarator(Node& d, RetFnPtrDeclarator* out) {
    if (d.kind != NodeKind::ParenExpr && d.kind != NodeKind::ParenGroup) {
        return false;
    }
    std::vector<NodePtr*> kids;
    for (auto& c : d.children) if (c) kids.push_back(&c);
    std::size_t at = 0;
    // Optional `Cls ::` prefix — the pointer-to-member spelling. Only
    // the member forms reach three children, so this cannot mis-fire on
    // the plain split form (whose child 0 is the UnaryOp).
    if (kids.size() >= 3
        && is_type_kind((*kids[0])->kind)
        && is_punct(kids[1]->get(), PunctuatorId::ScopeResolution)) {
        out->cls = kids[0];
        at = 2;
    }
    if (kids.size() <= at) return false;
    Node& unary = **kids[at];
    if (unary.kind != NodeKind::UnaryOp
        || unary.punct_id != PunctuatorId::Star
        || unary.children.size() != 1) return false;
    Node& inner = *unary.children[0];
    if (inner.kind == NodeKind::CallExpr) {
        if (kids.size() != at + 1) return false;
        if (inner.children.size() != 2) return false;
        if (inner.children[0]->kind != NodeKind::NameRef) return false;
        if (inner.children[1]->kind != NodeKind::ArgList) return false;
        // An argument that is NOT type-shaped means the paren really is
        // a call. Decline instead of folding on: `take_param_list_from`
        // drops such an ArgList and would hand back a ZERO-parameter
        // list, silently losing the arity (the #519 hazard, one rung
        // further in).
        for (const auto& a : inner.children[1]->children) {
            if (a && !is_type_kind(a->kind)) return false;
        }
        out->name = &inner.children[0];
        out->args = &inner.children[1];
        return true;
    }
    if (inner.kind == NodeKind::NameRef) {
        if (kids.size() != at + 2) return false;
        const Node* pg = kids[at + 1]->get();
        if (!pg || pg->kind != NodeKind::ParenGroup) return false;
        out->name = &unary.children[0];
        out->params_pg = kids[at + 1]->get();
        return true;
    }
    return false;
}

// The parameter list of the declared function ITSELF. One helper reads
// both spellings: the split form hands `take_param_list_from` its
// ParenGroup directly, the CallExpr form presents the ArgList in the
// ParenGroup shape that helper expects (its ArgList leg, #519, then
// rebuilds the ParamDecls).
NodePtr take_ret_declarator_params(const RetFnPtrDeclarator& d) {
    if (d.params_pg) return take_param_list_from(*d.params_pg);
    Node wrapper;
    wrapper.kind = NodeKind::ParenGroup;
    wrapper.start_loc = (*d.args)->start_loc;
    wrapper.end_loc = (*d.args)->end_loc;
    wrapper.children.push_back(std::move(*d.args));
    return take_param_list_from(wrapper);
}

// Does the trailing `(…)` complete the RETURNED function pointer's
// type? `is_func_param_paren` covers every shape but one: an
// all-unnamed list whose first element is a bare name folds to an
// ArgList rather than a ParamList (#519 again — `int (*a())(MyC, int)`),
// and that helper deliberately rejects an ArgList child. Accept it here
// on the same terms `take_param_list_from` does, i.e. only when every
// element is type-shaped.
bool is_return_params_paren(const Node* pg) {
    if (is_func_param_paren(pg)) return true;
    if (!pg || pg->kind != NodeKind::ParenGroup) return false;
    if (pg->children.size() != 1 || !pg->children[0]) return false;
    const Node& only = *pg->children[0];
    if (only.kind != NodeKind::ArgList || only.children.empty()) return false;
    for (const auto& a : only.children) {
        if (!a || !is_type_kind(a->kind)) return false;
    }
    return true;
}

// `Type (*Name(Params))(RetParams) ;|{…}` → FuncDecl / FuncDef whose
// return type is `PointerType(FunctionType(Type, RetParams))`, and the
// member spelling `Type (Cls::*Name(Params))(RetParams) [cv] ;|{…}`
// whose return type is
// `MemberPointerType(FunctionType(Type, RetParams), Cls)`.
//
// Nothing downstream learns the declarator was written inside-out: the
// emitted node is the ordinary FuncDecl / FuncDef child layout
// (type, name, ParamList, [body]) every other declaration rule builds.
class FuncPointerReturnDeclRule : public Rule {
public:
    std::string_view name() const override {
        return "func-pointer-return-decl";
    }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup;
    }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    std::size_t lookforward() const override { return 8; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const std::size_t decl_at = index_alive_offset(p, i, 1);
        if (decl_at == static_cast<std::size_t>(-1)) return {};
        RetFnPtrDeclarator declr;
        if (!match_ret_fn_ptr_declarator(*p.children[decl_at], &declr)) {
            return {};
        }
        const std::size_t params_at = index_alive_offset(p, i, 2);
        if (params_at == static_cast<std::size_t>(-1)) return {};
        // The parameter-paren gate is what separates this declarator
        // from a call chain: inside a Block, `handler(*get())(x);`
        // presents the same three slots. `func-call` outranks us and
        // claims that shape first, but the gate keeps the rule honest
        // independently of priority.
        if (!is_return_params_paren(p.children[params_at].get())) return {};

        // The suffix belongs to the POINTED-TO function type, not to
        // the function being declared: `int (*p())(int) noexcept` makes
        // the returned pointer's target noexcept. Only the member
        // spelling may carry a cv-/ref-qualifier ([dcl.fct]/7 —
        // `int (*)() const` is ill-formed), so the plain leg absorbs
        // the exception spec alone.
        std::size_t k = index_alive_offset(p, i, 3);
        if (k == static_cast<std::size_t>(-1)) return {};
        MemberFnSuffix suffix;
        k = declr.cls
            ? absorb_member_fn_suffix(p, k, &suffix)
            : absorb_exception_spec(p, k, &suffix.is_noexcept, &suffix.condition);
        if (k == static_cast<std::size_t>(-1)) return {};
        const Node* term = p.children[k].get();
        const bool is_def = term
            && (term->kind == NodeKind::Block
                 || term->kind == NodeKind::TryStmt);
        if (!is_def && !is_punct(term, PunctuatorId::Semicolon)) return {};

        auto params = take_ret_declarator_params(declr);
        auto name = std::move(*declr.name);
        auto ret = declr.cls
            ? build_member_pointer_type(std::move(p.children[i]),
                                        std::move(*declr.cls),
                                        *p.children[params_at])
            : wrap_in_pointer(build_function_type(std::move(p.children[i]),
                                                  *p.children[params_at]));
        // Child 0 is the FunctionType under either wrapper.
        stamp_member_fn_suffix(*ret->children[0], suffix);

        auto rep = fresh(is_def ? NodeKind::FuncDef : NodeKind::FuncDecl,
                         *ret, *p.children[k]);
        rep->children.push_back(std::move(ret));
        rep->children.push_back(std::move(name));
        rep->children.push_back(std::move(params));
        if (is_def) rep->children.push_back(std::move(p.children[k]));
        return {k + 1 - i, std::move(rep)};
    }
};

// ---------------------------------------------------------------------
// #858 — DOUBLY-NESTED function-pointer declarators.
//
// Every rule above decodes ONE level of `(*…)` indirection: the slot
// inside the declarator group must bottom out in a bare NameRef (plus,
// for `func-pointer-return-decl`, that name's own parameter list). A
// declarator whose inner slot is ITSELF a `(*…)` group — a function
// returning a pointer to a function returning a pointer to a function —
// matches none of them:
//
//   int (*(*f())())(int);       // f: fn() -> ptr fn() -> ptr fn(int)->int
//   int (*(*h)())(int) = 0;     // h:      ptr fn() -> ptr fn(int)->int
//
// The rule fixpoint cannot rescue this by folding the inner level
// first and the outer level on a later pass: the inner group carries no
// type of its own — the declaration's base type sits OUTSIDE the
// outermost group and every level's meaning is derived from it — so
// there is no partially-folded tree to hand the next pass. The whole
// declarator has to be decoded in one firing, which is what this rule
// does.
//
// It is a separate rule rather than a recursion bolted into the ones
// above because of how its gate is drawn: it fires only when the
// declarator contains a NESTED grouping paren (`groups >= 2`), which is
// a shape all the single-level rules decline. Their paths — and every
// golden pinned on them — therefore stay untouched.

// One derivation step of a C declarator, recorded OUTERMOST-first:
// either "pointer to what follows" (a `*`) or "function(params)
// returning what follows" (a `(…)` suffix). Replaying the list over the
// declaration's base type reconstructs the declared type, which is
// exactly [dcl.meaning]'s inside-out reading run forwards.
struct DeclStep {
    bool pointer = false;
    NodePtr* params = nullptr;  // !pointer: the ParenGroup / ArgList slot
};

// A decoded declarator: the steps, the terminal name's slot, and how
// many grouping parens the walk descended through (the nesting gate).
struct NestedDecl {
    std::vector<DeclStep> steps;
    NodePtr* name = nullptr;
    int groups = 0;
};

bool decode_declarator(NodePtr& slot, NestedDecl* out, int depth);

// Decode the child SEQUENCE inside one grouping paren. In source terms
// it spells `*`… core `(…)`…, but two earlier rules have usually
// rearranged it:
//
//   * `unary-prefix` folds the prefix `*` onto whatever followed it,
//     producing `UnaryOp(*, core)`. That reading is BACKWARDS for a
//     declarator whose core carries a `(…)` suffix — `* f (int)` means
//     `*(f(int))`, the suffix binding tighter — so the star is flattened
//     back out to a prefix here and re-applied in the correct order.
//   * `func-call` folds `core (…)` into a CallExpr when the paren reads
//     as an argument list; `decode_declarator` unpacks that spelling.
//
// A `*` that neither rule touched (its operand was a declarator group,
// not an expression) survives as a raw TokenPunct — the leading-star
// loop below.
bool decode_group_seq(Node& g, NestedDecl* out, int depth) {
    std::vector<NodePtr*> kids;
    for (auto& c : g.children) if (c) kids.push_back(&c);
    if (kids.empty()) return false;
    std::size_t lo = 0;
    const std::size_t hi = kids.size();
    std::size_t stars = 0;
    while (lo < hi && is_punct(kids[lo]->get(), PunctuatorId::Star)) {
        ++stars;
        ++lo;
    }
    if (lo >= hi) return false;
    NodePtr* core_slot = kids[lo];
    while (*core_slot
           && (*core_slot)->kind == NodeKind::UnaryOp
           && (*core_slot)->punct_id == PunctuatorId::Star
           && (*core_slot)->children.size() == 1
           && (*core_slot)->children[0]) {
        ++stars;
        core_slot = &(*core_slot)->children[0];
    }
    // Everything to the core's right is a parameter list of this level.
    for (std::size_t j = lo + 1; j < hi; ++j) {
        if (!is_return_params_paren(kids[j]->get())) return false;
    }
    for (std::size_t s = 0; s < stars; ++s) {
        out->steps.push_back(DeclStep{true, nullptr});
    }
    // Rightmost suffix is the outermost one (`D (a) (b)` is
    // `(D(a))(b)`), so walk them back to front.
    for (std::size_t j = hi; j-- > lo + 1;) {
        out->steps.push_back(DeclStep{false, kids[j]});
    }
    return decode_declarator(*core_slot, out, depth);
}

// `slot` holds a declarator whose type is whatever the steps recorded so
// far derive from the base type. Descend until the terminal NameRef.
bool decode_declarator(NodePtr& slot, NestedDecl* out, int depth) {
    // The declarator nesting is bounded by the parser's own depth cap;
    // this is a belt-and-braces stop so a malformed tree cannot recurse
    // without end.
    if (depth > 16 || !slot) return false;
    Node& n = *slot;
    if (n.kind == NodeKind::NameRef) {
        out->name = &slot;
        return true;
    }
    if (n.kind == NodeKind::CallExpr) {
        if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
            return false;
        }
        if (n.children[1]->kind != NodeKind::ArgList) return false;
        // A non-type argument means the paren really is a call, not a
        // parameter list — declining keeps `take_param_list_from` from
        // dropping it and silently reporting zero parameters (#519).
        for (const auto& a : n.children[1]->children) {
            if (a && !is_type_kind(a->kind)) return false;
        }
        out->steps.push_back(DeclStep{false, &n.children[1]});
        return decode_declarator(n.children[0], out, depth + 1);
    }
    if (n.kind == NodeKind::ParenExpr || n.kind == NodeKind::ParenGroup) {
        ++out->groups;
        return decode_group_seq(n, out, depth + 1);
    }
    // Arrays (`SubscriptExpr` / trailing `BracketGroup`) and the
    // pointer-to-member spelling (`Cls :: *`) are deliberately not
    // decoded here — the single-level rules own those shapes, and a
    // nested spelling of them has no test coverage to justify the reach.
    return false;
}

// The parameter list a step recorded, from either spelling: a `(…)`
// ParenGroup (`take_param_list_from` reads it directly) or the ArgList
// `func-call` folded an empty / all-type list into, which that helper
// wants presented in the ParenGroup shape (its #519 leg).
NodePtr take_step_params(NodePtr& slot) {
    if (slot->kind != NodeKind::ArgList) return take_param_list_from(*slot);
    Node wrapper;
    wrapper.kind = NodeKind::ParenGroup;
    wrapper.start_loc = slot->start_loc;
    wrapper.end_loc = slot->end_loc;
    wrapper.children.push_back(std::move(slot));
    return take_param_list_from(wrapper);
}

NodePtr wrap_in_function(NodePtr ret, NodePtr param_list) {
    auto fnt = std::make_unique<Node>();
    fnt->kind = NodeKind::FunctionType;
    fnt->start_loc = ret->start_loc;
    fnt->end_loc = param_list->end_loc;
    fnt->children.push_back(std::move(ret));
    fnt->children.push_back(std::move(param_list));
    return fnt;
}

// `Type <nested declarator group> (Params) [= Init] ;|{…}` — the
// doubly-(or-more)-nested member of the family. Emits the ordinary
// VarDecl / FuncDecl / FuncDef layout every other declaration rule
// builds; nothing downstream learns the declarator was written
// inside-out.
class NestedFuncPointerDeclRule : public Rule {
public:
    std::string_view name() const override {
        return "nested-func-pointer-decl";
    }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenExpr || k == NodeKind::ParenGroup;
    }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    std::size_t lookforward() const override { return 8; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const std::size_t decl_at = index_alive_offset(p, i, 1);
        if (decl_at == static_cast<std::size_t>(-1)) return {};
        const std::size_t params_at = index_alive_offset(p, i, 2);
        if (params_at == static_cast<std::size_t>(-1)) return {};
        // Same gate `func-pointer-return-decl` carries: the trailing
        // paren must read as a parameter list, or the three slots are a
        // call chain (`handler(*get())(x);`) rather than a declarator.
        if (!is_return_params_paren(p.children[params_at].get())) return {};

        NestedDecl d;
        if (!decode_declarator(p.children[decl_at], &d, 0)) return {};
        // Fire only on nested groups — at least one grouping paren
        // INSIDE the declarator group — which every single-level rule
        // of the family declines.
        if (d.groups < 2 || !d.name || d.steps.empty()) return {};

        // The exception spec belongs to the innermost pointed-to
        // function type — the one whose parameters are the trailing
        // paren ([dcl.fct]/13).
        std::size_t k = index_alive_offset(p, i, 3);
        if (k == static_cast<std::size_t>(-1)) return {};
        bool spec_noexcept = false;
        NodePtr exception_condition;
        k = absorb_exception_spec(p, k, &spec_noexcept, &exception_condition);
        if (k == static_cast<std::size_t>(-1)) return {};
        std::size_t init_idx = SIZE_MAX;
        if (is_punct(p.children[k].get(), PunctuatorId::Assign)) {
            const Node* init = peek(p, k, 1);
            if (!init || !is_expr_kind(init->kind)) return {};
            init_idx = index_alive_offset(p, k, 1);
            k = index_alive_offset(p, k, 2);
            if (k == static_cast<std::size_t>(-1)) return {};
        }
        const Node* term = p.children[k].get();
        const bool is_def = term
            && (term->kind == NodeKind::Block
                 || term->kind == NodeKind::TryStmt);
        if (!is_def && !is_punct(term, PunctuatorId::Semicolon)) return {};

        // The declared entity is a FUNCTION exactly when the innermost
        // step is a parameter list — that list is the function's own,
        // and everything outside it is its return type. Otherwise the
        // name is a variable and the whole replay is its type.
        const bool declares_fn = !d.steps.back().pointer;
        if (is_def && !declares_fn) return {};
        // `= 0` / `= delete` on the function spelling and a body on the
        // variable spelling are both out of this rule's remit.
        if (init_idx != SIZE_MAX && declares_fn) return {};

        auto acc = build_function_type(std::move(p.children[i]),
                                       *p.children[params_at]);
        acc->is_noexcept = spec_noexcept;
        attach_exception_condition(*acc, std::move(exception_condition));
        const std::size_t replay = d.steps.size() - (declares_fn ? 1 : 0);
        for (std::size_t s = 0; s < replay; ++s) {
            acc = d.steps[s].pointer
                ? wrap_in_pointer(std::move(acc))
                : wrap_in_function(std::move(acc),
                                   take_step_params(*d.steps[s].params));
        }
        auto name = std::move(*d.name);

        if (declares_fn) {
            auto own_params = take_step_params(*d.steps.back().params);
            auto rep = fresh(is_def ? NodeKind::FuncDef : NodeKind::FuncDecl,
                             *acc, *p.children[k]);
            rep->children.push_back(std::move(acc));
            rep->children.push_back(std::move(name));
            rep->children.push_back(std::move(own_params));
            if (is_def) rep->children.push_back(std::move(p.children[k]));
            // Field-by-field rather than the brace form the older rules
            // in this file use: `RuleResult` has four members and the
            // two-element brace leaves `trailing` / `trailing_extra`
            // implicit, which -Wmissing-field-initializers flags.
            RuleResult r;
            r.consumed = k + 1 - i;
            r.replacement = std::move(rep);
            return r;
        }
        auto vd = fresh(NodeKind::VarDecl, *acc, *p.children[k]);
        vd->children.push_back(std::move(acc));
        vd->children.push_back(std::move(name));
        if (init_idx != SIZE_MAX) {
            vd->children.push_back(std::move(p.children[init_idx]));
        }
        RuleResult r;
        r.consumed = k + 1 - i;
        r.replacement = std::move(vd);
        return r;
    }
};

// #1694 — a FUNCTION whose return type is a pointer / reference to
// ARRAY: `int (&ret(int (&a)[3]))[3] { … }`, `int (*pa(int n))[3];`.
//
// [dcl.decl] reads `T ( ptr-ops D1 ) [N]…` inside-out: the parenthesised
// ptr-declarator binds the ptr-operators to the declarator-id, and the
// array suffix outside the parens applies before them, so D1 has type
// "ptr-ops … array of N T". When D1 is `name ( params )` that is exactly
// the ordinary declaration `R name ( params )` with
// R = ptr-ops(ArrayType(T, N)) ([dcl.meaning]; the ops nearest the name
// are the OUTERMOST, so `(*&f())[3]` returns a reference to a pointer).
// This composer performs that reading on the raw skeleton shape
//
//   [Type, *…, ParenGroup{ptr-op+, Name, ParenGroup params}, BracketGroup+]
//
// and hands back `[R, Name, params]` — nothing downstream learns the
// declarator was written inside-out, and the parameter clause then takes
// the SAME path every `R name(…)` clause takes (param-list, the
// reference/pointer-to-array parameter rescue, func-def / func-decl),
// instead of a second decoder here. It has to run in the skeleton:
// once the rule fixpoint reaches the inner group, `func-call` and
// `unary-prefix` have fused `& ret(…)` into an expression, and the
// parameter clause's own `int (&a)[3]` into the subscript of a
// functional cast.
//
// Unambiguous by position: at decl scope a `name(…)` inside declarator
// parens can only be a function declarator (a variable's initializer
// sits OUTSIDE them — `int (&r)[3](x)`), and the left guard keeps the
// window off an initializer that merely looks like it
// (`int v = f (&g(1))[2];`).
// #1846 — the ABSTRACT pointer / reference to ARRAY declarator of a
// type-id in a template argument list: `S<T(&)[N]>`, `dec_t<const
// char(&)[3]>`, `S<int(*)[3]>`, `S<int(&&)[2][3]>`. The run survives the
// skeleton as `[Type, ParenGroup{& | && | *}, BracketGroup…]` — three
// or more nodes in one argument slot — so template-id-typed's
// arg-shape loop bailed, the TemplateId never committed, and the whole
// declaration around it stayed loose tokens (the partial specialisation
// `template<class T, unsigned N> struct dec<T(&)[N]>` was never
// declared, and `f(pair<int, decay_t<const char(&)[3]>>)` never
// existed). Same reasoning as the #1395 function-pointer composers
// beside it: `(&)` / `(&&)` / `(*)` is not a well-formed expression in
// ANY context, so no expression reading competes. Fires only BETWEEN
// template-argument separators (`<` or `,` to the left, `>` / `>>` /
// `,` to the right) and only on bracket groups holding at most one
// node (a folded bound or none), so nothing else is claimed.
class AbstractArrayPtrTemplateArgRule : public Rule {
public:
    std::string_view name() const override {
        return "abstract-array-ptr-template-arg";
    }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override {
        return k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        if (i == 0) return {};
        const Node* prev = peek(p, i, -1);
        if (!is_punct(prev, PunctuatorId::Less)
            && !is_punct(prev, PunctuatorId::Comma)) return {};
        const Node* g = peek(p, i, 1);
        if (!g || g->kind != NodeKind::ParenGroup
            || g->children.size() != 1) return {};
        const Node* op = g->children[0].get();
        const bool is_ptr = is_punct(op, PunctuatorId::Star);
        if (!is_ptr && !is_punct(op, PunctuatorId::Amp)
            && !is_punct(op, PunctuatorId::LogicalAnd)) return {};
        std::vector<Node*> dims;
        int off = 2;
        for (;; ++off) {
            const Node* b = peek(p, i, off);
            if (!b || b->kind != NodeKind::BracketGroup) break;
            if (b->children.size() > 1) return {};
            dims.push_back(p.children[index_alive_offset(p, i, off)].get());
        }
        if (dims.empty()) return {};
        const Node* next = peek(p, i, off);
        if (!is_punct(next, PunctuatorId::Greater)
            && !is_punct(next, PunctuatorId::RightShift)
            && !is_punct(next, PunctuatorId::Comma)) return {};
        // `T (&)[2][3]` is a reference to an array of 2 arrays of 3 T:
        // the LAST bound is innermost.
        std::vector<Node*> inner_first(dims.rbegin(), dims.rend());
        const Node& op_ref = *op;
        NodePtr arr = wrap_in_array_dims(std::move(p.children[i]), inner_first);
        NodePtr rep;
        if (is_ptr) {
            rep = fresh(NodeKind::PointerType, *arr, op_ref);
        } else {
            rep = fresh(NodeKind::ReferenceType, *arr, op_ref);
            // `&` vs `&&` lives only in `punct_id` (CLAUDE.md landmine).
            rep->punct_id = op_ref.punct_id;
        }
        rep->children.push_back(std::move(arr));
        return {index_alive_offset(p, i, off - 1) + 1 - i, std::move(rep)};
    }
};

class ArrayReturnDeclaratorRule : public Rule {
public:
    std::string_view name() const override {
        return "array-return-declarator";
    }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::Root && p.kind != NodeKind::NamespaceBody
            && p.kind != NodeKind::ClassBody) return {};
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        // Left guard: the type must open a declaration. An expression
        // or an operator to its left (`= f (&g(1))[2]`), a `::` of a
        // still-unfolded qualified type, or any other punctuator but a
        // statement end means `t` is not the head of a declaration.
        if (i > 0) {
            const Node* prev = peek(p, i, -1);
            if (prev && is_expr_kind(prev->kind)) return {};
            if (prev && prev->kind == NodeKind::TokenPunct
                && prev->punct_id != PunctuatorId::Semicolon) return {};
        }
        // `int *(&f())[3]` — ptr-operators OUTSIDE the parens belong to
        // the element type ([dcl.meaning]: `T * D1` gives D1 the type
        // "… pointer to T"), so the array is of `int*`. Only `*`: an
        // array of references is ill-formed ([dcl.array]/1).
        int off_g = 1;
        std::vector<std::size_t> elem_stars;
        for (;;) {
            const std::size_t at = index_alive_offset(p, i, off_g);
            if (at == static_cast<std::size_t>(-1)) return {};
            if (!is_punct(p.children[at].get(), PunctuatorId::Star)) break;
            elem_stars.push_back(at);
            ++off_g;
        }
        const std::size_t g_at = index_alive_offset(p, i, off_g);
        if (g_at == static_cast<std::size_t>(-1)) return {};
        Node& g = *p.children[g_at];
        if (g.kind != NodeKind::ParenGroup) return {};
        // Inside the group: ptr-operators, then the declarator-id, then
        // its parameter clause — and nothing else.
        std::vector<const Node*> ops;
        std::size_t name_k = SIZE_MAX, params_k = SIZE_MAX;
        for (std::size_t k = 0; k < g.children.size(); ++k) {
            const Node* c = g.children[k].get();
            if (!c) continue;
            if (name_k == SIZE_MAX
                && (is_punct(c, PunctuatorId::Star)
                    || is_punct(c, PunctuatorId::Amp)
                    || is_punct(c, PunctuatorId::LogicalAnd))) {
                ops.push_back(c);
                continue;
            }
            if (name_k == SIZE_MAX && !ops.empty()
                && (c->kind == NodeKind::NameRef
                    || c->kind == NodeKind::QualifiedName)) {
                name_k = k;
                continue;
            }
            if (name_k != SIZE_MAX && params_k == SIZE_MAX
                && c->kind == NodeKind::ParenGroup) {
                params_k = k;
                continue;
            }
            return {};
        }
        if (ops.empty() || name_k == SIZE_MAX || params_k == SIZE_MAX) {
            return {};
        }
        // The array suffix: one or more `[N]` / `[]`, each holding one
        // already-canonicalised operand (a bound still spelled as several
        // tokens is left alone — see the report's residue).
        std::vector<std::size_t> bg_pos;
        for (int off = off_g + 1; ; ++off) {
            const std::size_t at = index_alive_offset(p, i, off);
            if (at == static_cast<std::size_t>(-1)) break;
            if (p.children[at]->kind != NodeKind::BracketGroup) break;
            bg_pos.push_back(at);
        }
        if (bg_pos.empty()) return {};
        for (auto pos : bg_pos) {
            const Node& bg = *p.children[pos];
            std::size_t live = 0;
            const Node* only = nullptr;
            for (const auto& c : bg.children) {
                if (c) { ++live; only = c.get(); }
            }
            if (live == 0) continue;
            if (live == 1 && is_expr_kind(only->kind)) continue;
            return {};
        }
        // What follows is a function declarator's continuation: a body,
        // `;`, `= delete` / `= 0`, a `noexcept`, or a `try` body.
        const std::size_t after = index_alive_offset(p, bg_pos.back(), 1);
        if (after == static_cast<std::size_t>(-1)) return {};
        const Node* term = p.children[after].get();
        const bool term_ok =
            term->kind == NodeKind::Block || term->kind == NodeKind::TryStmt
            || is_punct(term, PunctuatorId::Semicolon)
            || is_punct(term, PunctuatorId::Assign)
            || is_kw(term, KeywordId::Noexcept)
            || is_kw(term, KeywordId::Try);
        if (!term_ok) return {};

        // Build the return type: the array chain around T (rightmost
        // bracket innermost), then the ptr-operators left to right.
        NodePtr acc = std::move(p.children[i]);
        for (auto at : elem_stars) {
            auto wrap = fresh(NodeKind::PointerType, *acc, *p.children[at]);
            wrap->children.push_back(std::move(acc));
            acc = std::move(wrap);
        }
        for (auto it = bg_pos.rbegin(); it != bg_pos.rend(); ++it) {
            auto& bg = *p.children[*it];
            auto wrap = fresh(NodeKind::ArrayType, *acc, bg);
            wrap->children.push_back(std::move(acc));
            for (auto& c : bg.children) {
                if (c) { wrap->children.push_back(std::move(c)); break; }
            }
            acc = std::move(wrap);
        }
        for (const Node* opp : ops) {
            const Node& op = *opp;
            auto wrap = fresh(is_punct(&op, PunctuatorId::Star)
                                  ? NodeKind::PointerType
                                  : NodeKind::ReferenceType,
                              *acc, *acc);
            // `&` vs `&&` lives only in `punct_id` (CLAUDE.md landmine).
            if (wrap->kind == NodeKind::ReferenceType) {
                wrap->punct_id = op.punct_id;
            }
            wrap->children.push_back(std::move(acc));
            acc = std::move(wrap);
        }
        RuleResult r;
        r.consumed = bg_pos.back() + 1 - i;
        r.replacement = std::move(acc);
        r.trailing = std::move(g.children[name_k]);
        r.trailing_extra.push_back(std::move(g.children[params_k]));
        return r;
    }
};

// `Type (*Name)[N1][N2]... [= Init];` → pointer-to-array.
// `Type (&Name)[N1][N2]... [= Init];` → reference-to-array.
// The inner `(*name)` / `(&name)` has already become
// `ParenExpr(UnaryOp(*/&, NameRef))` by the time we see it.
class ArrayPointerDeclRule : public Rule {
public:
    std::string_view name() const override { return "array-pointer-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenExpr; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::Root || k == NodeKind::NamespaceBody || k == NodeKind::ClassBody || k == NodeKind::Block; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i, 1);
        if (!declarator || declarator->kind != NodeKind::ParenExpr
            || declarator->children.size() != 1) return {};
        const Node& inner = *declarator->children[0];
        if (inner.kind != NodeKind::UnaryOp
            || (inner.punct_id != PunctuatorId::Star
                 && inner.punct_id != PunctuatorId::Amp)
            || inner.children.size() != 1) return {};
        if (inner.children[0]->kind != NodeKind::NameRef) return {};
        const Node* first_bg = peek(p, i, 2);
        if (!first_bg || first_bg->kind != NodeKind::BracketGroup) return {};

        // Collect raw positions of consecutive BracketGroup children
        // (tombstone-safe via index_alive_offset).
        std::vector<std::size_t> bg_pos;
        for (int off = 2; ; ++off) {
            const std::size_t p_at = index_alive_offset(p, i, off);
            if (p_at == static_cast<std::size_t>(-1)) break;
            if (p.children[p_at]->kind != NodeKind::BracketGroup) break;
            bg_pos.push_back(p_at);
        }
        if (bg_pos.empty()) return {};
        for (auto pos : bg_pos) {
            const Node& bg = *p.children[pos];
            if (bg.children.empty()) continue;
            if (bg.children.size() == 1
                && is_expr_kind(bg.children[0]->kind)) continue;
            return {};
        }

        std::size_t k = index_alive_offset(p, bg_pos.back(), 1);
        if (k == static_cast<std::size_t>(-1)) return {};
        std::size_t init_idx = SIZE_MAX;
        if (is_punct(p.children[k].get(), PunctuatorId::Assign)) {
            const Node* init = peek(p, k, 1);
            if (!init || !is_expr_kind(init->kind)) return {};
            init_idx = index_alive_offset(p, k, 1);
            k = index_alive_offset(p, k, 2);
            if (k == static_cast<std::size_t>(-1)) return {};
        }
        // `,` ends this declarator inside a multi-declarator list —
        // `int (*pa)[3] = &arr, n = 1;`. Same split as
        // `func-pointer-decl` above. #567.
        const bool multi = is_punct(p.children[k].get(), PunctuatorId::Comma)
                           && comma_separates_declarators(p, i);
        if (!multi
            && !is_punct(p.children[k].get(), PunctuatorId::Semicolon)) return {};
        NodePtr base_clone;
        std::vector<NodePtr> mods;
        if (multi) {
            base_clone = deep_copy(*p.children[i]);
            mods = clone_leading_decl_modifiers(p, i);
        }

        // Build ArrayType chain from inside out around the element type.
        NodePtr elem = std::move(p.children[i]);
        for (auto it = bg_pos.rbegin(); it != bg_pos.rend(); ++it) {
            auto& bg = *p.children[*it];
            auto wrap = fresh(NodeKind::ArrayType, *elem, bg);
            wrap->children.push_back(std::move(elem));
            if (!bg.children.empty()) {
                wrap->children.push_back(std::move(bg.children[0]));
            }
            elem = std::move(wrap);
        }
        // Wrap in PointerType or ReferenceType per inner op. A
        // ReferenceType MUST carry the `&` / `&&` spelling in
        // `punct_id` — that is the AST-level discriminator the rest of
        // the pipeline reads, and an unstamped node defaults to `&`.
        auto wrap = std::make_unique<Node>();
        wrap->kind = (inner.punct_id == PunctuatorId::Star)
            ? NodeKind::PointerType : NodeKind::ReferenceType;
        if (wrap->kind == NodeKind::ReferenceType) {
            wrap->punct_id = inner.punct_id;
        }
        wrap->start_loc = elem->start_loc;
        wrap->end_loc = elem->end_loc;
        wrap->children.push_back(std::move(elem));

        auto vd = fresh(NodeKind::VarDecl, *wrap, *p.children[k]);
        vd->declaration_continues = multi;
        vd->children.push_back(std::move(wrap));
        // Extract Name from ParenExpr(UnaryOp(_, NameRef)).
        auto name_owned = std::move(
            p.children[index_alive_offset(p, i, 1)]->children[0]->children[0]);
        vd->children.push_back(std::move(name_owned));
        if (init_idx != SIZE_MAX) {
            vd->children.push_back(std::move(p.children[init_idx]));
        }
        RuleResult r;
        r.consumed = k + 1 - i;
        r.replacement = std::move(vd);
        if (multi) emit_multi_decl_tail(r, p, i, k, std::move(mods), std::move(base_clone));
        return r;
    }
};

// `Type (&Name)[N1][N2]...` / `Type (*Name)[N1]...` AS A FUNCTION
// PARAMETER. Same declarator shape as `ArrayPointerDeclRule` above,
// but lives inside the function's ParenGroup (no `;` terminator) and
// emits a `ParamDecl(ReferenceType/PointerType(ArrayType(...)),
// NameRef Name)` instead of a `VarDecl`. Terminator is `,`, `=`
// (default arg), or end-of-ParenGroup. Without this rule, signatures
// like `void f(int (&a)[3])` and `void g(int (*a)[3])` leave the
// `int`, `ParenExpr(UnaryOp(&/*, Name))`, `BracketGroup` siblings
// raw inside the surrounding ParenGroup and `param-list` bails.
class ArrayPointerParamRule : public Rule {
public:
    std::string_view name() const override { return "array-pointer-param"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenExpr; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (p.kind != NodeKind::ParenGroup) return {};
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i, 1);
        if (!declarator || declarator->kind != NodeKind::ParenExpr
            || declarator->children.size() != 1) return {};
        const Node& inner = *declarator->children[0];
        if (inner.kind != NodeKind::UnaryOp
            || (inner.punct_id != PunctuatorId::Star
                 && inner.punct_id != PunctuatorId::Amp)
            || inner.children.size() != 1) return {};
        if (inner.children[0]->kind != NodeKind::NameRef) return {};
        const Node* first_bg = peek(p, i, 2);
        if (!first_bg || first_bg->kind != NodeKind::BracketGroup) return {};

        // Collect consecutive trailing BracketGroups, tombstone-safe.
        std::vector<std::size_t> bg_pos;
        for (int off = 2; ; ++off) {
            const std::size_t p_at = index_alive_offset(p, i, off);
            if (p_at == static_cast<std::size_t>(-1)) break;
            if (p.children[p_at]->kind != NodeKind::BracketGroup) break;
            bg_pos.push_back(p_at);
        }
        if (bg_pos.empty()) return {};
        // Bracket contents: empty (incomplete) or single Expr (size).
        for (auto pos : bg_pos) {
            const Node& bg = *p.children[pos];
            if (bg.children.empty()) continue;
            if (bg.children.size() == 1
                && is_expr_kind(bg.children[0]->kind)) continue;
            return {};
        }

        // After the last bracket, accept end-of-ParenGroup, `,` (next
        // param), or `=` (default-arg). Default-arg payload is left
        // for the surrounding `param-list` to attach.
        std::size_t k = index_alive_offset(p, bg_pos.back(), 1);
        std::size_t consume_until = bg_pos.back();
        if (k != static_cast<std::size_t>(-1)) {
            const Node* term = p.children[k].get();
            if (!is_punct(term, PunctuatorId::Comma)
                && !is_punct(term, PunctuatorId::Assign)) {
                return {};
            }
        }

        // Build ArrayType chain (rightmost-bracket innermost).
        NodePtr elem = std::move(p.children[i]);
        for (auto it = bg_pos.rbegin(); it != bg_pos.rend(); ++it) {
            auto& bg = *p.children[*it];
            auto wrap = fresh(NodeKind::ArrayType, *elem, bg);
            wrap->children.push_back(std::move(elem));
            if (!bg.children.empty()) {
                wrap->children.push_back(std::move(bg.children[0]));
            }
            elem = std::move(wrap);
        }
        // Wrap in PointerType / ReferenceType per the inner declarator.
        // The `&` / `&&` spelling must reach `punct_id`; see the twin
        // site above.
        auto wrap = std::make_unique<Node>();
        wrap->kind = (inner.punct_id == PunctuatorId::Star)
            ? NodeKind::PointerType : NodeKind::ReferenceType;
        if (wrap->kind == NodeKind::ReferenceType) {
            wrap->punct_id = inner.punct_id;
        }
        wrap->start_loc = elem->start_loc;
        wrap->end_loc = elem->end_loc;
        wrap->children.push_back(std::move(elem));

        auto pd = fresh(NodeKind::ParamDecl, *wrap, *p.children[consume_until]);
        pd->children.push_back(std::move(wrap));
        // Extract NameRef from `ParenExpr(UnaryOp(_, NameRef))`.
        auto name_owned = std::move(
            p.children[index_alive_offset(p, i, 1)]->children[0]->children[0]);
        pd->children.push_back(std::move(name_owned));
        return {consume_until + 1 - i, std::move(pd)};
    }
};

// #3151 — is `pg` the parameter clause of a function declarator, in a
// shape `take_param_list_from` reads whole: empty, or one child (no
// tombstone) that is a folded ParamList, a single type, an ArgList of
// types (#519) or the #713 vexing `N* n` silhouette. `allow_bare_name`
// admits a lone NameRef / QualifiedName, which reads as a parameter
// TYPE only after a declarator name (`int g(T)`); in the abstract
// `int (x)` it may be a parenthesised declarator name instead
// ([dcl.ambig.res]/3 needs lookup to decide), so that caller declines.
bool is_function_type_param_clause(const Node* pg, bool allow_bare_name) {
    if (!pg || pg->kind != NodeKind::ParenGroup) return false;
    if (pg->children.empty()) return true;
    if (pg->children.size() != 1 || !pg->children[0]) return false;
    const Node* only = pg->children[0].get();
    if (only->kind == NodeKind::ParamList) return true;
    if (only->kind == NodeKind::NameRef
        || only->kind == NodeKind::QualifiedName) {
        return allow_bare_name;
    }
    if (only->kind == NodeKind::PackExpansion) return false;
    if (is_type_kind(only->kind)) return true;
    if (only->kind == NodeKind::ArgList && !only->children.empty()) {
        for (const auto& a : only->children) {
            if (!a || !is_type_kind(a->kind)) return false;
        }
        return allow_bare_name;
    }
    return is_vexing_param_binop(only);
}

// #3151 — `Type Name(Params)` / `Type (Params)` as a PARAMETER (see
// `FuncPointerParamRule`): `ParamDecl(PointerType(FunctionType(Type,
// Params)) [, Name])`, the [dcl.fct]/5 adjusted type. `name_at` is the
// declarator name's slot, or npos for the abstract form. The
// declarator must end at the group: a `,`, a default argument's `=`,
// or the end of the enclosing list. Anything else (a `noexcept`, a
// trailing return) declines and leaves the tokens as they were.
RuleResult fold_function_type_param(Node& p, std::size_t i,
                                    std::size_t name_at,
                                    std::size_t pg_at) {
    constexpr std::size_t npos = static_cast<std::size_t>(-1);
    if (pg_at == npos) return {};
    // The type must START a parameter-declaration: first in the list,
    // or after a `,` / an attribute. After `=` it is a default
    // argument's expression (`A = A()` is a value-initialised `A`).
    for (std::size_t k = i; k > 0;) {
        const Node* prev = p.children[--k].get();
        if (!prev) continue;
        if (!is_punct(prev, PunctuatorId::Comma)
            && prev->kind != NodeKind::AttributeList) {
            return {};
        }
        break;
    }
    // Inside an unfolded `F<int(int), int>` the `,` separates template
    // arguments, not parameters (the #567 walk).
    if (!comma_separates_declarators(p, i)) return {};
    const std::size_t after = index_alive_offset(p, pg_at, 1);
    if (after != npos) {
        const Node* a = p.children[after].get();
        if (!is_punct(a, PunctuatorId::Comma)
            && !is_punct(a, PunctuatorId::Assign)) {
            return {};
        }
    }
    auto fn_type = build_function_type(std::move(p.children[i]),
                                       *p.children[pg_at]);
    auto ptr = wrap_in_pointer(std::move(fn_type));
    auto pd = fresh(NodeKind::ParamDecl, *ptr, *p.children[pg_at]);
    pd->children.push_back(std::move(ptr));
    if (name_at != npos) {
        NodePtr name = std::move(p.children[name_at]);
        // `void (g)(T)`: the parentheses change nothing here.
        if (name->kind == NodeKind::ParenExpr) {
            NodePtr inner = std::move(name->children[0]);
            name = std::move(inner);
        }
        pd->children.push_back(std::move(name));
    }
    return {pg_at + 1 - i, std::move(pd)};
}

// `Type (*Name)(Params)` AS A FUNCTION PARAMETER — same declarator
// shape as the top-level `func-pointer-decl` rule, but no
// terminating `;` and lives inside a ParenGroup that the outer
// `param-list` rule is about to fold. Fires only when the parent
// is a ParenGroup (param-list context) so we don't clash with the
// top-level rule. Produces `ParamDecl(PointerType(FunctionType(R,
// inner-params)), NameRef Name)` — the standard parameter shape.
class FuncPointerParamRule : public Rule {
public:
    std::string_view name() const override { return "func-pointer-param"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    std::size_t lookforward() const override { return 4; }
    RuleResult apply(Node& p, std::size_t i) const override {
        // Only fire inside a parameter ParenGroup — explicit gate
        // (the dispatcher's parent_kind filter alone isn't enough
        // because cpplet hits this rule earlier than `paren-group`'s
        // child-rules can settle a non-param-context paren).
        if (p.kind != NodeKind::ParenGroup || is_statement_header(p)) return {};
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        const Node* declarator = peek(p, i, 1);
        if (!declarator) return {};
        // #3151 — `Type Name(Params)`: a parameter of FUNCTION type,
        // which [dcl.fct]/5 adjusts to "pointer to" that function type
        // (`int q(int g(int))` declares `q(int (*g)(int))`). Left
        // unfolded, `param-list` met the trailing group after the name
        // and gave up, so the whole definition stayed loose tokens and
        // `q` was undeclared. A `Type Name (` run is no expression, and a
        // direct-initialiser has no place in a parameter; taken only when
        // the group is shaped like a parameter clause and the declarator
        // ends there. Nothing marks the parameter list of a type
        // (`int (*f)(N n())`).
        if (declarator->kind == NodeKind::NameRef
            && !(t->kind == NodeKind::NameRef && t->text.substr(0, 2) == "__")) {
            const std::size_t pg_at = index_alive_offset(p, i, 2);
            if (pg_at == static_cast<std::size_t>(-1)
                || !is_function_type_param_clause(p.children[pg_at].get(),
                                                  /*allow_bare_name=*/true)) {
                return {};
            }
            return fold_function_type_param(
                p, i, index_alive_offset(p, i, 1), pg_at);
        }
        // #3221 — the same with the name in parentheses, `void (g)(T)`.
        // `T(g)(x)` calls the result of a call for a class `T`; a value
        // of a builtin type cannot be called.
        if (p.is_pack && t->kind == NodeKind::BuiltinType
            && declarator->kind == NodeKind::ParenExpr
            && declarator->children.size() == 1
            && declarator->children[0]
            && declarator->children[0]->kind == NodeKind::NameRef) {
            const std::size_t pg_at = index_alive_offset(p, i, 2);
            if (pg_at == static_cast<std::size_t>(-1)) return {};
            const Node& clause = *p.children[pg_at];
            const bool lifted = clause.kind == NodeKind::ParenExpr
                && clause.children.size() == 1 && clause.children[0]
                && (clause.children[0]->kind == NodeKind::NameRef
                    || clause.children[0]->kind == NodeKind::QualifiedName
                    || clause.children[0]->kind == NodeKind::TemplateId);
            if (!lifted
                && !is_function_type_param_clause(&clause,
                                                  /*allow_bare_name=*/true)) {
                return {};
            }
            return fold_function_type_param(
                p, i, index_alive_offset(p, i, 1), pg_at);
        }
        // In a type-id's parameter list, which nothing marks, the same is the
        // type itself: `int(int(char, long), S)`. A list of types is no
        // operand, and only a name or a keyword is followed by `()` in an
        // expression.
        if (!p.is_pack && declarator->kind == NodeKind::ParenGroup
            && !(t->kind == NodeKind::NameRef && t->text.substr(0, 2) == "__")) {
            const Node* before = peek_prev_alive(p, i);
            const Node* after = peek(p, i, 2);
            const Node* only = declarator->children.size() == 1 ? declarator->children[0].get() : nullptr;
            const bool type_only = t->kind == NodeKind::PointerType || t->kind == NodeKind::ReferenceType
                || t->kind == NodeKind::QualifiedType;
            const bool params = declarator->children.empty() ? type_only
                : only && (only->kind == NodeKind::ParamList
                           || (type_only && (only->kind == NodeKind::BuiltinType
                                             || (is_type_kind(only->kind) && !is_expr_kind(only->kind)))));
            if (params && (!before || is_punct(before, PunctuatorId::Comma))
                && (!after || is_punct(after, PunctuatorId::Comma))) {
                auto fn = build_function_type(std::move(p.children[i]), *p.children[index_alive_offset(p, i, 1)]);
                return {index_alive_offset(p, i, 1) + 1 - i, std::move(fn)};
            }
        }
        // The abstract twin, `Type (Params)` (`int q(int (int))`),
        // when the group can only be a parameter clause.
        if (p.is_pack && is_function_type_param_clause(
                             declarator, /*allow_bare_name=*/false)) {
            return fold_function_type_param(
                p, i, static_cast<std::size_t>(-1),
                index_alive_offset(p, i, 1));
        }
        // Three possible shapes the inner declarator `(*Name)` might
        // be in, depending on which earlier rules have settled:
        //   a) raw 2-child ParenGroup: `[TokenPunct(*), NameRef]`
        //   b) post-unary ParenGroup: `[UnaryOp(*, NameRef)]`
        //   c) post-paren-expr ParenExpr: `[UnaryOp(*, NameRef)]`
        // The same three shapes spell a function REFERENCE parameter,
        // `Type (&Name)(Params)`, with `&` in the `*` slot. Unclaimed,
        // `builtin-functional-cast` read `int (&f)` as the call
        // `int(&f)` and the whole function declaration stayed loose
        // tokens (its name undeclared).
        const auto is_decl_op = [](PunctuatorId id) {
            return id == PunctuatorId::Star || id == PunctuatorId::Amp;
        };
        const Node* name_node = nullptr;
        PunctuatorId decl_op = PunctuatorId::Invalid;
        if (declarator->kind == NodeKind::ParenGroup
            && declarator->children.size() == 2
            && declarator->children[0]
            && declarator->children[0]->kind == NodeKind::TokenPunct
            && is_decl_op(declarator->children[0]->punct_id)
            && declarator->children[1]
            && declarator->children[1]->kind == NodeKind::NameRef) {
            name_node = declarator->children[1].get();
            decl_op = declarator->children[0]->punct_id;
        } else if ((declarator->kind == NodeKind::ParenGroup
                     || declarator->kind == NodeKind::ParenExpr)
                    && declarator->children.size() == 1
                    && declarator->children[0]
                    && declarator->children[0]->kind == NodeKind::UnaryOp
                    && is_decl_op(declarator->children[0]->punct_id)
                    && declarator->children[0]->children.size() == 1
                    && declarator->children[0]->children[0]->kind == NodeKind::NameRef) {
            name_node = declarator->children[0]->children[0].get();
            decl_op = declarator->children[0]->punct_id;
        } else {
            return {};
        }
        // `h(&x)(y)` — a call through the result of a call — presents
        // the same three slots inside an ARGUMENT list (`g(h(&x)(y))`),
        // and `&x` is far commoner there than `*p`. Take the reference
        // reading only where no call can sit: a parameter list the
        // prefold silhouette marked (`is_pack`), or a builtin type
        // keyword head (`int (&f)(int)` — a functional cast to `int`
        // can never be called). Any OTHER head may name a callable:
        // `decltype(&f)(&f)(41)` casts to a function pointer and calls
        // it, and a class / alias name has the `h(&x)(y)` reading.
        if (decl_op == PunctuatorId::Amp && !p.is_pack
            && t->kind != NodeKind::BuiltinType) {
            return {};
        }
        const Node* params_pg = peek(p, i, 2);
        if (!params_pg) return {};
        // Accept ParenGroup (raw params) or ParenExpr (single-arg
        // wrapped by paren-expr) for the trailing param list.
        if (params_pg->kind != NodeKind::ParenGroup
            && params_pg->kind != NodeKind::ParenExpr) return {};
        // #2750 — `f(*p)(1)` is the same three slots as a CALL through
        // the result of a call, and the enclosing group need not be a
        // parameter list at all: `if (f(*p)(1) == 0)`,
        // `int k = (f(*p)(1), 5);`. Two shapes no parameter can have:
        //  - a lone EXPRESSION in the trailing group that no
        //    parameter-declaration-clause can fold to — a literal, a
        //    member access, a conditional, or a binary operator other
        //    than `*` / `&` / `&&` — whether `paren-expr` has lifted it
        //    yet or the group is still raw. NOT a `*` / `&` / `&&`
        //    BinaryOp (`(Node* n)`, `(T& n)`, `(T&& n)`), a subscript
        //    (`(Arr[3])`) or a call (`(Arr())`, a function-typed
        //    parameter): each of those is a real parameter clause, and
        //    declining it drops the whole enclosing declaration;
        //  - an operator after the group: a parameter declarator ends at
        //    `,`, `=` (default argument), `...`, `->` (trailing return)
        //    or the closing `)`, never at `==` / `+` / `?`.
        if (params_pg->children.size() == 1 && params_pg->children[0]) {
            const Node* lone = params_pg->children[0].get();
            switch (lone->kind) {
                case NodeKind::IntegerLit: case NodeKind::FloatLit:
                case NodeKind::StringLit: case NodeKind::CharLit:
                case NodeKind::BoolLit: case NodeKind::NullPtrLit:
                case NodeKind::TernaryExpr: case NodeKind::MemberAccess:
                    return {};
                case NodeKind::BinaryOp:
                    if (lone->punct_id != PunctuatorId::Star
                        && lone->punct_id != PunctuatorId::Amp
                        && lone->punct_id != PunctuatorId::LogicalAnd)
                        return {};
                    break;
                default:
                    break;
            }
        }
        if (const Node* after = peek(p, i, 3);
            after && after->kind == NodeKind::TokenPunct) {
            switch (after->punct_id) {
                case PunctuatorId::Comma: case PunctuatorId::Assign:
                case PunctuatorId::Ellipsis: case PunctuatorId::Arrow:
                case PunctuatorId::LeftBracket:
                    break;
                default:
                    return {};
            }
        }

        // `take_param_list_from` reads one child: a list whose elements have
        // still to fold (`N n(), int k`) waits for `param-list`.
        if (!params_group_collapsed(*params_pg)) return {};

        // Build a synthetic ParenGroup for build_function_type when
        // we got a ParenExpr (single-arg) — unwrap.
        auto fn_type = build_function_type(std::move(p.children[i]),
                                             *p.children[index_alive_offset(p, i, 2)]);
        std::size_t consumed = index_alive_offset(p, i, 2) + 1 - i;
        // Optional trailing exception spec — `int (*fp)(int) noexcept`
        // inside a parameter list. Stamped onto the FunctionType per
        // [dcl.fct]/13 so the overload picker can rank fn-ptr arg
        // conversions ([conv.fctptr]). Special-case bare `noexcept`
        // at parent end: `absorb_exception_spec` bails when there's
        // no token after, so we recognise the token ourselves.
        std::size_t after_params = index_alive_offset(p, i, 3);
        if (after_params != static_cast<std::size_t>(-1)) {
            const Node* tok = p.children[after_params].get();
            if (tok && tok->kind == NodeKind::TokenKw
                && tok->keyword_id == KeywordId::Noexcept) {
                std::size_t past = index_alive_offset(p, after_params, 1);
                if (past == static_cast<std::size_t>(-1)) {
                    // Bare `noexcept` at end of parent ParenGroup.
                    fn_type->is_noexcept = true;
                    consumed = after_params + 1 - i;
                } else {
                    bool spec_noexcept = false;
                    NodePtr exception_condition;
                    std::size_t after_spec = absorb_exception_spec(
                        p, after_params, &spec_noexcept, &exception_condition);
                    if (after_spec != static_cast<std::size_t>(-1)
                        && after_spec > after_params) {
                        fn_type->is_noexcept = spec_noexcept;
                        attach_exception_condition(*fn_type, std::move(exception_condition));
                        consumed = after_spec - i;
                    }
                }
            }
        }
        NodePtr ptr;
        if (decl_op == PunctuatorId::Amp) {
            ptr = fresh(NodeKind::ReferenceType, *fn_type, *fn_type);
            ptr->punct_id = PunctuatorId::Amp;  // stamped: CLAUDE.md
            ptr->children.push_back(std::move(fn_type));
        } else {
            ptr = wrap_in_pointer(std::move(fn_type));
        }

        auto pd = fresh(NodeKind::ParamDecl, *ptr, *p.children[index_alive_offset(p, i, 2)]);
        pd->children.push_back(std::move(ptr));
        // Extract the NameRef out of whichever inner shape we matched.
        Node* dec = p.children[index_alive_offset(p, i, 1)].get();
        NodePtr name_owned;
        if (dec->kind == NodeKind::ParenGroup && dec->children.size() == 2) {
            // Raw `[*, NameRef]`.
            name_owned = std::move(dec->children[1]);
        } else {
            // ParenGroup/ParenExpr wrapping UnaryOp(*, NameRef).
            name_owned = std::move(dec->children[0]->children[0]);
        }
        pd->children.push_back(std::move(name_owned));

        return {consumed, std::move(pd)};
    }
};

// `is_func_param_paren`, but tombstone-aware, and only for the shape
// `take_param_list_from` can consume without a null deref (the sole
// alive child must sit at slot 0). The skeleton composer erases a
// consumed slot IN PLACE — `try_apply_at` calls `erase_tomb_range` —
// so `fn<R(A...)>` reaches the enclosing scope as a 2-slot child list
// holding one alive `PackExpansion` and one tombstone. The shared
// helper counts raw slots, so it rejects exactly the pack-expanded
// parameter list this rule exists to fold. #661.
bool is_param_paren_alive_aware(const Node* pg) {
    if (!pg || pg->kind != NodeKind::ParenGroup) return false;
    std::size_t alive = 0;
    for (const auto& c : pg->children) if (c) ++alive;
    if (alive == 0) return true;
    if (alive != 1 || !pg->children[0]) return false;
    const NodeKind k = pg->children[0]->kind;
    return k == NodeKind::ParamList || is_type_kind(k);
}

// May the operand `e` of `R(e)`, a template argument, be taken as a parameter
// of a function type? `int()` may ([temp.arg]/2); `a[2]` and `f(x)` are values
// as well as types by their shape, and only lookup knows.
// But a type parameter of the template head in front of the name whose
// arguments these are, `struct Q<R(A[2])>`, is a type.
bool names_head_type_parameter(const Node& p, std::size_t i, const Node& name) {
    if (name.kind != NodeKind::NameRef) return false;
    for (std::size_t k = i; k-- > 0;) {
        const Node* n = p.children[k].get();
        if (!n) continue;
        if (is_punct(n, PunctuatorId::Semicolon) || n->kind == NodeKind::ClassBody || n->kind == NodeKind::Block)
            return false;
        if (n->kind != NodeKind::TemplateParamList) continue;
        for (const auto& tp : n->children)
            if (tp && tp->kind == NodeKind::TemplateTypeParam)
                for (const auto& c : tp->children)
                    if (c && c->kind == NodeKind::NameRef && c->text == name.text) return true;
        return false;
    }
    return false;
}

bool operand_reads_as_parameter(const Node& p, std::size_t i, const Node& head, const Node* e) {
    if (!e) return false;
    if (e->kind != NodeKind::CallExpr && e->kind != NodeKind::SubscriptExpr) return is_type_kind(e->kind);
    if (!reads_as_type_id(e)) return false;
    // `void(f())` is no value for a template parameter.
    if (head.kind == NodeKind::BuiltinType && head.keyword_id == KeywordId::Void && !head.type_modifiers) return true;
    const Node* base = e;
    while (base->kind == NodeKind::CallExpr || base->kind == NodeKind::SubscriptExpr) base = base->children[0].get();
    return !is_expr_kind(base->kind) || names_head_type_parameter(p, i, *base);
}

// #763 / guard (f) — does the template-argument list opened by the `<`
// at raw index `lt_idx` close on a `>` that a pointer / reference
// DECLARATOR operator immediately follows (`…>* p`, `…>& r`, `…>&& x`)?
//
// This is the ONE position where letting the strict composer decline
// actually loses information: `pointer-type` / `reference-type` /
// `qualified-type-const` are composer-only (#661), so a `*` or `&`
// sitting right after the closing `>` has exactly this pass to be
// claimed. Fold the FunctionType later — in the main fixpoint — and
// the `*` is stranded, the declaration never forms, and every name it
// declares goes missing (the `std::function<IrNodePtr(std::size_t)>*`
// parameter of `lower_collect.cpp`'s `build_body`, #763). Where the
// `>` is NOT followed by a declarator operator, declining costs
// nothing, so guard (e) keeps its veto and today's behaviour stands.
bool arg_list_closes_into_declarator(const Node& p, std::size_t lt_idx) {
    const angle::Match m =
        angle::match_forward(p, lt_idx, angle::kFwdTemplateIdClose);
    if (!m.matched) return false;
    const Node* after = peek_next_alive(p, m.close_idx + 1);
    if (!after || after->kind != NodeKind::TokenPunct) return false;
    return after->punct_id == PunctuatorId::Star
        || after->punct_id == PunctuatorId::Amp
        || after->punct_id == PunctuatorId::LogicalAnd;
}

// Naked function type `R ( params )` used as a template argument —
// `std::function<R(args)>`, `std::is_invocable<R(args)>`, etc. Fires
// only when the trailing context is a `>` / `>>` / `,` punctuator,
// pinning the slot as part of a template-arg-list (`< ... >`); that
// disambiguates from a function declaration `R name(args);` (where a
// NameRef name would sit between Type and the params).
//
// Two instances exist. The default one is registered in the main
// fixpoint, where `func-call` sits AHEAD of it and claims every
// `Name(args)` that reads as a call first — the balance every
// `Buf<compute()>`-style NTTP test depends on. The `strict` one is
// registered in the skeleton composer (#661), which runs before the
// fixpoint and therefore before func-call; it can only fire on a slot
// that is provably the head of a template ARGUMENT holding a
// TYPE-shaped parameter list, so the call reading is never stolen.
class FuncTypeInTemplateArgRule : public Rule {
public:
    explicit FuncTypeInTemplateArgRule(bool strict) : strict_(strict) {}
    std::string_view name() const override { return "func-type-template-arg"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::ParenGroup || k == NodeKind::ParenExpr; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        const Node* pg = peek(p, i, 1);
        bool is_noexcept = false;
        NodePtr exception_condition;
        const std::size_t term_index = absorb_exception_spec(
            p, index_alive_offset(p, i, 2), &is_noexcept, &exception_condition);
        const Node* term = term_index < p.children.size() ? p.children[term_index].get() : nullptr;
        if (!t || !is_type_kind(t->kind)) return {};
        if (!pg) return {};
        // #2873 — an intrinsic's call silhouette is a CALL in every
        // argument position, cv-qualified or not:
        // `sz<int, __underlying_type(S)>` / `sz<const
        // __underlying_type(S)>` name the type the intrinsic yields,
        // never "function taking an `S` returning `__underlying_type`".
        {
            const Node* head = t;
            if (head->kind == NodeKind::QualifiedType
                && !head->children.empty())
                head = head->children.back().get();
            if (head && head->kind == NodeKind::NameRef
                && is_intrinsic_callee_name(head->text)) return {};
        }
        // `(Args..., ...)` may have been folded as a comma fold before
        // its enclosing type-id is known. A pack expansion followed by
        // an ellipsis is a parameter pack plus C varargs here.
        const Node* pack_varargs = nullptr;
        if ((pg->kind == NodeKind::ParenExpr || pg->kind == NodeKind::ParenGroup)
            && pg->children.size() == 1 && pg->children[0]) {
            const Node& fold = *pg->children[0];
            if (fold.kind == NodeKind::FoldExpr && fold.punct_id == PunctuatorId::Comma
                && fold.int_value == 0 && fold.children.size() == 1
                && fold.children[0] && fold.children[0]->kind == NodeKind::PackExpansion
                && fold.children[0]->children.size() == 1 && fold.children[0]->children[0]
                && is_type_kind(fold.children[0]->children[0]->kind))
                pack_varargs = fold.children[0]->children[0].get();
        }
        // #2815 — the slot may be the PATTERN of a pack expansion,
        // `L<void(A)...>` / `L<void(A, int)...>` ([temp.variadic]/5.4):
        // the `...` stays behind for `pack-expansion`, and the token
        // after it closes the slot as `>` / `,` close a plain one.
        if (is_punct(term, PunctuatorId::Ellipsis)) {
            term = peek(p, term_index, 1);
        }
        if (!is_punct(term, PunctuatorId::Greater)
            && !is_punct(term, PunctuatorId::RightShift)
            && !is_punct(term, PunctuatorId::Comma)) return {};
        // #3215 — `bool c = ca < int(cb) > 0;`: the span is a comparison
        // chain (see `comparison_by_operand_after_angle`), and `int(cb)`
        // is a functional cast, not a function type.
        if (is_punct(term, PunctuatorId::Greater)
            && is_punct(peek(p, i, -1), PunctuatorId::Less)) {
            const std::size_t lt = index_alive_offset(p, i, -1);
            if (comparison_by_operand_after_angle(
                    p, index_alive_offset(p, lt, -1), term_index)) return {};
        }
        // A trailing `,` alone does NOT pin a template-arg-list — a
        // multi-declarator list has commas too, and `T a(g), b(g);`
        // (args that are NameRefs, so the paren passes for a param
        // list) would fold `a(g)` into a FunctionType here, stranding
        // the rest of the declaration (#599). Inside a real template-
        // arg-list the slot's LEFT neighbour is the list opener `<` or
        // a previous-arg separator `,`; a declarator's left neighbour
        // is its decl-specifier type. Require the left pin for the
        // comma-terminated case (`>` / `>>` stay as before — they
        // close the list themselves).
        // A `,` on the LEFT is not the pin it looks like either: from
        // the THIRD declarator on, a multi-declarator list surrounds
        // every interior declarator with commas — `T a(g), b(g), c(g);`
        // presents `[, ][NameRef b][ParenGroup(g)][, ]` and passes the
        // #599 guard. Only a `<` opener is self-evident; for a leading
        // `,` demand the enclosing `<` of a template NAME, the same
        // proof the strict instance requires (#700).
        if (is_punct(term, PunctuatorId::Comma)) {
            const Node* prev = i > 0 ? peek(p, i, -1) : nullptr;
            if (is_punct(prev, PunctuatorId::Comma)) {
                const angle::Enclosing e = angle::find_enclosing_angle(
                    p, i, angle::kBackBinaryOpPrecedence);
                if (!e.found
                    || !angle::head_matches(
                            e.head, angle::kHeadNameQualifiedOrTemplateId)) {
                    return {};
                }
            } else if (!is_punct(prev, PunctuatorId::Less)
                       // #2779 — or the `=` of a type template-
                       // parameter's default, `template<typename T =
                       // long(), class V = int>`: a type-id slot, and a
                       // declarator's initializer never follows a
                       // class-key or `typename` and a plain name.
                       && !is_type_param_default_slot(p, i)) {
                return {};
            }
        }
        if (strict_) {
            // (a) The slot must be the HEAD of a template argument —
            //     left neighbour is the list opener `<` or the
            //     previous arg's `,`. Without this, the second operand
            //     of an NTTP expression matches too:
            //     `Buf<compute() + helper()>` presents
            //     `[NameRef helper][ParenGroup][>]` (tests/unit/
            //     tree_interp/nttp_function_call).
            const Node* prev = i > 0 ? peek(p, i, -1) : nullptr;
            if (!is_punct(prev, PunctuatorId::Less)
                && !is_punct(prev, PunctuatorId::Comma)) return {};
            // (b) …and that `<` must belong to a template NAME. The
            //     terminator test alone is a silhouette, not a proof:
            //     `f(a, g(x), b)` presents the same three slots.
            const angle::Enclosing e = angle::find_enclosing_angle(
                p, i, angle::kBackBinaryOpPrecedence);
            if (!e.found
                || !angle::head_matches(
                        e.head, angle::kHeadNameQualifiedOrTemplateId)) {
                return {};
            }
            // (c) A compiler intrinsic takes TYPE arguments in a call
            //     silhouette, so `bool_constant<__is_empty(T)>`
            //     (std/type_traits, every trait) matches this rule
            //     exactly. Those are calls, not function types.
            if (t->kind == NodeKind::NameRef
                && t->text.size() > 2
                && t->text[0] == '_' && t->text[1] == '_') return {};
            // (d) An EMPTY paren carries no type evidence at all, so
            //     `Tmpl<f()>` stays with func-call — [temp.arg]/2 would
            //     read it as a type-id, but cpplet resolves it as a
            //     constant-expression call and the NTTP tests pin that.
            //     The guard is about a NAME head only: when the head is
            //     itself a type that no expression can spell as a
            //     callee — `int`, `const int`, `int*`, `int&` — the
            //     head IS the evidence. `Tmpl<int()>` has no call
            //     reading at all (only the value-initialisation
            //     `int()`, which [temp.arg]/3 resolves to the type-id),
            //     and declining here is lossy rather than late when the
            //     list closes into a declarator operator: the main
            //     fixpoint's `unary-prefix` outranks the fixpoint
            //     instance of this rule and takes `& x` of
            //     `W<int()>& x` before the FunctionType exists, so the
            //     declaration never forms (wave d08).
            const bool head_is_unambiguous_type =
                t->kind == NodeKind::BuiltinType
                || t->kind == NodeKind::QualifiedType
                || t->kind == NodeKind::PointerType
                || t->kind == NodeKind::ReferenceType
                || t->kind == NodeKind::MemberPointerType;
            if (pg->kind == NodeKind::ParenGroup && !head_is_unambiguous_type) {
                bool any_alive = false;
                for (const auto& c : pg->children) if (c) { any_alive = true; break; }
                if (!any_alive) return {};
            }
            // (e) A paren whose sole alive child is a bare NameRef /
            //     QualifiedName is exactly what a CALL argument looks
            //     like — `f(m < a, fn(x) > b)` presents
            //     `[NameRef fn][ParenGroup(x)][> b)]` and guards (a)+(b)
            //     both pass, because the composer runs before func-call
            //     and nothing else defends the comparison reading
            //     (review find, 2026-08-14). Type evidence requires a
            //     shape a call argument cannot be: ParamList,
            //     PackExpansion, BuiltinType, pointer / reference /
            //     array types. The dependent `fn<R(A...)>` shape this
            //     rule exists for arrives as a PackExpansion and keeps
            //     folding; `fn<R(PlainName)>` falls back to the
            //     main-fixpoint instance (pre-#661 behaviour for that
            //     one spelling). A ParenExpr is likewise expression
            //     evidence.
            if (pg->kind == NodeKind::ParenExpr && !pack_varargs) return {};
            {
                const Node* sole = nullptr;
                std::size_t alive = 0;
                for (const auto& c : pg->children)
                    if (c) { ++alive; sole = c.get(); }
                if (alive == 1 && sole
                    && (sole->kind == NodeKind::NameRef
                         || sole->kind == NodeKind::QualifiedName)) {
                    // (f) …with ONE exception, and it needs two
                    //     independent proofs, because the local window
                    //     of `std::function<IrNodePtr(std::size_t)>* p`
                    //     and of `f(m < a, fn(N::x) > b)` is otherwise
                    //     the same three slots (#763):
                    //
                    //     f1. The slot heads the WHOLE list — its left
                    //         neighbour is the `<` opener itself, not a
                    //         previous arg's `,`. The comparison
                    //         reading guard (e) defends structurally
                    //         NEEDS that comma: `f(m < a, fn(x) > b)`
                    //         is two call arguments, and without the
                    //         `,` there is no second argument to end
                    //         the chain with. So this alone puts the
                    //         `call_comparison_args_vs_functype`
                    //         shape out of reach.
                    //     f2. The list closes into a `*` / `&` / `&&`
                    //         DECLARATOR operator, which is the only
                    //         context where deferring to the main
                    //         fixpoint is lossy rather than merely
                    //         late (see
                    //         `arg_list_closes_into_declarator`).
                    //
                    //     Both together leave one theoretical false
                    //     compose: a doubly-chained relational
                    //     expression `m < fn(x) > *b`. That shape
                    //     already misparses on the unmodified base
                    //     (template-id-typed commits on it in the main
                    //     fixpoint), so this cannot regress it.
                    if (!is_punct(prev, PunctuatorId::Less)) return {};
                    if (!arg_list_closes_into_declarator(p, e.lt_idx)) {
                        return {};
                    }
                }
            }
        }

        if (pack_varargs) {
            auto pl = fresh(NodeKind::ParamList, *pg, *pg);
            auto pd = fresh(NodeKind::ParamDecl, *pack_varargs, *pack_varargs);
            pd->is_pack = true;
            pd->children.push_back(deep_copy(*pack_varargs));
            pl->children.push_back(std::move(pd));
            pl->children.push_back(fresh(NodeKind::VariadicEllipsis, *pg, *pg));
            auto fnt = fresh(NodeKind::FunctionType, *t, *pg);
            fnt->is_noexcept = is_noexcept;
            fnt->children.push_back(std::move(p.children[i]));
            fnt->children.push_back(std::move(pl));
            attach_exception_condition(*fnt, std::move(exception_condition));
            return {term_index - i, std::move(fnt), {}, {}};
        }
        // #1565 — `W<void(Sz, Sz)>`, `W<int(Sz, int)>`: a keyword-headed
        // list of two or more operands arrives as one comma expression
        // (the first operand innermost) when no operand carries type
        // evidence of its own. As an expression it would be a functional
        // cast of a non-class type with an expression-list, which is
        // ill-formed ([expr.type.conv]/2, [dcl.init.general]/16.5), so a
        // keyword head with type-shaped operands is the function type —
        // the reading [temp.arg]/2 picks anyway. A class-name head keeps
        // the call reading (`S(a, b)` constructs an `S`), and the
        // resolver rebuilds it when every operand names a type (#1487).
        // In a call's or a condition's parentheses the list is an
        // `ArgList` of the group instead.
        const bool comma_list = pg->kind == NodeKind::ParenExpr
            && pg->children.size() == 1 && pg->children[0]
            && pg->children[0]->kind == NodeKind::CommaExpr;
        const bool arg_list = pg->kind == NodeKind::ParenGroup
            && pg->children.size() == 1 && pg->children[0]
            && pg->children[0]->kind == NodeKind::ArgList
            && pg->children[0]->children.size() >= 2;
        // As in `struct Q<R(A(), int)>` a name that is a type parameter does.
        if ((t->kind == NodeKind::BuiltinType || names_head_type_parameter(p, i, *t))
            && (comma_list || arg_list)) {
            std::vector<const Node*> ops;
            bool ok = true;
            if (arg_list) {
                for (const auto& c : pg->children[0]->children) {
                    if (!c) { ok = false; break; }
                    ops.push_back(c.get());
                }
            } else {
                collect_comma_operands(pg->children[0].get(), ops);
            }
            for (const Node* op : ops) {
                if (!(t->kind == NodeKind::BuiltinType ? reads_as_type_id(op)
                                                       : operand_reads_as_parameter(p, i, *t, op))
                    || op->kind == NodeKind::PackExpansion) ok = false;
            }
            if (ok) {
                auto pl = fresh(NodeKind::ParamList, *pg, *pg);
                for (const Node* op : ops) {
                    auto pd = fresh(NodeKind::ParamDecl, *op, *op);
                    pd->children.push_back(take_type_id(deep_copy(*op)));
                    pl->children.push_back(std::move(pd));
                }
                auto fnt = fresh(NodeKind::FunctionType, *t, *pg);
                fnt->is_noexcept = is_noexcept;
                fnt->children.push_back(std::move(p.children[i]));
                fnt->children.push_back(std::move(pl));
                attach_exception_condition(*fnt, std::move(exception_condition));
                return {term_index - i, std::move(fnt), {}, {}};
            }
        }
        if (pg->kind == NodeKind::ParenGroup) {
            if (!is_param_paren_alive_aware(pg)) return {};
            auto fn_type = build_function_type(std::move(p.children[i]),
                                                 *p.children[index_alive_offset(p, i, 1)]);
            fn_type->is_noexcept = is_noexcept;
            attach_exception_condition(*fn_type, std::move(exception_condition));
            return {term_index - i, std::move(fn_type), {}, {}};
        }
        // #3081 — `Fn<int(N* p)>`: a sole named pointer / reference
        // parameter of a bare-name type arrives lifted to the #713
        // vexing `ParenExpr(BinaryOp(*, N, p))`. In a template argument
        // the type-id reading wins ([temp.arg]/2) and a named parameter
        // does not change the function type ([dcl.fct]/5);
        // `take_param_list_from` decodes exactly this shape (#2822).
        if (is_vexing_param_paren_expr(pg)) {
            auto fn_type = build_function_type(std::move(p.children[i]),
                                                 *p.children[index_alive_offset(p, i, 1)]);
            fn_type->is_noexcept = is_noexcept;
            attach_exception_condition(*fn_type, std::move(exception_condition));
            return {term_index - i, std::move(fn_type), {}, {}};
        }
        // Single-arg case: `(SingleType)` got lifted by paren-expr to
        // `ParenExpr(NameRef/QualifiedName/…)`. If the wrapped operand
        // is type-shaped, treat it as one unnamed ParamDecl.
        if (pg->kind == NodeKind::ParenExpr
            && pg->children.size() == 1
            && (is_type_kind(pg->children[0]->kind)
                || ((!is_expr_kind(t->kind) || names_head_type_parameter(p, i, *t))
                    && operand_reads_as_parameter(p, i, *t, pg->children[0].get())))) {
            // Build ParamList around the lifted Type.
            auto pl = fresh(NodeKind::ParamList, *pg, *pg);
            auto pd = fresh(NodeKind::ParamDecl,
                              *pg->children[0], *pg->children[0]);
            pd->children.push_back(take_type_id(std::move(p.children[index_alive_offset(p, i, 1)]->children[0])));
            pl->children.push_back(std::move(pd));
            auto fnt = std::make_unique<Node>();
            fnt->kind = NodeKind::FunctionType;
            fnt->is_noexcept = is_noexcept;
            fnt->start_loc = t->start_loc;
            fnt->end_loc = pg->end_loc;
            fnt->children.push_back(std::move(p.children[i]));
            fnt->children.push_back(std::move(pl));
            attach_exception_condition(*fnt, std::move(exception_condition));
            return {term_index - i, std::move(fnt), {}, {}};
        }
        // `val<int(ar[2])>`, `X<int(S[2])>`: a cast until the resolver has
        // looked the name up.
        if (!strict_ && !is_noexcept && t->kind == NodeKind::BuiltinType && pg->kind == NodeKind::ParenExpr
            && pg->children.size() == 1 && pg->children[0]
            && (pg->children[0]->kind == NodeKind::CallExpr || pg->children[0]->kind == NodeKind::SubscriptExpr)) {
            auto cast = fresh(NodeKind::CallExpr, *t, *pg);
            auto args = fresh(NodeKind::ArgList, *pg, *pg);
            args->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]->children[0]));
            cast->children.push_back(std::move(p.children[i]));
            cast->children.push_back(std::move(args));
            return {term_index - i, std::move(cast), {}, {}};
        }
        return {};
    }

private:
    bool strict_;
};

}  // namespace

RulePtr make_func_pointer_decl_rule() {
    return std::make_unique<FuncPointerDeclRule>();
}
RulePtr make_func_pointer_type_rule() {
    return std::make_unique<FuncPointerTypeRule>(/*composer=*/false);
}
RulePtr make_func_pointer_type_composer_rule() {
    return std::make_unique<FuncPointerTypeRule>(/*composer=*/true);
}
RulePtr make_func_pointer_return_type_rule() {
    return std::make_unique<FuncPointerReturnTypeRule>();
}
RulePtr make_func_pointer_param_rule() {
    return std::make_unique<FuncPointerParamRule>();
}
RulePtr make_member_func_pointer_decl_rule() {
    return std::make_unique<MemberFuncPointerDeclRule>();
}
RulePtr make_member_func_pointer_type_rule() {
    return std::make_unique<MemberFuncPointerTypeRule>(/*composer=*/false);
}
RulePtr make_member_func_pointer_type_composer_rule() {
    return std::make_unique<MemberFuncPointerTypeRule>(/*composer=*/true);
}
RulePtr make_member_func_pointer_param_rule() {
    return std::make_unique<MemberFuncPointerParamRule>();
}
RulePtr make_func_pointer_return_decl_rule() {
    return std::make_unique<FuncPointerReturnDeclRule>();
}
RulePtr make_nested_func_pointer_decl_rule() {
    return std::make_unique<NestedFuncPointerDeclRule>();
}
RulePtr make_array_pointer_decl_rule() {
    return std::make_unique<ArrayPointerDeclRule>();
}
RulePtr make_abstract_array_ptr_template_arg_rule() {
    return std::make_unique<AbstractArrayPtrTemplateArgRule>();
}
RulePtr make_array_return_declarator_rule() {
    return std::make_unique<ArrayReturnDeclaratorRule>();
}
RulePtr make_array_pointer_param_rule() {
    return std::make_unique<ArrayPointerParamRule>();
}
RulePtr make_func_type_template_arg_rule() {
    return std::make_unique<FuncTypeInTemplateArgRule>(/*strict=*/false);
}
RulePtr make_func_type_template_arg_composer_rule() {
    return std::make_unique<FuncTypeInTemplateArgRule>(/*strict=*/true);
}
