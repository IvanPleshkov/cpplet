#include "parser/rules/all.h"
#include "parser/pending_operand.h"
#include "parser/rule_helpers.h"
#include "semantics/declaration.h"

#include <vector>

using namespace rules;

namespace {

// `Type [Name] [= Expr] [, Type [Name] [= Expr]]*` inside a ParenGroup →
// `ParamList` of `ParamDecl`s. The parameter name is optional —
// `(const T&)`, `(int, double)` are valid signatures for declarations
// and member functions whose body doesn't use the params. Fires only
// when the ParenGroup's first child is a type-shaped node. The optional
// `= Expr` is the default argument; semantics handles missing-default-
// after-defaulted rules.
class ParamListRule : public Rule {
public:
    std::string_view name() const override { return "param-list"; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (i != 0) return {};
        const Node* first = peek(p, 0);
        if (!first) return {};
        // CB-208 — advance `jj` past any tombstone slots so the
        // comma-checks and slot-start lookups land on a live child.
        // Tombstones appear in the middle of an unparsed param list
        // when `binary-op` fuses an inner sub-expression of a
        // default-arg (e.g. `get99()` → CallExpr, `1+1` → BinaryOp,
        // `H()` → CallExpr) and the consumed `(`, `)`, `+`, `1`,
        // etc. positions get nulled. Without skipping, the 2-arg
        // raw `peek(p, j)` reads a tombstone, sees `null`, and the
        // post-slot comma check at line ~287 breaks the loop early —
        // the rule then rejects because of the trailing live
        // children. Use this only for sibling-walk advancement; slot
        // indices (`slot.type` / `slot.name` / `slot.init`) stay
        // RAW so the post-loop ParamList build reads the correct
        // positions.
        auto skip_tombs = [&](std::size_t& jj) {
            while (jj < p.children.size() && !p.children[jj]) ++jj;
        };
        // Bare `(...)` — a no-named-param variadic function. Produce
        // a ParamList containing only a VariadicEllipsis marker.
        if (is_punct(first, PunctuatorId::Ellipsis)
            && p.children.size() == 1) {
            auto list = fresh(NodeKind::ParamList, *first, *first);
            list->children.push_back(fresh(NodeKind::VariadicEllipsis,
                                            *first, *first));
            return {1, std::move(list)};
        }
        // Accept a leading `[[ … ]]` AttributeList — the param-loop
        // below also handles per-param attributes, but this check
        // gates the initial bail-out shape detection. Also accept
        // `ThisExpr` (C++23 P0847 explicit object parameter — the
        // leaf `this-expr` rule folded the leading `this` keyword
        // before this rule runs).
        // A pre-formed `ParamDecl` is acceptable too — happens when
        // `func-pointer-param` has already folded the
        // `[Type, ParenExpr(*fp), ParenGroup(args)]` shape inside
        // the ParenGroup into a single `ParamDecl(PointerType(
        // FunctionType(...)), Name)`. The loop below carries the
        // pre-folded ParamDecl through unmodified, except that it
        // attaches a trailing `= default-arg` — the pre-folding rules
        // all stop at the `=` and leave that payload for us (#849).
        if (first->kind != NodeKind::AttributeList
            && first->kind != NodeKind::ThisExpr
            && first->kind != NodeKind::ParamDecl
            && !is_type_kind(first->kind)) return {};

        // `fuse` names a `BinaryOp(=, …)` sibling that `binary-op`
        // formed before this rule ran and whose two operands supply
        // this slot's [name +] init. It is recorded, NOT split, while
        // the walk is still able to reject: an in-place split loses
        // the `=` token, and if a LATER slot then makes the rule bail
        // (its type spans several tokens and hasn't folded yet — e.g.
        // `int a = 1, const char* b = 0` on the pass where `const
        // char *` is still three siblings), the next parser pass sees
        // a slot whose default lost its `=` marker and can never fold
        // the list again. The split happens once, in the commit phase
        // below, when the whole list is known to match.
        struct ParamSlot {
            std::size_t type, name, init;
            bool is_pack; bool is_this;
            std::size_t fuse; bool fuse_carries_type;
        };
        constexpr std::size_t kNoFuse = static_cast<std::size_t>(-3);
        constexpr std::size_t kNoName = static_cast<std::size_t>(-1);
        constexpr std::size_t kNoInit = static_cast<std::size_t>(-2);
        std::vector<ParamSlot> slots;
        // #988 — set when an unnamed bare-NameRef / QualifiedName slot
        // was accepted only on the promise that SOME slot in the list
        // carries a declarator name (checked once, after the walk).
        bool needs_named_slot = false;
        std::size_t name_expansions = 0;
        std::size_t ellipsis_name = kNoName;
        // `int...`, `A......`: a type and a C ellipsis without a comma, which no argument is.
        bool closing_ellipsis = false;
        bool built_in_and_ellipsis = false;
        std::size_t j = 0;
        while (j < p.children.size()) {
            // Skip leading `[[ … ]]` attributes for this param —
            // `void f([[maybe_unused]] int x)`. The attribute is
            // discarded for now (parse-only support).
            while (j < p.children.size()
                   && peek(p, j)
                   && peek(p, j)->kind == NodeKind::AttributeList) {
                ++j;
            }
            // C++23 P0847 explicit object parameter: `this Type Name`
            // is only valid as the FIRST parameter. The leaf `this-
            // expr` rule already folded the `this` keyword into a
            // `ThisExpr` by the time param-list runs, so we match
            // against that shape. The ParamDecl gets `keyword_id =
            // This` so `lower_lambdas` (for lambda explicit-object-
            // params) can lower it into a `self` local of closure-
            // class type.
            bool is_this = false;
            if (slots.empty()
                && peek(p, j)
                && peek(p, j)->kind == NodeKind::ThisExpr) {
                is_this = true;
                ++j;
            }
            const Node* t = peek(p, j);
            // Pre-folded ParamDecl (from `func-pointer-param` etc.):
            // treat the existing ParamDecl as a complete slot. The
            // post-loop ParamList build sees a slot whose `type`
            // index points at a ParamDecl and copies it through.
            if (t && t->kind == NodeKind::ParamDecl) {
                ParamSlot slot{j, kNoName, kNoInit, false, is_this,
                               kNoFuse, false};
                ++j;
                skip_tombs(j);
                // #849 — a default argument may follow a pre-folded
                // ParamDecl: `void f(int (*p)(int) = h)`. All three
                // declarator families that pre-fold a slot
                // (`func-pointer-param`, `member-func-pointer-param`,
                // `array-pointer-param` / `array-ref-param`) stop AT
                // the `=` and leave the payload here for us. Same
                // shape test as the raw-declarator path below: the
                // default must already be one folded Expr node — that
                // is what bounds the expression (an unparenthesised
                // comma can never be inside it, and `f(1, 2)` / `{1,
                // 2}` have folded into a single CallExpr / InitList by
                // then). If it hasn't folded yet, break: the trailing-
                // alive-children check rejects the whole match and a
                // later pass retries with a settled tree.
                if (j < p.children.size()
                    && is_punct(peek(p, j), PunctuatorId::Assign)) {
                    const Node* e = peek(p, j, 1);
                    if (!e || !is_expr_kind(e->kind)) break;
                    slot.init = index_alive_offset(p, j, 1);
                    j = slot.init + 1;
                    skip_tombs(j);
                }
                slots.push_back(slot);
                if (j >= p.children.size()) break;
                if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
                ++j;
                skip_tombs(j);
                continue;
            }
            // CB-194 — generic `binary-op` may have grabbed an
            // unnamed defaulted param like `memory_order =
            // memory_order_seq_cst` before param-list ran,
            // producing a `BinaryOp(=, NameRef-type, NameRef-init)`
            // at the slot's first position. Record the fused node
            // as this slot's type + init (the commit phase splits
            // it) and continue with the next comma — the loop's
            // regular name/init path would otherwise mistake the
            // init NameRef for the param
            // name. Only fire when the surrounding ParenGroup
            // is is_pack-marked (unambiguous function-declarator
            // context).
            if (t && t->kind == NodeKind::BinaryOp
                && t->punct_id == PunctuatorId::Assign
                && t->children.size() == 2
                && t->children[0] && t->children[1]
                && is_type_kind(t->children[0]->kind)
                && is_expr_kind(t->children[1]->kind)
                && p.is_pack) {
                ParamSlot slot{j, kNoName, kNoInit, false, is_this,
                               j, /*fuse_carries_type=*/true};
                j += 1;
                slots.push_back(slot);
                if (j >= p.children.size()) break;
                if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
                ++j;
                continue;
            }
            if (!t || !is_type_kind(t->kind)) break;
            // `f(v<int>, w<int>)` with variable or function templates:
            // arguments. A concept may stand before `auto`.
            if (is_value_template_id(t)
                && !(peek(p, j, 1) && peek(p, j, 1)->kind == NodeKind::BuiltinType)) return {};
            // CB-183 — `PackExpansion(<expr>)` is an expression-pack
            // (call-site arg expand `f(args...)` or
            // `f(static_cast<Args&&>(args)...)`), NOT a parameter-pack
            // type. Reject so the surrounding `(arg, arg_pack...)`
            // ParenGroup keeps its call-arg interpretation. Without
            // this filter the param-list rule mis-claimed bodies like
            // `any(in_place_type<T>, static_cast<Args&&>(args)...)`
            // as a ParamList(ParamDecl, ParamDecl pack).
            if (t->kind == NodeKind::PackExpansion
                && !t->children.empty() && t->children[0]) {
                const NodeKind inner_k = t->children[0]->kind;
                if (!is_type_kind(inner_k)) break;
                const Declaration* const known = t->children[0]->resolved_decl;
                if (!p.is_pack && (inner_k == NodeKind::NameRef || inner_k == NodeKind::QualifiedName)
                    && !(known && known->kind == DeclKind::TemplateParam)) ++name_expansions;
            }
            ParamSlot slot{j, kNoName, kNoInit, false, is_this,
                           kNoFuse, false};
            j += 1;
            // `Concept auto Name` (abbreviated function template) —
            // detect when the type slot is a bare NameRef followed by
            // `BuiltinType auto`. Synthesise a `ConstrainedAutoType`
            // in-place so the rest of the loop sees a normal
            // `Type Name` shape and the abbreviated-templates pass
            // can recognise the constrained form.
            if (t->kind == NodeKind::NameRef
                && j < p.children.size()
                && peek(p, j)   // slot j may be a tombstone (#314)
                && peek(p, j)->kind == NodeKind::BuiltinType
                && peek(p, j)->keyword_id == KeywordId::Auto) {
                auto synth = fresh(NodeKind::ConstrainedAutoType,
                                    *t, *peek(p, j));
                synth->children.push_back(std::move(p.children[slot.type]));
                // We won't actually consume the BuiltinType auto child
                // — record the slot.type position pointing at the
                // synthesised wrapper. The auto sibling at `j` is
                // discarded; we mutate p.children[slot.type] to hold
                // the synthesised wrapper.
                p.children[slot.type] = std::move(synth);
                // Erase the now-orphan `auto` token at index j so the
                // loop's subsequent indexing stays correct.
                p.children.erase(p.children.begin() + j);
            }
            // Optional `...` between the type and the name — function
            // parameter pack (`Args... args` / `T... ts`).
            if (j < p.children.size()
                && is_punct(peek(p, j), PunctuatorId::Ellipsis)) {
                slot.is_pack = true;
                ++j;
            }
            if ((slot.is_pack || t->kind == NodeKind::PackExpansion) && names_no_pack(t)
                && !peek(p, j)) {
                slot.is_pack = false;
                slots.push_back(slot);
                closing_ellipsis = built_in_and_ellipsis = true;
                break;
            }
            if (is_punct(peek(p, j), PunctuatorId::Ellipsis)) closing_ellipsis = true;
            // Optional name slot. Two shapes:
            //   1. Bare `NameRef` — simple `Type Name`.
            //   2. Pre-fused `BinaryOp(=, NameRef, Expr)` — when the
            //      generic `binary-op` rule grabbed `Name = default`
            //      before `param-list` got to it. This happens for
            //      defaulted params like `Type name = Allocator()` —
            //      the `=` joined Name and the CallExpr before we ran.
            //      Record it as the slot's `fuse`; the commit phase
            //      splits it into NameRef → name, Expr → init.
            const Node* maybe_name = peek(p, j);
            if (maybe_name && maybe_name->kind == NodeKind::NameRef) {
                slot.name = j;
                ++j;
            } else if (maybe_name
                        && maybe_name->kind == NodeKind::BinaryOp
                        && maybe_name->punct_id == PunctuatorId::Assign
                        && maybe_name->children.size() == 2
                        && maybe_name->children[0]
                        && maybe_name->children[0]->kind == NodeKind::NameRef
                        && maybe_name->children[1]) {
                // Record the fused node; the commit phase splits it
                // into the ParamDecl's name and init children.
                slot.fuse = j;
                j += 1;
            } else if (maybe_name
                       && maybe_name->kind == NodeKind::PackExpansion
                       && maybe_name->children.size() == 1
                       && maybe_name->children[0]
                       && maybe_name->children[0]->kind == NodeKind::NameRef) {
                // `T name...` is a named parameter followed by a C
                // ellipsis, not a parameter pack (`T... name`), and
                // `T... name...` is a pack and the ellipsis. The
                // skeleton may already have folded `name...`.
                slot.name = j;
                ellipsis_name = j;
                ++j;
                skip_tombs(j);
                slots.push_back(slot);
                break;
            } else if ((t->kind == NodeKind::NameRef
                        || t->kind == NodeKind::QualifiedName)
                       && !slot.is_pack) {
                // #988 — a `QualifiedName` slot with no declarator name
                // is exactly as ambiguous as the bare-NameRef case
                // below: `g(B::a, B::b)` (two qualified-id CALL
                // ARGUMENTS) has the same silhouette as `void g(B::T,
                // B::U)` (two unnamed qualified-id PARAMETER TYPES).
                // Before this rule also gated on QualifiedName the
                // call form was folded into a ParamList, `func-call`
                // never fired, and the whole statement stayed raw
                // tokens (Placeholder at lowering). The guards below
                // — `p.is_pack` (close_frame proved a function-
                // declarator left-context), a raw `=` default, a prior
                // NAMED slot — keep every genuine declaration folding.
                // CB-240 — a bare NameRef immediately followed by `=`
                // in a single-"param" ParenGroup that is NOT a
                // function-declarator (`!p.is_pack`) is overwhelmingly a
                // parenthesised assignment `(var = expr)`, not an
                // unnamed defaulted parameter `(Type = default)`. The
                // CB-163 `has_default_eq` signal below treats the raw
                // `=` as a param-list marker (true vs a call-arg list,
                // which never holds a raw `=`) but mis-fires on the
                // assignment. Defer so `binary-op` forms the assignment.
                // Real unnamed-defaulted single params with a bare-name
                // type are vanishingly rare and live in is_pack-marked
                // declarator ParenGroups; multi-param lists (a comma)
                // and defaults after a NAMED param are unaffected.
                //
                // #2699 — the same holds WITH a comma when every
                // comma-separated segment keeps that expression
                // silhouette: a bare name alone or a bare name followed
                // by `=` — `(t = t + 1, t)`, `(a = 1, b = 2)`. Read as
                // parameters that is a list of UNNAMED bare-name-typed
                // parameters, nothing in it a declarator name or a
                // type-only shape, in a ParenGroup close_frame did not
                // prove a function declarator; read as an expression it
                // is a comma expression whose operands are assignments.
                // The raw `=` is then no default-argument marker, so
                // defer to `binary-op` / the comma fold exactly as the
                // one-operand form does. One segment that is anything
                // else (`int a`, `T x = 0`, a builtin type) keeps the
                // parameter reading.
                //
                // Not deferred when close_frame stamped the group
                // `paren_decl_ambiguous` — the `T n(` / `T* n(` left
                // context, where only lookup decides ([dcl.ambig.res]):
                // block-scope `int g(A = A{}, B = B{});` is a FUNCTION
                // declaration and must stay one. The price is that
                // `S s(a, b = 2);` / `T n(a = 1, b);` (an object
                // direct-initialised with a comma expression) keep
                // main's parameter reading there; deciding that shape
                // needs lookup of the names in the group — a follow-up.
                if (!p.is_pack
                    && is_punct(peek(p, j), PunctuatorId::Assign)) {
                    bool has_comma = false;
                    bool all_expr_shaped = true;
                    bool seg_start = true;
                    for (std::size_t z = 0; z < p.children.size(); ++z) {
                        const Node* c = p.children[z].get();
                        if (!c) continue;  // tombstone (#314)
                        if (is_punct(c, PunctuatorId::Comma)) {
                            has_comma = true;
                            seg_start = true;
                            continue;
                        }
                        if (!seg_start) continue;
                        seg_start = false;
                        if (c->kind != NodeKind::NameRef
                            && c->kind != NodeKind::QualifiedName) {
                            all_expr_shaped = false;
                            continue;
                        }
                        const Node* after = nullptr;
                        for (std::size_t y = z + 1;
                             y < p.children.size(); ++y) {
                            if (p.children[y]) {
                                after = p.children[y].get();
                                break;
                            }
                        }
                        if (after
                            && !is_punct(after, PunctuatorId::Comma)
                            && !is_punct(after, PunctuatorId::Assign)) {
                            all_expr_shaped = false;
                        }
                    }
                    if (!has_comma
                        || (all_expr_shaped && !p.paren_decl_ambiguous)) {
                        return {};
                    }
                }
                // Bare NameRef as the "type" with no following name is
                // indistinguishable from a single-identifier argument
                // (`f(x)`). Stay out of that interpretation — let the
                // surrounding context (CallExpr) claim it.
                //
                // Exception: when we've already accepted at least one
                // prior slot that had a NAME (`Type Name`), the parent
                // ParenGroup can't be a CallExpr's arg list — a real
                // call-arg is a single Expr per slot, never `Expr1
                // Expr2`. An unnamed NameRef-type tail like
                // `(int a, fmt)` legitimately closes the second param.
                // Without this exception, multi-arg overloads with an
                // unnamed class/enum-typed trailing param silently
                // lose that param — `from_chars(..., double&,
                // chars_format)` collapsed to `from_chars(..., double&)`.
                // Restricted to "prior slot had a name" so call-shape
                // intrinsics like `__builtin_bit_cast(int, x)` stay
                // claimed by CallExpr. CB-134.
                //
                // CB-163 — when the bare NameRef resolves to a
                // template type-parameter (`template<class T>
                // void f(T, int=0)`), it's unambiguously a type
                // in this position; no call-arg interpretation
                // is possible. Skip the "wait for prior named
                // slot" guard so the first unnamed `T` param
                // doesn't break the whole param-list fold.
                // The resolver hasn't run at parser time so
                // `resolved_decl` is null; fall back to a
                // forward-scan signal: if any other sibling in
                // the ParenGroup is a clear type-shape (BuiltinType
                // / PointerType / ReferenceType / etc.), this can't
                // be a call's ArgList (call args are Expr-kind).
                const bool t_is_template_type_param = t->resolved_decl
                    && t->resolved_decl->kind == DeclKind::TemplateParam;
                // CB-163 — look for a default-init `=` punctuator
                // sibling. Call argument lists never contain a raw
                // `=` (designated-init uses a `DesignatedInit` node,
                // not a bare `=`), so its presence is an unambiguous
                // signal that we're in a function-declaration param
                // list. Without this signal, widening to any
                // BuiltinType sibling would also claim type-trait
                // intrinsic calls like `__builtin_bit_cast(int, f)`
                // where the second arg `f` is a NameRef expression.
                bool has_default_eq = false;
                if (!t_is_template_type_param) {
                    for (std::size_t z = 0; z < p.children.size(); ++z) {
                        const Node* s = p.children[z].get();
                        if (s && s->kind == NodeKind::TokenPunct
                            && s->punct_id == PunctuatorId::Assign) {
                            has_default_eq = true; break;
                        }
                    }
                }
                // CB-178 — `p.is_pack` is set by `close_frame` when
                // the ParenGroup's left context is an unambiguous
                // function-declarator shape (`Type Name (`). Bare-
                // NameRef-as-type params are then unambiguously
                // params, not call-arg identifiers, even with no
                // prior named slot. Without this, `bool f(O, O)` on
                // a class-template method dropped the method entirely
                // because the rule bailed at the first unnamed slot.
                //
                // #988 — the check is DEFERRED to after the loop
                // instead of breaking here. Breaking looked only at
                // PRIOR slots, so `(unnamed, named)` — e.g. std/new's
                // `operator new[](std::size_t, void* p)`, whose
                // `OperatorName` head leaves the ParenGroup without
                // `is_pack` — bailed on its first slot and the whole
                // definition vanished from the tree. A name ANYWHERE
                // in the list proves this is not a call-arg list, so
                // record the demand and let the walk finish.
                if (!t_is_template_type_param && !has_default_eq
                    && !p.is_pack) {
                    needs_named_slot = true;
                }
                // Fall through with no name slot — the trailing
                // unnamed type becomes a slot with `name == kNoName`.
            }
            if (slot.init == kNoInit
                && slot.fuse == kNoFuse
                && j < p.children.size()
                && is_punct(peek(p, j), PunctuatorId::Assign)) {
                const Node* e = peek(p, j, 1);
                if (!e || !is_expr_kind(e->kind)) break;
                slot.init = j + 1;
                j += 2;
            }
            slots.push_back(slot);
            skip_tombs(j);
            if (j >= p.children.size()) break;
            if (!is_punct(peek(p, j), PunctuatorId::Comma)) break;
            ++j;
            skip_tombs(j);
        }
        if (slots.empty()) return {};
        // #988 — the deferred CB-134 demand: an unnamed bare-NameRef /
        // QualifiedName slot is indistinguishable from a call argument,
        // so the list must carry at least one declarator NAME somewhere
        // to be read as a parameter list at all.
        // So is a list of nothing but expansions of names: `g(a..., b...);`.
        if (!closing_ellipsis && (needs_named_slot || name_expansions == slots.size())) {
            bool any_named = false;
            for (const ParamSlot& ps : slots) {
                // A `fuse`d slot that isn't the CB-194 type-position
                // shape carries its name inside the fused `BinaryOp`
                // — it counts as named.
                if (ps.name != kNoName
                    || (ps.fuse != kNoFuse && !ps.fuse_carries_type)) {
                    any_named = true; break;
                }
            }
            if (!any_named) return {};
        }
        // Disambiguation: `(Type)` with a single unnamed param is
        // syntactically identical to a C-style cast operand
        // (`(int) x`) or a parenthesised type-name. To avoid
        // mis-classifying casts as parameter lists, refuse the
        // single-unnamed shape — the surrounding func-decl / ctor-
        // decl / dtor-decl rules synthesise a one-param ParamList
        // themselves when their context makes the function-head
        // interpretation unambiguous. Multi-param shapes
        // (`(int, int)`) and any named param keep the param-list
        // interpretation.
        if (slots.size() == 1 && slots[0].name == kNoName
            && slots[0].fuse == kNoFuse
            && p.children[slots[0].type]->kind != NodeKind::ParamDecl
            && !p.is_pack && !closing_ellipsis && !is_punct(peek(p, j), PunctuatorId::Ellipsis)
            && slots[0].init == kNoInit) {
            // The cast/parenthesised-type ambiguity (`(int)x`) only
            // bites when the surrounding context could be either an
            // expression or a declarator. ParenGroup formation
            // marked `is_pack` when it identified an unambiguous
            // function-declarator left-context — in that case the
            // single-unnamed-param interpretation is correct and
            // must not be refused. CB-104.
            //
            // A default-init (`int = 5`) also disambiguates — C-style
            // casts never carry `= expr`, so the presence of an init
            // expression unambiguously marks this as a param list. Per
            // [dcl.fct.default] the parameter may be unnamed; many std
            // headers exploit this for tag-type/memory-order knobs.
            return {};
        }
        // Mirror CB-104's PackExpansion-as-type-slot rescue: when
        // the type slot is `PackExpansion(Type)`, mark the
        // ParamDecl as a pack so downstream lowering treats the
        // bound type as the pack pattern. We unwrap the
        // PackExpansion below at ParamDecl construction so the
        // shape matches the named-pack form.
        for (ParamSlot& s : slots) {
            if (s.is_pack || (built_in_and_ellipsis && &s == &slots.back())) continue;
            const Node* slot_t = p.children[s.type].get();
            if (slot_t
                && slot_t->kind == NodeKind::PackExpansion) {
                s.is_pack = true;
            }
        }
        // Optional trailing variadic `, ...` — after the last named
        // param's comma, the next sibling is the Ellipsis punct.
        bool variadic = ellipsis_name != kNoName || built_in_and_ellipsis;
        if (j < p.children.size()
            && is_punct(peek(p, j), PunctuatorId::Ellipsis)) {
            variadic = true;
            ++j;
        }
        // Refuse if the parent has trailing alive children we didn't
        // consume — that means the rule's slot-detection bailed before
        // covering the full param list, so the result would be a
        // partial fold. Trailing tombstones (nulls) are fine; they're
        // erased remnants from a previous firing inside this same
        // ParenGroup (e.g. `func-call` collapsing the inner `sq(...)`
        // of a `T x = sq(3)` default-argument leaves nulls past the
        // freshly-formed CallExpr). Without this loop the rule used
        // to require `consume == children.size()` literally, which
        // mis-rejected the common "tombstoned tail" shape and let
        // `binary-op` claim the `Name = Init` chunk first.
        const std::size_t consume = j;
        for (std::size_t k = consume; k < p.children.size(); ++k) {
            if (p.children[k]) return {};
        }
        // CB-208 — when the slot loop walked past a tombstoned tail
        // (the result of `binary-op` consuming sub-tokens of the
        // last param's default-arg expression), `consume - 1` may
        // point at a tombstone. Walk back to the nearest live child
        // for the ParamList's end-position. There's at least one
        // live child — the front slot satisfies the rule's
        // accepts_first_kind precondition.
        std::size_t end_pos = consume;
        while (end_pos > 0 && !p.children[end_pos - 1]) --end_pos;
        if (end_pos == 0) return {};
        auto list = fresh(NodeKind::ParamList,
                          *p.children.front(),
                          *p.children[end_pos - 1]);
        NodePtr ellipsis;
        if (variadic) {
            const Node& v = *p.children[end_pos - 1];
            ellipsis = fresh(NodeKind::VariadicEllipsis, v, v);
        }
        for (const ParamSlot& s : slots) {
            // Pre-folded ParamDecl (from `func-pointer-param`): pass
            // through unchanged — its children already match the
            // `(Type, Name [, Init])` shape this loop would build —
            // except for a default argument, which the pre-folding
            // rule deliberately left behind for us to attach (#849).
            if (p.children[s.type]->kind == NodeKind::ParamDecl) {
                NodePtr pre = std::move(p.children[s.type]);
                if (s.init != kNoInit) {
                    // Same child shape the raw-declarator path below
                    // builds: (Type, Name, Init). An unnamed pre-folded
                    // declarator (`int (*)[3] = &arr`) gets the CB-163
                    // empty-NameRef stub so the init still lands at
                    // children[2] and `param_count_min` sees the
                    // default. Downstream cannot tell the two paths
                    // apart.
                    if (pre->children.size() < 2) {
                        auto stub = std::make_unique<Node>();
                        stub->kind = NodeKind::NameRef;
                        stub->start_loc = pre->start_loc;
                        stub->end_loc = pre->end_loc;
                        pre->children.push_back(std::move(stub));
                    }
                    pre->end_loc = p.children[s.init]->end_loc;
                    pre->children.push_back(std::move(p.children[s.init]));
                }
                list->children.push_back(std::move(pre));
                continue;
            }
            const Node& start_n = *p.children[s.type];
            std::size_t end_idx = s.type;
            if (s.name != kNoName) end_idx = s.name;
            if (s.init != kNoInit) end_idx = s.init;
            if (s.fuse != kNoFuse) end_idx = s.fuse;
            const Node& end_n = *p.children[end_idx];
            auto pd = fresh(NodeKind::ParamDecl, start_n, end_n);
            pd->is_pack = s.is_pack;
            if (s.is_this) pd->keyword_id = KeywordId::This;
            // Split the deferred `BinaryOp(=, …)` now that the list
            // is committed: its left operand is this slot's type
            // (CB-194 shape) or its name, its right operand the
            // default argument.
            NodePtr fused_lhs, fused_init;
            if (s.fuse != kNoFuse) {
                Node& binop = *p.children[s.fuse];
                fused_lhs = std::move(binop.children[0]);
                fused_init = std::move(binop.children[1]);
            }
            // Unwrap a PackExpansion type wrapper for pack ParamDecls
            // so the named-pack and unnamed-pack forms produce the
            // same ParamDecl shape (type = pattern, no PackExpansion
            // wrapper). CB-104.
            auto type_node = s.fuse_carries_type
                ? std::move(fused_lhs)
                : std::move(p.children[s.type]);
            if (type_node
                && type_node->kind == NodeKind::PackExpansion
                && !type_node->children.empty()
                && type_node->children[0]) {
                hoist_child(type_node, 0);
            }
            pd->children.push_back(std::move(type_node));
            if (s.name != kNoName) {
                if (s.name == ellipsis_name)
                    pd->children.push_back(std::move(p.children[s.name]->children[0]));
                else
                    pd->children.push_back(std::move(p.children[s.name]));
            } else if (fused_lhs) {
                pd->children.push_back(std::move(fused_lhs));
            } else if (s.init != kNoInit || fused_init) {
                // CB-163 — unnamed param with default arg
                // (`template<class T> bool f(T, int = 0)`):
                // downstream readers expect (Type, Name, Init?)
                // with `param_count_min` treating ParamDecls of
                // size >= 3 as defaulted. Synthesise an empty
                // NameRef so the init lands at children[2] and
                // the default count is recognised. Null
                // placeholders aren't usable here — the parent
                // child container treats nulls as tombstones and
                // compacts them out.
                auto stub = std::make_unique<Node>();
                stub->kind = NodeKind::NameRef;
                stub->start_loc = pd->start_loc;
                stub->end_loc = pd->end_loc;
                pd->children.push_back(std::move(stub));
            }
            if (s.init != kNoInit) {
                pd->children.push_back(std::move(p.children[s.init]));
            } else if (fused_init) {
                pd->children.push_back(std::move(fused_init));
            }
            list->children.push_back(std::move(pd));
        }
        if (ellipsis) list->children.push_back(std::move(ellipsis));
        return {consume, std::move(list)};
    }
};

}  // namespace

RulePtr make_param_list_rule() { return std::make_unique<ParamListRule>(); }
