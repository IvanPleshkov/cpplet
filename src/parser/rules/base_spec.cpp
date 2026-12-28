#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `[:, [access]? BaseName (, [access]? BaseName)*]` directly after a
// `class/struct NameRef? [final]?` head → BaseSpec (single) or
// BaseSpecList (multi-base). Each base becomes a BaseSpec node whose
// `keyword_id` holds the access keyword (Invalid = unspecified) and
// whose single child is the base name (NameRef / QualifiedName) or a DecltypeExpr.
class BaseSpecRule : public Rule {
public:
    std::string_view name() const override { return "base-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::Colon; }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* colon = peek(p, i);
        if (!is_punct(colon, PunctuatorId::Colon)) return {};
        // Look back over an optional contextual `final` between the
        // class-name and the `:`.
        std::size_t back = index_alive_offset(p, i, -1);
        if (back == static_cast<std::size_t>(-1)) return {};
        const Node* maybe_final = peek(p, back);
        if (maybe_final && maybe_final->kind == NodeKind::NameRef
            && maybe_final->text == "final" && back > 0) {
            back = index_alive_offset(p, back, -1);
        }
        if (back == static_cast<std::size_t>(-1)) return {};
        const Node* head_name = peek(p, back);
        // `struct : B { … } d;`: the name may be omitted ([class.pre]/1).
        const bool unnamed = head_name->kind == NodeKind::TokenKw || head_name->kind == NodeKind::AttributeList;
        // Attributes belong to the class head between its key and name.
        // Read alive indices so prior prefix folds can leave tombstones.
        std::size_t key = unnamed ? back : index_alive_offset(p, back, -1);
        while (key != static_cast<std::size_t>(-1)
               && peek(p, key)->kind == NodeKind::AttributeList)
            key = index_alive_offset(p, key, -1);
        const Node* head_kw = peek(p, key);
        if (!head_kw || head_kw->kind != NodeKind::TokenKw) return {};
        if (head_kw->keyword_id != KeywordId::Class
            && head_kw->keyword_id != KeywordId::Struct) return {};
        // Head name is usually `NameRef Foo`; for class-template
        // specialisations the head is a `TemplateId(Foo, args)`, and
        // for the out-of-line definition of a forward-declared nested
        // class with a base (`struct W::D : Base { … };`, #844) it is a
        // `QualifiedName` — accept all three shapes.
        if (!unnamed && head_name->kind != NodeKind::NameRef
            && head_name->kind != NodeKind::TemplateId
            && head_name->kind != NodeKind::QualifiedName) return {};

        // Walk forward parsing comma-separated `[virtual]? [access]? base-name`
        // entries (either ordering of virtual/access is accepted per C++).
        // Stop at the first child that doesn't fit (typically the `{`
        // opening the ClassBody, which by this point has already folded
        // into a ClassBody node).
        //
        // This walk is a pure SCAN: it records slot indices and must not
        // move anything out of `p`. A later entry can still make the whole
        // rule bail (an unfolded `Tmpl<args>` base defers to the next
        // pass), and a slot moved out before that decision would be gone
        // for good — the driver keeps the mutation even though the rule
        // reported "no fold" (#583: `struct DT : A<int>, A<T>` lost
        // `A<int>` and never folded into a ClassDecl). All moves happen in
        // the build loop below, once the walk has committed.
        struct Entry {
            std::size_t idx;           // raw slot of the base name
            KeywordId access;
            bool is_virtual;
            bool pre_expanded;
            bool trailing_ellipsis;
            std::size_t ell_idx;       // raw slot of the `...`, if any
        };
        std::vector<Entry> entries;
        bool saw_pack = false;
        std::size_t cur = i + 1;
        while (true) {
            KeywordId access = KeywordId::Invalid;
            bool is_virtual = false;
            // Accept up to two qualifier keywords in either order.
            for (int slot = 0; slot < 2; ++slot) {
                const Node* kw = peek(p, cur);
                if (!kw || kw->kind != NodeKind::TokenKw) break;
                if (kw->keyword_id == KeywordId::Virtual && !is_virtual) {
                    is_virtual = true;
                    ++cur;
                    continue;
                }
                if (access == KeywordId::Invalid
                    && (kw->keyword_id == KeywordId::Public
                        || kw->keyword_id == KeywordId::Private
                        || kw->keyword_id == KeywordId::Protected)) {
                    access = kw->keyword_id;
                    ++cur;
                    continue;
                }
                break;
            }
            const Node* base = peek(p, cur);
            // `: public Ts..., Base` — when a comma follows the
            // ellipsis the `pack-expansion` rule gets there first and
            // hands us a ready-made PackExpansion. Accept it and
            // re-wrap below so both spellings end up with the same
            // `PackExpansion(BaseSpec(name))` shape.
            const bool pre_expanded =
                base && base->kind == NodeKind::PackExpansion
                && base->children.size() == 1 && base->children[0];
            const Node* base_name = pre_expanded ? base->children[0].get() : base;
            if (!base_name || (base_name->kind != NodeKind::NameRef
                          && base_name->kind != NodeKind::QualifiedName
                          // `: integral_constant<size_t, 2>` — the
                          // base class is itself a TemplateId.
                          && base_name->kind != NodeKind::TemplateId
                          // `: decltype(test<T>(0))` (`name_decltype_bases`)
                          && base_name->kind != NodeKind::DecltypeExpr)) {
                // Trailing comma or malformed shape — bail.
                return {};
            }
            // If the base is still a bare `NameRef` / `QualifiedName`
            // and the next sibling is `<`, the template-id-typed
            // rule hasn't folded the trailing `<args>` yet (often
            // because the inner args still need a sibling rule to
            // ripen — e.g. a CallExpr argument). Defer so the
            // BaseSpec captures the full `Tmpl<args>` form on the
            // next pass instead of swallowing the bare name.
            if (!pre_expanded
                && (base->kind == NodeKind::NameRef
                     || base->kind == NodeKind::QualifiedName)
                && is_punct(peek(p, cur, 1), PunctuatorId::Less)) {
                return {};
            }
            // `struct X : Ts... {}` — a pack-expanded base. The
            // `pack-expansion` rule can't fold `Ts...` here (the slot
            // after the ellipsis is the ClassBody, not one of its
            // accepted terminators), so absorb the ellipsis and wrap
            // the finished BaseSpec instead. Wrapping the BaseSpec —
            // rather than the base NAME — is what makes `substitute()`
            // splice one BaseSpec per pack element into the enclosing
            // BaseSpecList at instantiation time.
            const std::size_t ell_idx = index_alive_offset(p, cur, 1);
            const Node* ell = ell_idx == static_cast<std::size_t>(-1)
                                  ? nullptr : p.children[ell_idx].get();
            const bool trailing_ellipsis =
                !pre_expanded && is_punct(ell, PunctuatorId::Ellipsis);

            entries.push_back({cur, access, is_virtual, pre_expanded,
                               trailing_ellipsis, ell_idx});
            if (pre_expanded || trailing_ellipsis) saw_pack = true;
            cur = ell_idx == static_cast<std::size_t>(-1) ? cur + 1 : ell_idx;
            if (trailing_ellipsis) {
                const std::size_t after = index_alive_offset(p, cur, 1);
                cur = after == static_cast<std::size_t>(-1) ? cur + 1 : after;
            }
            // Optional comma → continue; otherwise stop.
            if (is_punct(peek(p, cur), PunctuatorId::Comma)) {
                const std::size_t after = index_alive_offset(p, cur, 1);
                cur = after == static_cast<std::size_t>(-1) ? cur + 1 : after;
                continue;
            }
            break;
        }

        // Committed: now the slots may be moved out.
        std::vector<NodePtr> bases;
        for (const Entry& e : entries) {
            const Node* base = p.children[e.idx].get();
            const Node* base_name =
                e.pre_expanded ? base->children[0].get() : base;
            const Node* ell = e.trailing_ellipsis
                                  ? p.children[e.ell_idx].get() : nullptr;
            auto entry = fresh(NodeKind::BaseSpec, *colon, *base_name);
            entry->keyword_id = e.access;
            entry->int_value = e.is_virtual ? 1 : 0;
            NodePtr slot = std::move(p.children[e.idx]);
            entry->children.push_back(e.pre_expanded
                                          ? std::move(slot->children[0])
                                          : std::move(slot));
            if (e.pre_expanded || e.trailing_ellipsis) {
                auto pe = fresh(NodeKind::PackExpansion, *colon,
                                 e.trailing_ellipsis ? *ell : *base);
                pe->children.push_back(std::move(entry));
                entry = std::move(pe);
            }
            bases.push_back(std::move(entry));
        }

        std::size_t consumed = cur - i;
        // A lone pack-expanded base still needs the BaseSpecList
        // wrapper: the expansion turns one slot into N BaseSpecs, and
        // only a list node has room for them.
        if (bases.size() == 1 && !saw_pack) {
            return {consumed, std::move(bases.front())};
        }
        auto list = fresh(NodeKind::BaseSpecList, *colon, *bases.back());
        for (auto& b : bases) list->children.push_back(std::move(b));
        return {consumed, std::move(list)};
    }
};

}  // namespace

RulePtr make_base_spec_rule() { return std::make_unique<BaseSpecRule>(); }
