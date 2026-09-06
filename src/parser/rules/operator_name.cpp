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
        } else if (arg->kind == NodeKind::BuiltinType) {
            // Conversion operator with builtin target: `operator int()`,
            // `operator unsigned long()`, ...
            rep->keyword_id = arg->keyword_id;
            rep->type_modifiers = arg->type_modifiers;
        } else if (arg->kind == NodeKind::NameRef) {
            // Conversion operator with a user-defined target type:
            // `operator MyClass()`. Stash the type's spelling in
            // `text`; downstream stages compose `operator <text>`.
            rep->text = arg->text;
        } else if (arg->kind == NodeKind::QualifiedType) {
            // #814 — cv-QUALIFIED conversion target: `operator const
            // char*()`, `operator const MyClass&()`. The two branches
            // above flatten a BARE target into `keyword_id` / `text`,
            // and a `QualifiedType` wrapper has nowhere to go in that
            // flat encoding — so the whole target type rides as the
            // OperatorName's ONE child instead. This is the only
            // spelling that gives an OperatorName a child, which is
            // what `conv_target_of_operator_name` keys on; every other
            // form stays a leaf, so no existing consumer changes.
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
            const Node* base = arg;
            while (base->kind == NodeKind::QualifiedType) {
                if (base->children.size() != 1 || !base->children[0]) {
                    return {};
                }
                base = base->children[0].get();
            }
            if (base->kind != NodeKind::BuiltinType
                && base->kind != NodeKind::NameRef) return {};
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
