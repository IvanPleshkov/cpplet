#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <algorithm>

using namespace rules;

namespace {

// `Type Name1 [= Init1] , Name2 [= Init2] , ... ;` — multi-declarator
// declaration. We split off the LEADING `Type Name [= Init]` into a
// VarDecl and re-emit `Type, Name2, ...` for the next iteration to
// pick up (either by this rule again, or by ordinary var-decl when
// only one declarator remains).
//
// Limitation: only fires when the base Type is a "simple" type
// (BuiltinType, NameRef, QualifiedName, TemplateId, QualifiedType,
// DecltypeExpr, FunctionType). Compound declarators with mixed
// pointer/reference modifiers per declarator (`int *p, q`) are not
// handled — the standard's per-declarator modifier semantics would
// require deferring pointer-type folding, which is out of scope here.
class MultiDeclRule : public Rule {
public:
    std::string_view name() const override { return "multi-decl"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::NameRef; }
    bool accepts_third_kind(NodeKind k) const override { return k == NodeKind::TokenPunct || k == NodeKind::InitList || k == NodeKind::ParenGroup || k == NodeKind::ParenExpr; }
    bool accepts_third_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Comma || pid == PunctuatorId::Assign; }
    bool accepts_parent_kind(NodeKind k) const override { return k == NodeKind::ClassBody || k == NodeKind::Block || k == NodeKind::ParenGroup || k == NodeKind::Root || k == NodeKind::NamespaceBody; }
    std::size_t lookforward() const override { return 6; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* t = peek(p, i);
        if (!t || !is_type_kind(t->kind)) return {};
        // Restrict to simple base types.
        switch (t->kind) {
            case NodeKind::BuiltinType:
            case NodeKind::NameRef:
            case NodeKind::QualifiedName:
            case NodeKind::TemplateId:
            case NodeKind::QualifiedType:
            case NodeKind::DecltypeExpr:
                break;
            default:
                return {};
        }
        const Node* name = peek(p, i, 1);
        if (!name || name->kind != NodeKind::NameRef) return {};

        // Locate the comma that ends the first declarator. Two shapes:
        //   `Type Name , …`
        //   `Type Name = Init , …`
        //   `Type Name { … } , …`  (InitList)
        // All raw positions are computed alive-aware so tombstones
        // between the relevant siblings don't confuse the math.
        std::size_t comma_idx;
        std::size_t init_idx = SIZE_MAX;
        const Node* third = peek(p, i, 2);
        if (!third) return {};
        if (is_punct(third, PunctuatorId::Comma)) {
            comma_idx = index_alive_offset(p, i, 2);
        } else if (is_punct(third, PunctuatorId::Assign)) {
            const Node* e = peek(p, i, 3);
            if (!e || !is_expr_kind(e->kind)) return {};
            const Node* c = peek(p, i, 4);
            if (!is_punct(c, PunctuatorId::Comma)) return {};
            init_idx = index_alive_offset(p, i, 3);
            comma_idx = index_alive_offset(p, i, 4);
        } else if (third->kind == NodeKind::InitList) {
            const Node* c = peek(p, i, 3);
            if (!is_punct(c, PunctuatorId::Comma)) return {};
            init_idx = index_alive_offset(p, i, 2);
            comma_idx = index_alive_offset(p, i, 3);
        } else if ((third->kind == NodeKind::ParenGroup
                    && third->children.size() == 1
                    && third->children[0]
                    && third->children[0]->kind == NodeKind::ArgList)
                   || third->kind == NodeKind::ParenExpr) {
            // Direct-init `Type Name(a, b) , …` (multi-arg ParenGroup
            // {ArgList}) or `Type Name(a) , …` (single-arg ParenExpr).
            // Same shapes `var-decl` treats as direct-init; the
            // `ArgList` / `ParenExpr` payload is unambiguously a value
            // list (a func declarator would carry a ParamList instead),
            // so this is `Type a(…), b(…)`, not `Type f(…), g(…)`.
            // Splitting here also wins the race against `func-call`,
            // which would otherwise fold the post-comma `b(…)` into a
            // bare CallExpr and strand the declaration.
            const Node* c = peek(p, i, 3);
            if (!is_punct(c, PunctuatorId::Comma)) return {};
            init_idx = index_alive_offset(p, i, 2);
            comma_idx = index_alive_offset(p, i, 3);
        } else {
            return {};
        }

        // Confirm the wider shape is a multi-declarator by requiring a
        // NameRef immediately after the comma. Without this, a stray
        // `,` (e.g. a comma expression in init position) could trip
        // the rule.
        const Node* next_name = peek(p, comma_idx, 1);
        if (!next_name || next_name->kind != NodeKind::NameRef) return {};

        // Param-list disambiguation. Inside a ParenGroup the shape
        // `Type Name1, Name2 …` reads ambiguously as either:
        //   - `int a, b;`         — multi-declarator (split needed)
        //   - `T1 a, T2 b`        — param list (`T2` IS a type-name
        //                            that the parser hasn't recognised
        //                            yet, so it shows as a bare
        //                            NameRef here)
        // Two-NameRefs-after-the-comma is the smoking gun for the
        // second case — multi-declarators only put a Name (and
        // optional initialiser) between commas. Look one further:
        // `Name TypeNamePeek` after the comma means
        // `Name1, Type Name2 …` — bail.  This guard would over-
        // restrict outside a ParenGroup (e.g. `int a, b *c;` at
        // namespace scope is ill-formed but we still want to leave
        // it alone), so we only consult it inside ParenGroup.
        //
        // CB-141: a `...` after the next declarator name
        // (`T t, Rest... rest`) is a parameter PACK — that shape only
        // occurs in a function parameter list, never a multi-
        // declaration. Bail so `param-list` folds the whole ParenGroup
        // once the (possibly compound) leading param type has formed.
        // Without this, when the first param is a pointer/cv type that
        // takes extra skeleton passes to assemble, `multi-decl` wins
        // the race on the interior `T t, Rest...` and mis-splits the
        // param list, leaving the function unregistered.
        if (p.kind == NodeKind::ParenGroup) {
            const Node* after_name = peek(p, comma_idx, 2);
            if (after_name
                && (after_name->kind == NodeKind::NameRef
                    || is_punct(after_name, PunctuatorId::Ellipsis))) {
                return {};
            }
            // CB-178 — broader param-list signal: any sibling in the
            // ParenGroup that's a compound type node (`T&`, `T*`,
            // `T[N]`, function-pointer-typed param, qualified type,
            // …) can only appear in type position, which means this
            // ParenGroup is a function parameter list, not a multi-
            // declarator. Bail so `param-list` folds the whole list
            // once. Without this guard, `bool f(T& e, T d, O, O)`
            // had `multi-decl` claim the `T d, O` slice and drop the
            // method entirely from the substituted class instance.
            for (const auto& c : p.children) {
                if (!c) continue;
                switch (c->kind) {
                    case NodeKind::ReferenceType:
                    case NodeKind::PointerType:
                    case NodeKind::ArrayType:
                    case NodeKind::MemberPointerType:
                    case NodeKind::FunctionType:
                    case NodeKind::ParamDecl:
                        return {};
                    default:
                        break;
                }
            }
        }

        // Build VarDecl for the first declarator.
        auto vd = fresh(NodeKind::VarDecl, *t, *p.children[comma_idx]);
        vd->children.push_back(std::move(p.children[i]));
        vd->children.push_back(std::move(p.children[index_alive_offset(p, i, 1)]));
        if (init_idx != SIZE_MAX) {
            vd->children.push_back(std::move(p.children[init_idx]));
        }
        // Clone the base type for the remaining declarators.
        const Node& src_type = *vd->children[0];
        NodePtr cloned = deep_copy(src_type);

        // Modifier propagation across declarators: in
        //   `constexpr int a = 1, b = 2;`
        // the `constexpr` is a sibling of the leading `Type Name`,
        // not yet wrapped in a DeclModifierList (decl-modifier runs
        // after us in priority order). After we split off the first
        // declarator, the remaining `Type Name2 = …` chunk would
        // otherwise lose the modifier — decl-modifier wraps only the
        // first VarDecl, leaving the second bare. To keep each
        // declarator's modifier set intact, we clone every contiguous
        // leading modifier-keyword and replay it as trailing-extras
        // immediately before the cloned Type. The duplicates re-enter
        // the parent at the same logical position, so decl-modifier
        // wraps the next VarDecl identically on the following pass.
        std::vector<NodePtr> mod_clones;
        {
            long lookback = 1;
            while (i >= static_cast<std::size_t>(lookback)) {
                const Node* prev = peek(p, i, -lookback);
                if (!prev || prev->kind != NodeKind::TokenKw) break;
                bool is_mod = false;
                switch (prev->keyword_id) {
                    case KeywordId::Static:
                    case KeywordId::Virtual:
                    case KeywordId::Inline:
                    case KeywordId::Extern:
                    case KeywordId::Explicit:
                    case KeywordId::Friend:
                    case KeywordId::Constexpr:
                    case KeywordId::Consteval:
                    case KeywordId::Constinit:
                    case KeywordId::Mutable:
                    case KeywordId::ThreadLocal:
                        is_mod = true;
                        break;
                    default:
                        break;
                }
                if (!is_mod) break;
                mod_clones.push_back(deep_copy(*prev));
                ++lookback;
            }
            // Collected inside-out; the parent stream needs outside-in
            // order so `static constexpr int …` replays as `static,
            // constexpr, int` ahead of `b`.
            std::reverse(mod_clones.begin(), mod_clones.end());
        }

        RuleResult r;
        r.consumed = comma_idx + 1 - i;
        r.replacement = std::move(vd);
        if (mod_clones.empty()) {
            r.trailing = std::move(cloned);
        } else {
            // `trailing` is inserted first, `trailing_extra` splays
            // after it — so the leading modifier goes into `trailing`,
            // the rest into `trailing_extra` ending with the Type.
            r.trailing = std::move(mod_clones.front());
            for (std::size_t k = 1; k < mod_clones.size(); ++k) {
                r.trailing_extra.push_back(std::move(mod_clones[k]));
            }
            r.trailing_extra.push_back(std::move(cloned));
        }
        return r;
    }
};

}  // namespace

RulePtr make_multi_decl_rule() { return std::make_unique<MultiDeclRule>(); }
