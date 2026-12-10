#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// True when `right`, the node right of `x` in the class-head scan, is a
// declarator-id: a name following a name or a template-id's closing
// `>`. Only the contextual `final` ([class.pre]/1) or a GNU / MS
// attribute may follow a class-head-name.
bool elaborated_declarator_follows(const Node& x, const Node& right) {
    const bool right_is_name = right.kind == NodeKind::TokenId
        || right.kind == NodeKind::NameRef
        || right.kind == NodeKind::QualifiedName
        || right.kind == NodeKind::TemplateId;
    if (!right_is_name || right.text == "final"
        || right.text == "__attribute__" || right.text == "__attribute"
        || right.text == "__declspec") {
        return false;
    }
    return x.kind == NodeKind::TokenId || x.kind == NodeKind::NameRef
        || x.kind == NodeKind::QualifiedName
        || x.kind == NodeKind::TemplateId
        || is_punct(&x, PunctuatorId::Greater)
        || is_punct(&x, PunctuatorId::RightShift);
}

// `{ … }` → `Block` (general case) or `ClassBody` (when the brace
// block is preceded by a `class/struct NameRef [optional inheritance]`
// header). The class-body classification is done here rather than via
// a post-pass because expression rules (notably func-call) inside the
// body must not see it as a generic Block — `Foo();` in a class is a
// ctor declaration, not a call statement.
class BlockRule : public Rule {
public:
    std::string_view name() const override { return "block"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_first_punct_id(PunctuatorId pid) const override { return pid == PunctuatorId::LeftBrace; }
    bool produces_raw_container() const override { return true; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lb = peek(p, i);
        if (!is_punct(lb, PunctuatorId::LeftBrace)) return {};
        int depth = 1;
        std::size_t j = i + 1;
        while (j < p.children.size()) {
            const Node* x = p.children[j].get();
            if (is_punct(x, PunctuatorId::LeftBrace)) ++depth;
            else if (is_punct(x, PunctuatorId::RightBrace)) {
                if (--depth == 0) break;
            }
            ++j;
        }
        if (j >= p.children.size()) return {};
        const Node* rb = p.children[j].get();

        // Scan leftward through tokens that can appear in a class head
        // (the name, optional inheritance shape). If we hit a
        // class/struct keyword, this is a ClassBody. Anything outside
        // the allowed set stops the scan. Tombstone slots from prior
        // firings are skipped transparently — without that, an
        // already-folded AttributeList between `struct` and the name
        // (`struct [[gnu::packed]] Foo { ... }`) would leave tombstones
        // that hide the class-key from this scan.
        //
        // Cap how many alive siblings we walk to avoid an O(N) scan
        // per `{` firing when there's no class context (typical for a
        // function-body Block sitting deep in a tree with lots of
        // tombstones from prior firings). A class head only sits ~5–8
        // alive tokens before the brace.
        bool is_class_body = false;
        KeywordId class_kw = KeywordId::Invalid;
        std::size_t alive_walked = 0;
        constexpr std::size_t kMaxAliveLookback = 16;
        // #2920 — a `::template` skipped below must sit in a BASE clause:
        // the scan has to meet that clause (its `:`, or a folded
        // BaseSpec / BaseSpecList) before the class key. Without one it
        // is an elaborated type (`struct Outer<int>::template In<int>
        // gv{};`), whose braces are an initializer or a body.
        bool template_kw_pending = false;
        // The node visited just before `x`, i.e. `x`'s right neighbour.
        const Node* right = nullptr;
        for (std::size_t scan = i; scan > 0 && alive_walked < kMaxAliveLookback;) {
            --scan;
            // Skip over tombstones (left behind by prior firings that
            // consumed multiple raw children but reused only the first
            // slot). They DON'T count against the alive-walked cap.
            while (scan > 0 && p.children.kind_at(scan) >= kNodeKindSlots) --scan;
            const Node* x = peek(p, scan);
            if (!x) break;
            ++alive_walked;
            const Node* right_of_x = right;
            right = x;
            // A name right after a name (or a template-id's `>`) is a
            // DECLARATOR-id: a class-head-name and a base-specifier are
            // never followed by one ([class.pre]/1 — only `final` may), so
            // the class key ahead is an elaborated type specifier
            // (`struct ns::B gv{};`, `struct B mk() { … }`) and the braces
            // are an initializer or a function body (parser.cpp
            // `detect_class_head_raw` asks the same of raw tokens).
            if (!is_class_body && right_of_x
                && elaborated_declarator_follows(*x, *right_of_x)) {
                break;
            }
            if (x->kind == NodeKind::TokenKw) {
                if (x->keyword_id == KeywordId::Enum) {
                    // `enum class Name { … }` and `enum Name { … }` —
                    // the body is an enumerator list, not a class body.
                    is_class_body = false;
                    class_kw = KeywordId::Invalid;
                    break;
                }
                if (x->keyword_id == KeywordId::Class
                    || x->keyword_id == KeywordId::Struct
                    || x->keyword_id == KeywordId::Union) {
                    if (template_kw_pending) {
                        is_class_body = false;
                        class_kw = KeywordId::Invalid;
                        break;
                    }
                    is_class_body = true;
                    class_kw = x->keyword_id;
                    continue;  // keep scanning — `enum class …` overrides.
                } else if (x->keyword_id == KeywordId::Public
                           || x->keyword_id == KeywordId::Private
                           || x->keyword_id == KeywordId::Protected) {
                    continue;  // base-spec access keyword
                } else if (x->keyword_id == KeywordId::Virtual) {
                    continue;  // virtual-base keyword in raw base-spec
                } else if (x->keyword_id == KeywordId::Alignas) {
                    continue;  // `class alignas(N) Foo { … }`
                } else if (x->keyword_id == KeywordId::Template) {
                    // #2920 — the `template` disambiguator of a base
                    // named through a member template of a dependent
                    // class, `: Outer<T>::template AI<T>`
                    // ([temp.names]/5). Transparent only right after a
                    // raw `::`, so a template HEAD (`template<…>
                    // struct S {`) still ends the scan as before, and
                    // only if a base clause follows
                    // (`template_kw_pending`).
                    const std::size_t before = index_alive_offset(p, scan, -1);
                    if (before != static_cast<std::size_t>(-1)
                        && is_punct(peek(p, before),
                                    PunctuatorId::ScopeResolution)) {
                        template_kw_pending = true;
                        continue;
                    }
                }
                break;
            }
            if (x->kind == NodeKind::BaseSpec
                || x->kind == NodeKind::BaseSpecList
                || is_punct(x, PunctuatorId::Colon)) {
                template_kw_pending = false;
            }
            if (x->kind == NodeKind::NameRef
                || x->kind == NodeKind::QualifiedName
                // `struct Box<int> { … }` — class spec head carries a
                // TemplateId as the class name; treat it as transparent
                // for the class-body classification.
                || x->kind == NodeKind::TemplateId
                || x->kind == NodeKind::BaseSpec
                || x->kind == NodeKind::BaseSpecList
                || is_punct(x, PunctuatorId::Colon)
                || is_punct(x, PunctuatorId::Comma)
                // `struct B : ns::A { … }` — the `::` between
                // namespace and class names may not have folded into
                // QualifiedName before block fires (block runs at
                // higher priority than qualified-name). Treat raw
                // `::` as transparent so the class-head detection
                // doesn't bail before reaching the class-key.
                || is_punct(x, PunctuatorId::ScopeResolution)
                // `alignas(N)` between `class` and the class name —
                // skip the paren and the keyword.
                || x->kind == NodeKind::ParenGroup
                || x->kind == NodeKind::ParenExpr
                // `class [[deprecated]] Foo { … }` — attribute
                // between class-key and name is transparent for
                // class-head classification.
                || x->kind == NodeKind::AttributeList) {
                continue;
            }
            // `struct Box<int> { … }` — when block fires before
            // template-id has formed, the raw `<args>` sits between
            // the class name and the brace. Recognise the closing
            // `>` and skip back over a matched `<…>` span so the
            // outer scan can keep walking toward the `struct`
            // keyword. Inner content (BuiltinType, NameRef, etc.)
            // is treated as opaque template-arg material.
            if (is_punct(x, PunctuatorId::Greater)
                || is_punct(x, PunctuatorId::RightShift)) {
                // `>>` closes two nested template-id `<`s (`A<B<T>>`)
                // — count it as 2.
                int depth = is_punct(x, PunctuatorId::RightShift) ? 2 : 1;
                std::size_t back = scan;
                while (back > 0 && depth > 0) {
                    --back;
                    const Node* y = peek(p, back);
                    if (is_punct(y, PunctuatorId::Greater)) ++depth;
                    else if (is_punct(y, PunctuatorId::RightShift)) depth += 2;
                    else if (is_punct(y, PunctuatorId::Less)) --depth;
                }
                if (depth == 0) {
                    // Position the outer scan past the matched `<`.
                    scan = back;
                    continue;
                }
            }
            // `Ts...` inside a template-arg list — transparent for
            // class-head walkback.
            if (is_punct(x, PunctuatorId::Ellipsis)) continue;
            break;
        }

        auto rep = fresh(is_class_body ? NodeKind::ClassBody : NodeKind::Block,
                         *lb, *rb);
        if (is_class_body) rep->keyword_id = class_kw;
        for (std::size_t k = i + 1; k < j; ++k) {
            rep->children.push_back(std::move(p.children[k]));
        }
        return {j - i + 1, std::move(rep)};
    }
};

}  // namespace

RulePtr make_block_rule() { return std::make_unique<BlockRule>(); }
