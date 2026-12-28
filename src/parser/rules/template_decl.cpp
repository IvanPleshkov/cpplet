#include "parser/rules/all.h"
#include <deque>
#include <string>
#include "parser/rule_helpers.h"

#include <algorithm>
#include <functional>
#include <optional>
#include <vector>

using namespace rules;

// ============================================================================
// template-param-list — `[template, <, params, >]` → TemplateParamList.
// Note: Match.trailing — populated for the `>>` case where the closing
// `>>` digraph splits into two `>`s; the outer `>` becomes the
// TemplateParamList terminator and the trailing `>` is left in the
// parent's children for an outer template-id to consume.
// ============================================================================
namespace template_param_list_logic {

struct Match {
    NodePtr node;
    std::size_t consumed;
    NodePtr trailing;  // optional `>` token from `>>` split
};

NodePtr try_match_params(Node& p, std::size_t lt_idx, std::size_t gt_idx,
                         const Node& start);

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* tkw = peek(p, i);
    const Node* lt = peek(p, i, 1);
    if (!is_kw(tkw, KeywordId::Template)) return std::nullopt;
    if (!is_punct(lt, PunctuatorId::Less)) return std::nullopt;

    // Find matching `>`.
    std::size_t j = i + 2;
    int depth = 1;
    bool split_close = false;
    while (j < p.children.size()) {
        const Node* x = peek(p, j);
        if (is_punct(x, PunctuatorId::Less)) {
            ++depth;
        } else if (is_punct(x, PunctuatorId::Greater)) {
            if (--depth == 0) break;
        } else if (is_punct(x, PunctuatorId::RightShift)) {
            depth -= 2;
            if (depth <= 0) {
                split_close = (depth < 0);
                depth = 0;
                break;
            }
        }
        ++j;
    }
    if (j >= p.children.size() || depth != 0) return std::nullopt;
    const std::size_t gt_idx = j;

    NodePtr param_list = try_match_params(p, i + 1, gt_idx, *tkw);
    if (!param_list) return std::nullopt;

    Match m;
    m.consumed = gt_idx + 1 - i;
    m.node = std::move(param_list);
    if (split_close) {
        m.trailing = second_half_of(*peek(p, gt_idx));
    }
    return m;
}

// Is `n` the type `Q::N` or `Q::template N<...>`, or a compound type of it, `Q::N*`?
bool is_made_of_a_nested_name(const Node* n) {
    while (n && (n->kind == NodeKind::PointerType || n->kind == NodeKind::ReferenceType
                 || n->kind == NodeKind::QualifiedType || n->kind == NodeKind::MemberPointerType
                 || n->kind == NodeKind::FunctionType || n->kind == NodeKind::ArrayType))
        n = n->children.empty() ? nullptr : n->children[0].get();
    if (n && n->kind == NodeKind::TemplateId) n = n->children.empty() ? nullptr : n->children[0].get();
    return n && n->kind == NodeKind::QualifiedName;
}

// The parameters between the head's `<` (at `lt_idx`) and its closing
// `>` (at `gt_idx`), shared by `template < … >` above and by a lambda's
// template-parameter-list (`[]<int N, class... Us>`, lambda_expr.cpp,
// #766): one grammar ([temp.param]/1, [expr.prim.lambda.general]/1), one
// parse. Returns null with `p` untouched when a slot does not parse;
// on success the parameter nodes are MOVED out of `p` (the caller
// consumes the range).
NodePtr try_match_params(Node& p, std::size_t lt_idx, std::size_t gt_idx,
                         const Node& start) {
    // Two-phase parse: validate every param then commit moves only on
    // full success.
    enum class Kind { TypeParam, TemplateTemplateParam, NonTypeParam };
    struct Slot {
        Kind kind;
        KeywordId kw_id = KeywordId::Invalid;
        bool is_pack = false;
        std::size_t type_or_inner_idx = SIZE_MAX;
        std::size_t name_idx = SIZE_MAX;
        std::size_t default_idx = SIZE_MAX;
        bool binary_assign_slot = false;
        // Non-type function-pointer parameter (`R (*F)(Params)`): index
        // of the trailing parameter ParenGroup. SIZE_MAX for every other
        // slot shape; when set, `name_idx` points at the
        // `ParenExpr(UnaryOp(*, NameRef))` declarator rather than a bare
        // NameRef.
        std::size_t fnptr_params_idx = SIZE_MAX;
        // ... and, when the return type and that declarator were already
        // fused into one `CallExpr(R, ArgList(UnaryOp(*, NameRef)))` by
        // func-call, `type_or_inner_idx == name_idx` names that CallExpr.
        bool fnptr_fused = false;
    };
    std::vector<Slot> slots;
    std::size_t k = lt_idx + 1;
    bool expect_param = (k < gt_idx);
    while (k < gt_idx) {
        const Node* x = peek(p, k);
        if (is_punct(x, PunctuatorId::Comma)) {
            if (expect_param) return nullptr;
            expect_param = true;
            ++k;
            continue;
        }
        if (!expect_param) return nullptr;

        // `typename Q::N [Name] [= default-expr]` — here `typename`
        // introduces a typename-specifier naming the TYPE of a
        // NON-type parameter, not a type-parameter. A type-parameter's
        // name is always an unqualified identifier, so a QualifiedName
        // directly after the keyword can only be the pre-C++20 SFINAE
        // idiom `template<class T, typename enable_if<C, int>::type = 0>`
        // (#606). Must be tested before the `typename T` branch below,
        // which would otherwise claim the keyword alone and then bail
        // on the QualifiedName it left behind — taking the whole
        // template head down with it, so `f` was registered as a plain
        // non-template and every arm collapsed onto one signature.
        // `typename enable_if<C>::type* = nullptr` is the same with a
        // declarator, which a type rule has folded.
        if (is_kw(x, KeywordId::Typename)
            && k + 1 < gt_idx
            && is_made_of_a_nested_name(peek(p, k + 1))) {
            Slot s; s.kind = Kind::NonTypeParam;
            s.type_or_inner_idx = k + 1;
            std::size_t consume = 2;
            if (k + consume < gt_idx
                && is_punct(peek(p, k + consume), PunctuatorId::Ellipsis)) {
                s.is_pack = true;
                ++consume;
            }
            const Node* name = peek(p, k + consume);
            // CB-74 shape: `N = <expr>` pre-folded into a BinaryOp by
            // an earlier-priority assignment rule.
            if (name && name->kind == NodeKind::BinaryOp
                && name->punct_id == PunctuatorId::Assign
                && name->children.size() == 2
                && name->children[0]
                && name->children[0]->kind == NodeKind::NameRef
                && name->children[1]
                && is_expr_kind(name->children[1]->kind)) {
                s.name_idx = k + consume;
                s.binary_assign_slot = true;
                ++consume;
            } else {
                // The name is optional here — the idiom above leaves the
                // parameter unnamed.
                if (name && name->kind == NodeKind::NameRef) {
                    s.name_idx = k + consume;
                    ++consume;
                }
                if (k + consume < gt_idx
                    && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                    const Node* def = peek(p, k + consume + 1);
                    if (!def || !is_expr_kind(def->kind)) return nullptr;
                    s.default_idx = k + consume + 1;
                    consume += 2;
                }
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        // typename T / class T [= default-type]
        if (x && x->kind == NodeKind::TokenKw
            && (x->keyword_id == KeywordId::Typename
                || x->keyword_id == KeywordId::Class)) {
            Slot s; s.kind = Kind::TypeParam; s.kw_id = x->keyword_id;
            std::size_t kw_offset = 1;
            if (k + kw_offset < gt_idx
                && is_punct(peek(p, k + kw_offset), PunctuatorId::Ellipsis)) {
                s.is_pack = true;
                ++kw_offset;
            }
            const Node* name = peek(p, k + kw_offset);
            std::size_t consume = kw_offset;
            // CB-74: pre-folded BinaryOp(=, NameRef, Type) form.
            if (name && name->kind == NodeKind::BinaryOp
                && name->punct_id == PunctuatorId::Assign
                && name->children.size() == 2
                && name->children[0]
                && name->children[0]->kind == NodeKind::NameRef
                && reads_as_type_id(name->children[1].get())) {
                s.name_idx = k + kw_offset;
                s.binary_assign_slot = true;
                consume += 1;
            } else if (name && name->kind == NodeKind::NameRef) {
                s.name_idx = k + kw_offset;
                consume += 1;
            }
            if (!s.binary_assign_slot
                && k + consume < gt_idx
                && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                // `class U = T(T)`: a type-id that an expression rule folded.
                if (!reads_as_type_id(peek(p, k + consume + 1))) return nullptr;
                s.default_idx = k + consume + 1;
                consume += 2;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        // template <inner> class/typename [Name] [= default]
        if (x && x->kind == NodeKind::TemplateParamList) {
            Slot s; s.kind = Kind::TemplateTemplateParam;
            s.type_or_inner_idx = k;
            std::size_t off = 1;
            if (k + off < gt_idx
                && is_punct(peek(p, k + off), PunctuatorId::Ellipsis)) {
                s.is_pack = true;
                ++off;
            }
            const Node* kw_cls = peek(p, k + off);
            if (!is_kw(kw_cls, KeywordId::Class)
                && !is_kw(kw_cls, KeywordId::Typename)) return nullptr;
            s.kw_id = kw_cls->keyword_id;
            ++off;
            // #3145 — the pack's ellipsis follows the key
            // ([temp.param]/1: `template<class> class... TTs`, the
            // name optional); without this arm the whole head stayed
            // unparsed tokens and the class was no template at all.
            if (!s.is_pack && k + off < gt_idx
                && is_punct(peek(p, k + off), PunctuatorId::Ellipsis)) {
                s.is_pack = true;
                ++off;
            }
            const Node* name = peek(p, k + off);
            std::size_t consume = off;
            // #3260 — the CB-74 pre-folded `BinaryOp(=, Name, Default)`
            // form, as for a type parameter above: in a lambda's head
            // inside a function body binary-op reaches `TT = Bx` before
            // the head folds when another parameter follows
            // (`[]<template<class> class TT = Bx, class U = int>()`).
            const bool folded_default = name
                && name->kind == NodeKind::BinaryOp
                && name->punct_id == PunctuatorId::Assign
                && name->children.size() == 2
                && name->children[0]
                && name->children[0]->kind == NodeKind::NameRef
                && name->children[1]
                && (name->children[1]->kind == NodeKind::NameRef
                     || name->children[1]->kind == NodeKind::QualifiedName
                     || name->children[1]->kind == NodeKind::TemplateId);
            if (folded_default) {
                s.name_idx = k + off;
                s.binary_assign_slot = true;
                consume += 1;
            } else if (name && name->kind == NodeKind::NameRef) {
                s.name_idx = k + off;
                consume += 1;
            }
            if (!s.binary_assign_slot && k + consume < gt_idx
                && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                const Node* def = peek(p, k + consume + 1);
                if (!def
                    || (def->kind != NodeKind::NameRef
                         && def->kind != NodeKind::QualifiedName
                         && def->kind != NodeKind::TemplateId)) return nullptr;
                s.default_idx = k + consume + 1;
                consume += 2;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        // Function-pointer non-type parameter, fused form:
        // `R (*F)(Params)` where func-call already claimed `R (*F)` as
        // `CallExpr(R, ArgList(UnaryOp(*, NameRef)))`. It does so only
        // for a param that is not the head's first — after `<` the same
        // spelling is left as the loose `[R, ParenExpr, ParenGroup]`
        // triple handled in the Type-Name branch below. A prvalue of a
        // type is not callable, so `R (*F) (Params)` is a declarator in
        // either spelling and never a real call (#315).
        if (x && x->kind == NodeKind::CallExpr && x->children.size() == 2
            && x->children[0] && is_type_kind(x->children[0]->kind)
            && x->children[1]
            && x->children[1]->kind == NodeKind::ArgList
            && x->children[1]->children.size() == 1
            && x->children[1]->children[0]
            && x->children[1]->children[0]->kind == NodeKind::UnaryOp
            && x->children[1]->children[0]->punct_id == PunctuatorId::Star
            && x->children[1]->children[0]->children.size() == 1
            && x->children[1]->children[0]->children[0]
            && x->children[1]->children[0]->children[0]->kind
                   == NodeKind::NameRef
            && k + 1 < gt_idx
            && peek(p, k + 1)
            && peek(p, k + 1)->kind == NodeKind::ParenGroup) {
            Slot s; s.kind = Kind::NonTypeParam;
            s.type_or_inner_idx = k;
            s.name_idx = k;
            s.fnptr_params_idx = k + 1;
            s.fnptr_fused = true;
            std::size_t consume = 2;
            if (k + consume < gt_idx
                && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                const Node* def = peek(p, k + consume + 1);
                if (!def || !is_expr_kind(def->kind)) return nullptr;
                s.default_idx = k + consume + 1;
                consume += 2;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        // Type Name [= default-expr], and `C T = int` with a concept for the type
        // ([temp.param]/3: a type-constraint; the scope builder knows).
        if (x && is_type_kind(x->kind)) {
            Slot s; s.kind = Kind::NonTypeParam;
            s.type_or_inner_idx = k;
            const bool may_constrain = x->kind == NodeKind::NameRef || x->kind == NodeKind::QualifiedName
                || x->kind == NodeKind::TemplateId;
            const auto is_default = [&](const Node* def) {
                return def && (is_expr_kind(def->kind) || (may_constrain && reads_as_type_id(def)));
            };
            // The default behind the `=` at `at`: `typename Q::N` is two nodes.
            const auto default_after = [&](std::size_t at) {
                const Node* const next = peek(p, at + 2);
                return at + (may_constrain && is_kw(peek(p, at + 1), KeywordId::Typename) && at + 2 < gt_idx
                             && next && next->kind == NodeKind::QualifiedName ? 2 : 1);
            };
            std::size_t type_consume = 1;
            if (k + type_consume < gt_idx
                && is_punct(peek(p, k + type_consume),
                              PunctuatorId::Ellipsis)) {
                s.is_pack = true;
                ++type_consume;
            }
            const Node* name = peek(p, k + type_consume);
            // CB-74 shape, non-type side: when the head has a further param
            // after this one, `N = <expr>` is folded into a BinaryOp by an
            // earlier-priority assignment rule before this rule ever runs.
            if (name && name->kind == NodeKind::BinaryOp
                && name->punct_id == PunctuatorId::Assign
                && name->children.size() == 2
                && name->children[0]
                && name->children[0]->kind == NodeKind::NameRef
                && is_default(name->children[1].get())) {
                s.name_idx = k + type_consume;
                s.binary_assign_slot = true;
                slots.push_back(s);
                k += type_consume + 1;
                expect_param = false;
                continue;
            }
            // Function-pointer non-type parameter: `R (*F)(Params)`.
            // The declarator folds to `ParenExpr(UnaryOp(*, NameRef))`
            // followed by the parameter ParenGroup — the same shape
            // func-pointer-decl and func-pointer-param handle — but
            // those two only fire on a `;`-terminated declaration or
            // inside a ParenGroup respectively, so neither covers a
            // template head and the whole head stayed unfolded (#315).
            // Build the PointerType(FunctionType) here instead.
            // `R (*...F)(Params)` is a pack of them ([temp.param]/17): no expression, so the parentheses
            // still hold their tokens `*`, `...`, `F`.
            const bool fnptr_pack = !s.is_pack && name && name->kind == NodeKind::ParenGroup
                && name->children.size() == 3 && is_punct(name->children[0].get(), PunctuatorId::Star)
                && is_punct(name->children[1].get(), PunctuatorId::Ellipsis)
                && name->children[2] && name->children[2]->kind == NodeKind::NameRef;
            if (((name && name->kind == NodeKind::ParenExpr
                  && name->children.size() == 1
                  && name->children[0]
                  && name->children[0]->kind == NodeKind::UnaryOp
                  && name->children[0]->punct_id == PunctuatorId::Star
                  && name->children[0]->children.size() == 1
                  && name->children[0]->children[0]
                  && name->children[0]->children[0]->kind == NodeKind::NameRef)
                 || fnptr_pack)
                && k + type_consume + 1 < gt_idx) {
                const Node* params_pg = peek(p, k + type_consume + 1);
                if (params_pg && params_pg->kind == NodeKind::ParenGroup) {
                    s.name_idx = k + type_consume;
                    s.fnptr_params_idx = k + type_consume + 1;
                    s.is_pack = fnptr_pack;
                    std::size_t consume = type_consume + 2;
                    if (k + consume < gt_idx
                        && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                        const Node* def = peek(p, k + consume + 1);
                        if (!def || !is_expr_kind(def->kind)) return nullptr;
                        s.default_idx = k + consume + 1;
                        consume += 2;
                    }
                    slots.push_back(s);
                    k += consume;
                    expect_param = false;
                    continue;
                }
            }
            if (!name || name->kind != NodeKind::NameRef) {
                // Unnamed non-type parameter — `int`, `int = 3`,
                // `enable_if_t<C, int> = 0` ([temp.param]/1: the
                // declarator-id is optional). The commit below gives it
                // its `__nttpN` placeholder name. Without this arm the
                // whole head stayed unfolded and the template silently
                // vanished (#1476 review, other bug 2).
                const bool at_end = k + type_consume >= gt_idx
                    || is_punct(name, PunctuatorId::Comma);
                const bool at_default = is_punct(name, PunctuatorId::Assign);
                if (!at_end && !at_default) return nullptr;
                std::size_t consume = type_consume;
                if (at_default) {
                    s.default_idx = default_after(k + consume);
                    if (s.default_idx >= gt_idx || !is_default(peek(p, s.default_idx))) return nullptr;
                    consume = s.default_idx + 1 - k;
                }
                slots.push_back(s);
                k += consume;
                expect_param = false;
                continue;
            }
            s.name_idx = k + type_consume;
            std::size_t consume = type_consume + 1;
            if (k + consume < gt_idx
                && is_punct(peek(p, k + consume), PunctuatorId::Assign)) {
                s.default_idx = default_after(k + consume);
                if (!is_default(peek(p, s.default_idx))) return nullptr;
                consume = s.default_idx + 1 - k;
            }
            slots.push_back(s);
            k += consume;
            expect_param = false;
            continue;
        }

        return nullptr;
    }
    if (expect_param) return nullptr;

    // #1568 — an UNNAMED type / template-template parameter whose default
    // is a bare name (`template<class T, class = D>`, `template<class>
    // class = Box`) would commit as `[NameRef D]` / `[TPL, NameRef Box]`:
    // exactly the shape of a NAMED parameter `D` / `Box` with no default,
    // so every reader (ast_helpers.h `template_param_name_node`) declared
    // a parameter named `D` and dropped the default. Such a parameter gets
    // a placeholder name, as an unnamed non-type parameter gets its
    // `__nttpN` below; it is unreferenceable, and the position keeps it
    // unique inside the head. Any other default (`class = int`,
    // `class = W<int>`) is no NameRef and keeps the short shape.
    auto default_is_bare_name = [&](const Slot& s) {
        const Node* d = s.default_idx != SIZE_MAX ? peek(p, s.default_idx)
                                                  : nullptr;
        return d && d->kind == NodeKind::NameRef;
    };
    auto anon_type_param_name = [](const Node& at, std::size_t idx) {
        // `Node::text` is a string_view: stable storage, one per position.
        static std::deque<std::string> names;
        while (names.size() <= idx) {
            names.push_back("__tparam" + std::to_string(names.size()));
        }
        auto nm = fresh(NodeKind::NameRef, at, at);
        nm->text = names[idx];
        return nm;
    };

    // Commit moves.
    auto param_list = fresh(NodeKind::TemplateParamList, start, *peek(p, gt_idx));
    for (const Slot& s : slots) {
        switch (s.kind) {
            case Kind::TypeParam: {
                const Node& head = (s.name_idx != SIZE_MAX)
                    ? *p.children[s.name_idx]
                    : *peek(p, gt_idx);
                auto tp = fresh(NodeKind::TemplateTypeParam, head, head);
                tp->keyword_id = s.kw_id;
                tp->is_pack = s.is_pack;
                if (s.binary_assign_slot && s.name_idx != SIZE_MAX) {
                    NodePtr bop = std::move(p.children[s.name_idx]);
                    if (bop && bop->children.size() == 2) {
                        tp->children.push_back(std::move(bop->children[0]));
                        tp->children.push_back(take_type_id(std::move(bop->children[1])));
                    }
                } else {
                    if (s.name_idx != SIZE_MAX) {
                        tp->children.push_back(std::move(p.children[s.name_idx]));
                    } else if (default_is_bare_name(s)) {
                        tp->children.push_back(anon_type_param_name(
                            *tp, param_list->children.size()));
                    }
                    if (s.default_idx != SIZE_MAX) {
                        tp->children.push_back(take_type_id(std::move(p.children[s.default_idx])));
                    }
                }
                param_list->children.push_back(std::move(tp));
                break;
            }
            case Kind::TemplateTemplateParam: {
                const Node& head = (s.name_idx != SIZE_MAX)
                    ? *p.children[s.name_idx]
                    : *p.children[s.type_or_inner_idx];
                auto tp = fresh(NodeKind::TemplateTemplateParam, head, head);
                tp->keyword_id = s.kw_id;
                tp->is_pack = s.is_pack;
                tp->children.push_back(std::move(p.children[s.type_or_inner_idx]));
                if (s.binary_assign_slot && s.name_idx != SIZE_MAX) {
                    NodePtr bop = std::move(p.children[s.name_idx]);
                    if (bop && bop->children.size() == 2) {
                        tp->children.push_back(std::move(bop->children[0]));
                        tp->children.push_back(std::move(bop->children[1]));
                    }
                } else if (s.name_idx != SIZE_MAX) {
                    tp->children.push_back(std::move(p.children[s.name_idx]));
                } else if (default_is_bare_name(s)) {
                    tp->children.push_back(anon_type_param_name(
                        *tp, param_list->children.size()));
                }
                if (s.default_idx != SIZE_MAX) {
                    tp->children.push_back(std::move(p.children[s.default_idx]));
                }
                param_list->children.push_back(std::move(tp));
                break;
            }
            case Kind::NonTypeParam: {
                const Node& ntp_end = (s.name_idx != SIZE_MAX)
                    ? *p.children[s.name_idx]
                    : *p.children[s.type_or_inner_idx];
                auto ntp = fresh(NodeKind::TemplateNonTypeParam,
                                  *p.children[s.type_or_inner_idx],
                                  ntp_end);
                ntp->is_pack = s.is_pack;
                if (s.fnptr_params_idx != SIZE_MAX) {
                    // `R (*F)(Params)` → type PointerType(FunctionType(R,
                    // ParamList)), name = the NameRef buried in the
                    // `(*F)` declarator — either its own ParenExpr or,
                    // in the fused form, the CallExpr's ArgList.
                    auto fnt = fresh(NodeKind::FunctionType,
                                      *p.children[s.type_or_inner_idx],
                                      *p.children[s.fnptr_params_idx]);
                    NodePtr ret_type;
                    NodePtr name_ref;
                    if (s.fnptr_fused) {
                        Node& fused = *p.children[s.type_or_inner_idx];
                        ret_type = std::move(fused.children[0]);
                        name_ref = std::move(
                            fused.children[1]->children[0]->children[0]);
                    } else {
                        ret_type = std::move(p.children[s.type_or_inner_idx]);
                        Node& declarator = *p.children[s.name_idx];
                        name_ref = std::move(s.is_pack ? declarator.children[2]
                                                       : declarator.children[0]->children[0]);
                    }
                    fnt->children.push_back(std::move(ret_type));
                    fnt->children.push_back(take_param_list_from(
                        *p.children[s.fnptr_params_idx]));
                    auto ptr = fresh(NodeKind::PointerType, *fnt, *fnt);
                    ptr->children.push_back(std::move(fnt));
                    ntp->children.push_back(std::move(ptr));
                    ntp->children.push_back(std::move(name_ref));
                    if (s.default_idx != SIZE_MAX) {
                        ntp->children.push_back(std::move(p.children[s.default_idx]));
                    }
                    param_list->children.push_back(std::move(ntp));
                    break;
                }
                ntp->children.push_back(std::move(p.children[s.type_or_inner_idx]));
                if (s.binary_assign_slot) {
                    NodePtr bop = std::move(p.children[s.name_idx]);
                    if (bop && bop->children.size() == 2) {
                        ntp->children.push_back(std::move(bop->children[0]));
                        ntp->children.push_back(std::move(bop->children[1]));
                    }
                    param_list->children.push_back(std::move(ntp));
                    break;
                }
                if (s.name_idx != SIZE_MAX) {
                    ntp->children.push_back(std::move(p.children[s.name_idx]));
                } else {
                    // Unnamed non-type parameter (`typename enable_if<C,
                    // int>::type = 0`). Every consumer of
                    // TemplateNonTypeParam reads children[1] as the name,
                    // so give it a placeholder rather than a short child
                    // list — an unnamed parameter is unreferenceable, and
                    // the position index keeps it unique inside the head.
                    // `Node::text` is a string_view, so the name needs
                    // stable storage: a never-shrinking deque (no
                    // relocation) grown on demand — one name per
                    // position, never a modulo (a fixed table of 8 made
                    // positions i and i+8 share a name, so a head with
                    // nine unnamed non-type parameters filed `X<int,1,…,3>`
                    // under the key `X<int,3,…,3>` — the Dtpd review, N1).
                    static std::deque<std::string> anon_names;
                    const std::size_t idx = param_list->children.size();
                    while (anon_names.size() <= idx) {
                        anon_names.push_back("__nttp" + std::to_string(anon_names.size()));
                    }
                    auto nm2 = fresh(NodeKind::NameRef, *ntp, *ntp);
                    nm2->text = anon_names[idx];
                    ntp->children.push_back(std::move(nm2));
                }
                if (s.default_idx != SIZE_MAX) {
                    ntp->children.push_back(std::move(p.children[s.default_idx]));
                }
                param_list->children.push_back(std::move(ntp));
                break;
            }
        }
    }
    return param_list;
}

}  // namespace template_param_list_logic

// ============================================================================
// template-decl — `[TemplateParamList, [requires, Expr]?, decl]` → TemplateDecl.
// ============================================================================
namespace template_decl_logic {

struct Match { NodePtr node; std::size_t consumed; };

// Does `clause`, the requires-clause of the constructor `ctor`, name one of its parameters?
bool names_a_parameter_of(const Node& ctor, const Node& clause) {
    if (ctor.children.size() < 2 || !ctor.children[1]) return false;
    const auto& params = ctor.children[1]->children;
    const std::function<bool(const Node&)> names_one = [&](const Node& n) {
        return (n.kind == NodeKind::NameRef && std::any_of(params.begin(), params.end(), [&](const NodePtr& d) {
                   return d && d->kind == NodeKind::ParamDecl && d->children.size() > 1 && d->children[1]
                       && d->children[1]->kind == NodeKind::NameRef && !n.text.empty() && d->children[1]->text == n.text; }))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_one(*c); });
    };
    return names_one(clause);
}

std::optional<Match> try_match(Node& p, std::size_t i) {
    const Node* pl = peek(p, i);
    if (!pl || pl->kind != NodeKind::TemplateParamList) return std::nullopt;

    std::size_t dec_idx = index_alive_offset(p, i, 1);
    if (dec_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    std::size_t req_kw_idx = SIZE_MAX;
    std::size_t req_last_idx = SIZE_MAX;
    if (is_kw(peek(p, dec_idx), KeywordId::Requires)) {
        // #2010 — the same `expr ((&& | ||) expr)*` chain the
        // declarator rules scan for a trailing clause (#569): a
        // conjunction before a constructor (`requires A<U> && B<U>
        // S(U)`) can reach here unfolded.
        const std::size_t last = scan_requires_clause(p, dec_idx);
        if (last == static_cast<std::size_t>(-1)) return std::nullopt;
        req_kw_idx = dec_idx;
        req_last_idx = last;
        dec_idx = index_alive_offset(p, last, 1);
        if (dec_idx == static_cast<std::size_t>(-1)) return std::nullopt;
    }

    const Node* dec = peek(p, dec_idx);
    if (!dec) return std::nullopt;
    if (dec->kind != NodeKind::ClassDecl
        && dec->kind != NodeKind::FuncDecl
        && dec->kind != NodeKind::FuncDef
        && dec->kind != NodeKind::CtorDecl
        && dec->kind != NodeKind::CtorDef
        && dec->kind != NodeKind::OutOfLineDtorDef
        && dec->kind != NodeKind::TypedefDecl
        && dec->kind != NodeKind::UsingAliasDecl
        && dec->kind != NodeKind::ConceptDecl
        && dec->kind != NodeKind::VarDecl
        // A member template defined out of line stacks two heads:
        // `template <class T> template <class U> int C<T>::f(U)`.
        // [temp] lets a template-declaration BE the declaration a
        // template-head introduces, and the inner head always folds
        // first (its own declaration is adjacent), so by the time this
        // sees a `TemplateDecl` the nesting is the source's own.
        && dec->kind != NodeKind::TemplateDecl
        && dec->kind != NodeKind::DeclModifierList) {
        return std::nullopt;
    }
    auto rep = fresh(NodeKind::TemplateDecl, *pl, *dec);
    rep->children.push_back(std::move(p.children[i]));
    NodePtr rc;
    if (req_kw_idx != SIZE_MAX) {
        rc = take_requires_clause(p, req_kw_idx, req_last_idx);
    }
    // #2010 — a constructor template's leading and trailing constraints
    // share the TemplateDecl clause slot. A member of a class template
    // instead keeps its trailing clause on the constructor (#2361), and
    // so does a clause that names a parameter of the constructor, which is
    // looked up in the scope of its parameters ([basic.scope.param]).
    Node* ctor = p.children[dec_idx].get();
    if (ctor->kind == NodeKind::DeclModifierList && !ctor->children.empty()) {
        ctor = ctor->children.back().get();
    }
    bool class_template_constructor = false;
    if (ctor && (ctor->kind == NodeKind::CtorDef || ctor->kind == NodeKind::CtorDecl)
        && !ctor->children.empty() && ctor->children[0]
        && ctor->children[0]->kind == NodeKind::QualifiedName) {
        const auto& parts = ctor->children[0]->children;
        for (std::size_t k = 0; k + 1 < parts.size(); ++k)
            if (parts[k] && parts[k]->kind == NodeKind::TemplateId)
                class_template_constructor = true;
    }
    const std::size_t req_slot = ctor && ctor->children.size() > 2
        ? ctor->children.size() - (ctor->kind == NodeKind::CtorDef ? 2 : 1)
        : 0;
    if (ctor && (ctor->kind == NodeKind::CtorDef
                 || ctor->kind == NodeKind::CtorDecl)
        // A qualified constructor belongs to an enclosing class; this
        // template head can introduce that class's parameters, not the
        // constructor's. Keep its constraint on the constructor itself.
        && !class_template_constructor
        && req_slot >= 2 && ctor->children[req_slot]
        && ctor->children[req_slot]->kind == NodeKind::RequiresClause
        && !ctor->children[req_slot]->children.empty()
        && !names_a_parameter_of(*ctor, *ctor->children[req_slot])) {
        NodePtr trail = std::move(ctor->children[req_slot]);
        ctor->children.erase(ctor->children.begin() + req_slot);
        if (!rc) {
            rc = std::move(trail);
        } else {
            auto both = std::make_unique<Node>();
            both->kind = NodeKind::BinaryOp;
            both->punct_id = PunctuatorId::LogicalAnd;
            both->start_loc = rc->children[0]->start_loc;
            both->end_loc = trail->children[0]->end_loc;
            both->children.push_back(std::move(rc->children[0]));
            both->children.push_back(std::move(trail->children[0]));
            rc->children[0] = std::move(both);
            rc->end_loc = trail->end_loc;
        }
    }
    if (rc) rep->children.push_back(std::move(rc));
    rep->children.push_back(std::move(p.children[dec_idx]));
    return Match{std::move(rep), dec_idx - i + 1};
}

}  // namespace template_decl_logic

// ============================================================================
// Rule-engine wrappers
// ============================================================================
namespace {

class TemplateParamListRule : public Rule {
public:
    std::string_view name() const override { return "template-param-list"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Template; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Less; }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = template_param_list_logic::try_match(p, i)) {
            RuleResult r;
            r.consumed = m->consumed;
            r.replacement = std::move(m->node);
            r.trailing = std::move(m->trailing);
            return r;
        }
        return {};
    }
};

class TemplateDeclRule : public Rule {
public:
    std::string_view name() const override { return "template-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TemplateParamList; }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = template_decl_logic::try_match(p, i)) {
            return {m->consumed, std::move(m->node), {}, {}};
        }
        return {};
    }
};

}  // namespace

RulePtr make_template_param_list_rule() {
    return std::make_unique<TemplateParamListRule>();
}
RulePtr make_template_decl_rule() { return std::make_unique<TemplateDeclRule>(); }
