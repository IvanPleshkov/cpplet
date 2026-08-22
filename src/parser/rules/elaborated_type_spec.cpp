#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// `(struct|class|union) NameRef` in non-definition contexts collapses
// to just the NameRef. Used by C-style elaborated-type-specifiers
// like `struct tm s = {.tm_year = 0};` where `struct` is purely
// redundant disambiguation — the name `tm` alone suffices in C++
// once the type is in scope.
//
// Fires AFTER `class-decl` / `enum-decl` so that real class
// definitions and forward declarations (`struct Foo;` / `struct Foo
// {…}`) keep priority. We refuse to fire when the next slot is the
// shape of a class definition (`{` / ClassBody), forward declaration
// (`;`), or base-spec colon (`:`) — those are class-decl's territory.
class ElaboratedTypeSpecRule : public Rule {
public:
    std::string_view name() const override { return "elaborated-type-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Class
            || kid == KeywordId::Struct
            || kid == KeywordId::Union;
    }
    // Allowed parents cover declaration-style contexts where C-style
    // elaborated-type-specifiers naturally show up:
    //   * Root / NamespaceBody — `struct Tag *p;` at file scope.
    //   * Block — `struct Tag var = …;` inside a function body.
    //   * ClassBody — `struct Tag member;` as a field type.
    //   * ParamList — `void f(struct Tag p)` after the param list
    //     has been built.
    // ParenGroup is intentionally excluded: `sizeof(struct Tag)` /
    // `alignof(struct Tag)` / cast arguments go through their own
    // rules with the bare class-key preserved, and folding the
    // elaborated spec there leaves the surrounding paren in a
    // tombstone-laden shape that crashes downstream rules. Function-
    // declaration paths handle the elaborated spec through the
    // ParamList path instead (the param-list rule's pre-fold sees
    // the still-raw paren; but the elab rule doesn't fire there —
    // it fires on the ParamList post-fold).
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::Block
            || k == NodeKind::ClassBody
            || k == NodeKind::ParamList;
    }
    std::size_t lookforward() const override { return 8; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        if (!kw || kw->kind != NodeKind::TokenKw) return {};
        if (kw->keyword_id != KeywordId::Class
            && kw->keyword_id != KeywordId::Struct
            && kw->keyword_id != KeywordId::Union) return {};
        const Node* name = peek(p, i, 1);
        if (!name) return {};
        if (name->kind != NodeKind::NameRef
            && name->kind != NodeKind::QualifiedName) return {};
        // Walk forward over a still-raw `:: Name` chain before asking
        // what follows the name. In the SKELETON pass the qualified-
        // name rule has not run yet, so `struct R :: Ctx { … };` sits
        // here as five raw siblings and `after` was the `::` — none of
        // the refusals below matched, this rule ate `struct R`, and the
        // class definition was decapitated: the leftover
        // `QualifiedName ClassBody ;` never folded and the nested class
        // stayed incomplete for the whole TU (#844). The refusal has to
        // look past the WHOLE nested-name-specifier; the consumed range
        // stays `struct` + the first name either way, so a genuine
        // elaborated-type-specifier (`struct ns::Tag* p;`) still
        // collapses and qualified-name folds the rest as before.
        std::size_t after_off = 2;
        const Node* after = peek(p, i, static_cast<long>(after_off));
        while (is_punct(after, PunctuatorId::ScopeResolution)) {
            const Node* nxt = peek(p, i, static_cast<long>(after_off) + 1);
            if (!nxt || (nxt->kind != NodeKind::NameRef
                         && nxt->kind != NodeKind::TokenId
                         && nxt->kind != NodeKind::TemplateId
                         && nxt->kind != NodeKind::QualifiedName)) {
                break;
            }
            after_off += 2;
            after = peek(p, i, static_cast<long>(after_off));
        }
        // Refuse to fire on shapes that class-decl owns:
        //  * `struct Foo { ... };` — ClassBody follows.
        //  * `struct Foo;` — forward declaration.
        //  * `struct Foo : Base { ... };` — has a base-spec.
        //  * `struct Foo final ...` — class-level final keyword.
        // Anything else (var decl, param list, return type, cast,
        // template arg, …) is a type-spec context and we collapse.
        if (after) {
            if (after->kind == NodeKind::ClassBody) return {};
            if (is_punct(after, PunctuatorId::Semicolon)) return {};
            if (is_punct(after, PunctuatorId::Colon)) return {};
            if (after->kind == NodeKind::BaseSpec
                || after->kind == NodeKind::BaseSpecList) return {};
            if (after->kind == NodeKind::NameRef
                && after->text == "final") return {};
            // `struct Foo<args>` — class-template partial spec head.
            // The `<` opens a TemplateArgList; class-decl will fold
            // `struct Foo<args> : Base { … };` once template-id-typed
            // has wrapped `Foo<args>` into a TemplateId. Eating the
            // `struct` here would orphan the trailing brace/colon and
            // leave the spec un-registered. CB-50.
            if (is_punct(after, PunctuatorId::Less)) return {};
        }
        // Refuse to fire in contexts that own the `class T` /
        // `struct T` shape:
        //  * Template-parameter-list slot: `<` or `,` immediately
        //    before, or a `TemplateParamList` sibling left of us
        //    (template-template-param: `template<typename> class C`).
        //  * `friend class Foo;` — let the friend path see the head.
        // ParenGroup parent on its own is fine — that's the natural
        // template-param paren — but we additionally check the slot
        // left of us.
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (is_punct(before, PunctuatorId::Less)) return {};
            if (is_punct(before, PunctuatorId::Comma)) return {};
            if (is_kw(before, KeywordId::Friend)) return {};
            // `enum class Name` / `enum struct Name` — the `class` /
            // `struct` here is part of the enum-key, not an
            // elaborated-type-specifier.
            if (is_kw(before, KeywordId::Enum)) return {};
            if (before && before->kind == NodeKind::TemplateParamList) {
                return {};
            }
        }
        // Take ownership of the name node so it survives the slot
        // removal. Reuse the NameRef directly (start_loc spans the
        // class-key for IDE-friendly diagnostics later). The
        // consumed-range is `[i, name_idx]` — compute via
        // `index_alive_offset` so tombstones between the TokenKw
        // and the NameRef don't throw off the slot count.
        const std::size_t name_idx = index_alive_offset(p, i, 1);
        auto out = std::move(p.children[name_idx]);
        out->start_loc = kw->start_loc;
        return {name_idx + 1 - i, std::move(out)};
    }
};

}  // namespace

RulePtr make_elaborated_type_spec_rule() {
    return std::make_unique<ElaboratedTypeSpecRule>();
}
