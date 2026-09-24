#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

bool is_overloadable_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::Amp:
        case PunctuatorId::Pipe:
        case PunctuatorId::Caret:
        case PunctuatorId::Tilde:
        case PunctuatorId::LogicalNot:
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
        case PunctuatorId::Less:
        case PunctuatorId::Greater:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship:
        case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr:
        case PunctuatorId::LeftShift:
        case PunctuatorId::RightShift:
        case PunctuatorId::Assign:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign:
        case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus:
        case PunctuatorId::Arrow:
        case PunctuatorId::ArrowStar:
        case PunctuatorId::Comma:
            return true;
        default:
            return false;
    }
}

// #1217 — is the conversion target at `i+1` still only the HEAD of a
// bigger conversion-type-id? This rule runs in the SKELETON composer
// ahead of `qualified-name` and `template-id-typed` in the same
// restart-zero loop (skeleton_compose.cpp), so on the first sweep
// `operator W<int>` / `operator ns::W<int>` present a bare NameRef or
// a half-built QualifiedName with the rest of the type still raw
// siblings. Folding there would file the conversion under the head
// alone and strand `< int >` in the ClassBody — `conversion-op-decl`
// never sees its silhouette, the class gets NO conversion function,
// and `W<int> r = s;` silently degrades to a value-initialised `r`.
// Declining lets those two composers run; the restart-zero loop then
// re-enters here with the WHOLE target. Same deferral the
// `constrained-auto` composer uses for `ns::C auto` / `C<int> auto`.
bool target_still_growing(Node& p, std::size_t i) {
    const Node* after = peek(p, i, 2);
    return is_punct(after, PunctuatorId::Less)
        || is_punct(after, PunctuatorId::ScopeResolution);
}

// Does `t` bottom out in a conversion-type-id the ONE shared speller
// (`spell_conversion_target`, ast.cpp) can put in a symbol-table key?
// Anything else is not a conversion-operator name and must stay
// unfolded rather than fold into an OperatorName nothing downstream
// can spell.
bool spellable_conversion_target(const Node& t) {
    const Node* base = &t;
    while (base->kind == NodeKind::QualifiedType) {
        if (base->children.size() != 1 || !base->children[0]) return false;
        base = base->children[0].get();
    }
    if (base->kind == NodeKind::BuiltinType) return true;
    if (base->kind == NodeKind::NameRef) return !base->text.empty();
    std::string probe;
    return spell_conversion_target(*base, probe);
}

// `[operator, <op>]` → OperatorName. `<op>` is one of:
//   - a single overloadable punctuator (`+`, `<<`, `==`, …) → punct_id
//   - an empty ParenGroup (for `operator()`)            → punct_id=LeftParen
//   - an empty BracketGroup (for `operator[]`)           → punct_id=LeftBracket
//   - `new` / `delete`                                   → keyword_id
//
// The resulting OperatorName plays the role of a function-name slot
// in func-decl / func-def: it satisfies the "name" position via the
// same is_name_for_decl helper they use.
class OperatorNameRule : public Rule {
public:
    std::string_view name() const override { return "operator-name"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId kid) const override { return kid == KeywordId::Operator; }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* kw = peek(p, i);
        const Node* arg = peek(p, i, 1);
        if (!is_kw(kw, KeywordId::Operator)) return {};
        if (!arg) return {};

        auto rep = fresh(NodeKind::OperatorName, *kw, *arg);
        // #1209 — counted in ALIVE siblings (what `peek` walks); the
        // conversion to the RAW span `RuleResult::consumed` wants
        // happens once, at the return.
        std::size_t alive = 2;

        if (arg->kind == NodeKind::TokenPunct
            && is_overloadable_punct(arg->punct_id)) {
            rep->punct_id = arg->punct_id;
            // #655 — explicit call of a FREE operator function:
            // `operator+(a, b)`. In that position the pair must become
            // the NameRef spelling downstream stages resolve (mirror
            // of member-access's #622 leg), or the enclosing statement
            // never folds. A LEFT PIN is required (the #598/#599
            // lesson): only anchors that cannot open a declarator
            // convert — `=` `,` `;` `==` `!=` `return`, or the head
            // position of an argument/init slot. Everything else
            // (return type to the left, `*`/`&` of a declarator,
            // `::` qualification, `.`/`->` member form) keeps the
            // OperatorName shape for func-def / func-decl /
            // qualified-name / member-access to claim. The call tail
            // is also required, like #622: a free operator name is
            // only ever usable as a callee.
            // The rule fires on pass 1, when the call tail may still
            // be the raw `(` token — accept both the folded and the
            // raw silhouette.
            const Node* tail = peek(p, i, 2);
            if (tail && (tail->kind == NodeKind::ParenGroup
                          || tail->kind == NodeKind::ParenExpr
                          || is_punct(tail, PunctuatorId::LeftParen))) {
                bool expr_pin = false;
                const Node* prev = (i > 0) ? peek(p, i, -1) : nullptr;
                if (prev) {
                    if (prev->kind == NodeKind::TokenPunct) {
                        switch (prev->punct_id) {
                            case PunctuatorId::Assign:
                            case PunctuatorId::Comma:
                            case PunctuatorId::Semicolon:
                            case PunctuatorId::Equal:
                            case PunctuatorId::NotEqual:
                            case PunctuatorId::LogicalNot:
                                expr_pin = true;
                                break;
                            default:
                                break;
                        }
                    } else if (is_kw(prev, KeywordId::Return)
                                || is_kw(prev, KeywordId::CoReturn)) {
                        expr_pin = true;
                    }
                } else {
                    expr_pin = p.kind == NodeKind::ParenGroup
                        || p.kind == NodeKind::ParenExpr
                        || p.kind == NodeKind::ArgList
                        || p.kind == NodeKind::InitList
                        || p.kind == NodeKind::Block;
                }
                if (expr_pin) {
                    std::string_view sp = spell_operator_punct(arg->punct_id);
                    if (!sp.empty()) {
                        auto nr = fresh(NodeKind::NameRef, *kw, *arg);
                        nr->text = sp;
                        const std::size_t span = raw_span(p, i, 2);
                        if (!span) return {};
                        return {span, std::move(nr)};
                    }
                }
            }
        } else if (arg->kind == NodeKind::ParenGroup
                    && arg->children.empty()) {
            rep->punct_id = PunctuatorId::LeftParen;
        } else if (arg->kind == NodeKind::BracketGroup
                    && arg->children.empty()) {
            rep->punct_id = PunctuatorId::LeftBracket;
        } else if (is_kw(arg, KeywordId::New) || is_kw(arg, KeywordId::Delete)) {
            rep->keyword_id = arg->keyword_id;
            // Array form: `operator new[]` / `operator delete[]`. The
            // trailing empty BracketGroup belongs to the operator
            // name; without consuming it here the brackets stay as a
            // raw `[]` slot that the lambda-expr rule subsequently
            // picks up as an empty capture list, mis-parsing the
            // rest of the declarator. Mark the array form via
            // `punct_id = LeftBracket` so the resolver / mangler can
            // distinguish `operator new` from `operator new[]` when
            // needed. Required so std/new's placement-`new[]` and
            // `delete[]` overloads parse correctly — without it the
            // file beyond those decls is mis-parsed and later
            // partial specs like `unique_ptr<T[], Deleter>` don't
            // fold. CB-130.
            const Node* third = peek(p, i, 2);
            if (third && third->kind == NodeKind::BracketGroup
                && third->children.empty()) {
                rep->punct_id = PunctuatorId::LeftBracket;
                alive = 3;
            }
        } else if (is_kw(arg, KeywordId::Decltype)) {
            // #1223 r3 — `operator decltype(auto)()` ([class.conv.fct]/8,
            // [dcl.spec.auto]): a deduced conversion-type-id. This rule
            // runs in the SKELETON composer, before the main pass's
            // `decltype-expr` folds `[decltype, (auto)]`, so the target
            // is still the keyword + its ParenGroup here; no branch
            // claimed it before r3, the declaration stayed raw tokens
            // in the ClassBody and the class silently had no conversion
            // function. The DecltypeExpr built here is the shape
            // `decltype-expr` builds (its placeholder arm), so resolve_
            // auto deduces the synthesised return type as for any
            // `decltype(auto) f()`. `operator decltype(expr)()` is
            // valid C++ too, but the shared speller cannot put an
            // expression in a key: it stays unfolded, as before.
            const Node* grp = peek(p, i, 2);
            if (!grp || grp->kind != NodeKind::ParenGroup
                || grp->children.size() != 1 || !grp->children[0]) {
                return {};
            }
            const Node& only = *grp->children[0];
            if (only.kind != NodeKind::BuiltinType
                || only.keyword_id != KeywordId::Auto) {
                return {};
            }
            auto dt = fresh(NodeKind::DecltypeExpr, *arg, *grp);
            dt->children.push_back(deep_copy(only));
            rep->children.push_back(std::move(dt));
            rep->end_loc = grp->end_loc;
            alive = 3;
        } else if (arg->kind == NodeKind::BuiltinType) {
            // Conversion operator with builtin target: `operator int()`,
            // `operator unsigned long()`, ... #1223 r2 — the target
            // rides as the OperatorName's ONE child like every other
            // conversion-type-id (see the TemplateId branch below), so
            // there is ONE encoding and ONE speller for a conversion
            // name. The flat `keyword_id` + `type_modifiers` encoding
            // this used to write had twin spellers in `scope_builder`
            // and `lower_collect`, and the second dropped the
            // modifiers: `operator int` and `operator unsigned long`
            // became two IR methods with ONE name.
            rep->children.push_back(deep_copy(*arg));
        } else if (arg->kind == NodeKind::NameRef) {
            // #1217 — DEFER while the target is still only the HEAD of
            // a bigger conversion-type-id. This rule runs in the
            // SKELETON composer, ahead of `qualified-name` and
            // `template-id-typed` in the same restart-zero loop
            // (skeleton_compose.cpp), so on the first sweep
            // `operator W<int>` and `operator ns::W` present their
            // target as a BARE NameRef with the rest of the type still
            // raw siblings. Folding here would file the conversion
            // under the head alone (`operator W`, `operator ns`) and
            // strand `< int >` / `:: W` in the ClassBody, which is
            // exactly #1217: `conversion-op-decl` never sees its
            // silhouette, the class gets NO conversion function and
            // `W<int> r = s;` silently degrades to a value-initialised
            // `r`. Declining lets the two composers that own those
            // shapes run first; the restart-zero loop then re-enters
            // here with a TemplateId / QualifiedName argument, which
            // the branch below claims whole. Same deferral the
            // `constrained-auto` composer uses for `ns::C auto` /
            // `C<int> auto`.
            if (target_still_growing(p, i)) return {};
            // Conversion operator with a user-defined target type:
            // `operator MyClass()`. #1223 r2 — the NameRef rides as
            // the ONE child (it used to be flattened into `text`), so a
            // class template's `operator T()` is substituted with the
            // rest of the member and its instance spells `operator
            // int` from the name itself.
            rep->children.push_back(deep_copy(*arg));
        } else if (arg->kind == NodeKind::TemplateId
                    || arg->kind == NodeKind::QualifiedName) {
            // #1217 — a conversion-type-id that is a TEMPLATE-ID
            // (`operator W<int>()`) or a QUALIFIED name, possibly
            // ending in one (`operator std::string()`, `operator
            // ns::W<int>()`). Neither flattens into the `text` /
            // `keyword_id` encoding the bare-name branches use — the
            // template arguments have nowhere to go, and dropping them
            // is #1217 — so the whole target rides as the
            // OperatorName's ONE child, the #814 encoding
            // `conv_target_of_operator_name` keys on. From there
            // `conversion-op-decl` deep-copies it into the synthesised
            // RETURN type (which is what the IR's class -> class
            // conversion arm matches on, by type identity, not by
            // name) and `scope_builder` / `lower_collect` spell the
            // symbol key and the IR handle through the one shared
            // `spell_conversion_target`.
            // The same deferral: `ns::W` folds before `template-id-
            // typed` gets to `ns::W<int>`, so a QualifiedName still
            // trailed by `<` is only half the conversion-type-id.
            if (target_still_growing(p, i)) return {};
            if (!spellable_conversion_target(*arg)) return {};
            rep->children.push_back(deep_copy(*arg));
        } else if (arg->kind == NodeKind::QualifiedType) {
            // #814 — cv-QUALIFIED conversion target: `operator const
            // char*()`, `operator const MyClass&()`. The whole target
            // type rides as the OperatorName's ONE child — the encoding
            // every conversion-type-id uses since #1223 r2, and what
            // `conv_target_of_operator_name` keys on (the punctuator /
            // `new` / `delete` / literal operators stay leaves).
            //
            // Without this branch the run `[operator, QualifiedType,
            // *, (), const]` never folded at all: `conversion-op-decl`
            // only accepts an OperatorName head, so the declaration
            // stayed raw sibling tokens in the ClassBody, the class had
            // no conversion function, and `const char* p = x;` lowered
            // to a struct-payload read that yields null — a silent
            // wrong value, not a diagnostic.
            //
            // The target must bottom out in a shape the other two
            // branches would have accepted; anything else is not a
            // conversion-operator name and must stay unfolded.
            if (!spellable_conversion_target(*arg)) return {};
            rep->children.push_back(deep_copy(*arg));
        } else if ((arg->kind == NodeKind::TokenStringLit
                     || arg->kind == NodeKind::StringLit)
                    && arg->text.empty()
                    && !arg->ud_suffix.empty()) {
            // User-defined literal operator: `operator""_kg(...)`.
            // The lexer collapses `""_kg` into a single empty-content
            // StringLit with `ud_suffix = "_kg"`. Mark the
            // OperatorName by stashing the suffix in `ud_suffix` (so
            // it's distinguishable from a user-typed conversion).
            rep->ud_suffix = arg->ud_suffix;
        } else if ((arg->kind == NodeKind::TokenStringLit
                     || arg->kind == NodeKind::StringLit)
                    && arg->text.empty()
                    && arg->ud_suffix.empty()) {
            // #672 — the SPACE spelling `operator"" _kg(...)`
            // ([over.literal]'s original C++11 form): the suffix is a
            // separate identifier token, so the lexer cannot collapse
            // it into the string literal. Accept the three-node
            // silhouette and produce byte-identically the same
            // OperatorName the joined form produces.
            const Node* suffix = peek(p, i, 2);
            if (!suffix
                || (suffix->kind != NodeKind::TokenId
                     && suffix->kind != NodeKind::NameRef)
                || suffix->text.empty()) {
                return {};
            }
            rep->ud_suffix = suffix->text;
            rep->end_loc = suffix->end_loc;
            alive = 3;
        } else {
            return {};
        }
        const std::size_t consumed = raw_span(p, i, alive);
        if (!consumed) return {};
        return {consumed, std::move(rep)};
    }
};

}  // namespace

RulePtr make_operator_name_rule() { return std::make_unique<OperatorNameRule>(); }
