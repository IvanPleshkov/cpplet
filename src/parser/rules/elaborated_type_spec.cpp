#include "parser/rules/all.h"
#include "parser/rule_helpers.h"
#include "parser/angle_disambig.h"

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
    // Does the class-key at `i` open a template ARGUMENT — `tp<struct S>`,
    // `pair<int, struct S*>`, `static_cast<struct S*>(p)` — not a template
    // parameter (`template<class T, class U>`, `[]<class T>`)? The skeleton
    // sees raw angles: walk left to the `<` that is open here and ask what
    // stands before it.
    static bool opens_template_argument(const Node& p, std::size_t i) {
        if (!is_punct(peek(p, i, -1), PunctuatorId::Less)
            && !is_punct(peek(p, i, -1), PunctuatorId::Comma)) return false;
        int depth = 0;
        for (long k = -1; k > -64; --k) {
            const Node* b = peek(p, i, k);
            if (!b || is_punct(b, PunctuatorId::Semicolon)) return false;
            if (is_punct(b, PunctuatorId::Greater)) ++depth;
            if (is_punct(b, PunctuatorId::RightShift)) depth += 2;
            if (!is_punct(b, PunctuatorId::Less)) continue;
            if (depth-- > 0) continue;
            const Node* head = peek(p, i, k - 1);
            return head && (head->kind == NodeKind::NameRef
                            || is_kw(head, KeywordId::StaticCast)
                            || is_kw(head, KeywordId::ReinterpretCast)
                            || is_kw(head, KeywordId::ConstCast)
                            || is_kw(head, KeywordId::DynamicCast));
        }
        return false;
    }

    // `struct X<int> g{42};` at a statement start: a declarator follows the
    // list. A specialization has a body, a base clause or a `;` there —
    // and can look like a statement start behind a requires-expression
    // (`template <class T> requires requires { … } struct X<T> { … };`).
    static bool declares_with_template_id(const Node& p, std::size_t i) {
        if (!type_starts_statement(p, i)) return false;
        const std::size_t lt = index_alive_offset(p, i, 2);
        const angle::Match m =
            angle::match_forward(p, lt, angle::kFwdTemplateIdClose);
        if (!m.matched || m.split_close) return false;
        const Node* next = peek(p, m.close_idx, 1);
        return next && ((next->kind == NodeKind::NameRef && next->text != "final")
                        || is_punct(next, PunctuatorId::Star)
                        || is_punct(next, PunctuatorId::Amp)
                        || is_kw(next, KeywordId::Const));
    }

public:
    std::string_view name() const override { return "elaborated-type-spec"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override {
        return kid == KeywordId::Class
            || kid == KeywordId::Struct
            || kid == KeywordId::Union
            // w1-r2 — `enum E e` is the same elaborated-type-specifier
            // ([dcl.type.elab]/1 `enum nested-name-specifier(opt)
            // identifier`); `enum class` / `enum E : T` / `enum E { … }`
            // / `enum E;` are refused below exactly like the class forms.
            || kid == KeywordId::Enum;
    }
    // Allowed parents cover declaration-style contexts where C-style
    // elaborated-type-specifiers naturally show up:
    //   * Root / NamespaceBody — `struct Tag *p;` at file scope.
    //   * Block — `struct Tag var = …;` inside a function body.
    //   * ClassBody — `struct Tag member;` as a field type.
    //   * ParamList — `void f(struct Tag p)` after the param list
    //     has been built.
    //   * ParenGroup — a function declarator's still-raw parameter
    //     paren, `int get(struct W* w)` (w1-r2). This rule is
    //     SKELETON-ONLY (spike_rules.cpp) and the skeleton runs before
    //     any ParamList exists, so the ParamList arm above never
    //     fires: the leftover class-key made `param-list` bail (its
    //     first child was a TokenKw, not a type), `W * w` folded as a
    //     BinaryOp and the declaration stayed loose tokens — the TU
    //     never declared `get` at all. Inside a paren the rule fires
    //     only at the START of a comma-separated slot, the one place a
    //     type-specifier can begin there (`f(struct W* p, enum E e)`,
    //     `sizeof(struct W)`, `(struct W*)q`), and folds only the
    //     class-key away, so the paren has exactly the shape
    //     `f(W* p, E e)` has.
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root
            || k == NodeKind::NamespaceBody
            || k == NodeKind::Block
            || k == NodeKind::ClassBody
            || k == NodeKind::ParamList
            || k == NodeKind::ParenGroup;
    }
    std::size_t lookforward() const override { return 8; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        if (!kw || kw->kind != NodeKind::TokenKw) return {};
        if (kw->keyword_id != KeywordId::Class
            && kw->keyword_id != KeywordId::Struct
            && kw->keyword_id != KeywordId::Union
            && kw->keyword_id != KeywordId::Enum) return {};
        const bool in_paren = p.kind == NodeKind::ParenGroup;
        // In a paren: only at the start of a slot (see
        // accepts_parent_kind), after the slot's leading cv-qualifiers
        // or attributes (`const struct S& c`, `[[maybe_unused]] enum E`).
        if (in_paren) {
            for (long k = -1; static_cast<long>(i) + k >= 0; --k) {
                const Node* b = peek(p, i, k);
                if (!b || is_punct(b, PunctuatorId::Comma)) break;
                if (is_kw(b, KeywordId::Const) || is_kw(b, KeywordId::Volatile)
                    || b->kind == NodeKind::AttributeList
                    // `[[…]]`, not folded yet in the skeleton.
                    || (b->kind == NodeKind::BracketGroup
                        && b->children.size() == 1 && b->children[0]
                        && b->children[0]->kind == NodeKind::BracketGroup)) {
                    continue;
                }
                // `sort<int, struct S>(a)` as an argument or a parameter.
                if (opens_template_argument(p, i)) break;
                return {};
            }
        }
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
            // `enum E { … }` before enum-decl folded it.
            if (after->kind == NodeKind::Block) return {};
            // `using T = struct S;`, `new struct S;` name the type; a bare
            // `struct S;` declares it.
            if (is_punct(after, PunctuatorId::Semicolon)
                && !is_punct(peek(p, i, -1), PunctuatorId::Assign)
                && !is_kw(peek(p, i, -1), KeywordId::New)) return {};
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
            // leave the spec un-registered. CB-50. In a parameter, a cast
            // or a template argument no specialization can be defined, and
            // a statement may start with `struct X<int> g;` (#1826).
            if (is_punct(after, PunctuatorId::Less) && !in_paren
                && !opens_template_argument(p, i)
                && !declares_with_template_id(p, i)) return {};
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
            if ((is_punct(before, PunctuatorId::Less)
                 // A comma in a PAREN separates parameters (the slot-start
                 // rule above); elsewhere it is a template-parameter list.
                 || (!in_paren && is_punct(before, PunctuatorId::Comma)))
                && !opens_template_argument(p, i)) return {};
            // #2778 — …except in a lambda's template-parameter-list,
            // which a call argument holds as loose tokens of the paren:
            // `app([]<class T, class U>(T t, U u) {…})`.
            if (in_paren && is_punct(before, PunctuatorId::Comma)
                && in_lambda_template_head(p, i)) return {};
            if (is_kw(before, KeywordId::Friend)) return {};
            // `enum class Name` / `enum struct Name` — the `class` /
            // `struct` here is part of the enum-key, not an
            // elaborated-type-specifier.
            if (is_kw(before, KeywordId::Enum)) return {};
            if (is_template_template_parameter_key(p, i)) return {};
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
        // #1825 — the ONE marker the fold leaves: an unqualified NameRef
        // keeps its class-key in `keyword_id` (unused on a NameRef
        // otherwise), so scope_builder can apply [dcl.type.elab]/2 +
        // [basic.scope.pdecl]/7 — `struct W` that names no visible type
        // DECLARES the class. `enum` is not marked: an opaque enum
        // cannot be declared by an elaborated-type-specifier.
        // Neither marker goes on the head of `struct n::S` or
        // `struct X<int>`: that name is not the class the key introduces.
        const Node* next = peek(p, i, 2);
        const bool whole_name = out->kind == NodeKind::NameRef
            && !is_punct(next, PunctuatorId::ScopeResolution)
            && !is_punct(next, PunctuatorId::Less);
        if (whole_name && kw->keyword_id != KeywordId::Enum) {
            out->keyword_id = kw->keyword_id;
        }
        // #3071 — the lasting marker, for `enum` too (NodePayload).
        if (whole_name) out->is_elaborated_type = true;
        return {name_idx + 1 - i, std::move(out)};
    }
};

}  // namespace

RulePtr make_elaborated_type_spec_rule() {
    return std::make_unique<ElaboratedTypeSpecRule>();
}
