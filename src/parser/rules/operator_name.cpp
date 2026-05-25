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
        std::size_t consumed = 2;

        if (arg->kind == NodeKind::TokenPunct
            && is_overloadable_punct(arg->punct_id)) {
            rep->punct_id = arg->punct_id;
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
                consumed = 3;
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
        } else {
            return {};
        }
        return {consumed, std::move(rep)};
    }
};

}  // namespace

RulePtr make_operator_name_rule() { return std::make_unique<OperatorNameRule>(); }
