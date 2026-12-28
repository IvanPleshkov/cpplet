#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

#include <deque>
#include <string>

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
        || is_punct(after, PunctuatorId::ScopeResolution)
        || is_kw(after, KeywordId::Auto);
}

// `operator C auto()` ([dcl.spec.auto.general]): the constraint `c` as the one
// child of the `auto` after it, as `unconstrain_placeholder_slot` writes the return
// type `C auto` (abbreviated_templates.cpp). Null when there is no `auto`.
NodePtr constrained_placeholder(const Node& c, const Node* after) {
    if (!after || after->kind != NodeKind::BuiltinType || after->keyword_id != KeywordId::Auto
        || !after->children.empty()) return nullptr;
    NodePtr placeholder = deep_copy(*after);
    placeholder->children.push_back(deep_copy(c));
    return placeholder;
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

// #3089 — the NameRef text of a literal operator, `operator""_k`, the
// key scope-builder's `operator_name_text` interns for its declaration.
// The AST outlives the parse, so the storage is never cleared (the
// `__anon_class_N` names in class_decl.cpp live the same way).
std::string_view literal_operator_name_text(std::string_view suffix) {
    static std::deque<std::string> storage;
    std::string name = "operator\"\"";
    name.append(suffix.data(), suffix.size());
    storage.push_back(std::move(name));
    return storage.back();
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
// #3059 — the left pin of a call by an unqualified conversion-function-
// id. No return type precedes a conversion DECLARATOR, so the statement-
// head anchors that pin a punctuator operator (`;`, a block's head, the
// statement before it, `else` / `do`, a header's paren) open a member
// declaration here (`int v; operator bool() const;`) and do not pin.
// Operand anchors do: an operator punctuator, `return`, the head of a
// paren / argument / bracket group, and — at an expression frame only —
// the ptr-operator, angle and `:` punctuators (`template<class T>
// operator T()` keeps its `>`).
bool conversion_call_pin(const Node& p, std::size_t i, const Node* call) {
    const Node* prev = peek(p, i, -1);
    if (!prev)
        return p.kind == NodeKind::ParenGroup || p.kind == NodeKind::ParenExpr
            || p.kind == NodeKind::ArgList || p.kind == NodeKind::BracketGroup;
    if (is_kw(prev, KeywordId::Return) || is_kw(prev, KeywordId::CoReturn))
        return true;
    if (prev->kind == NodeKind::ParenGroup) return explicit_call_pin(p, i);   // `(int)operator long()`
    if (prev->kind != NodeKind::TokenPunct) return false;
    if (prev->punct_id == PunctuatorId::Semicolon) return false;
    if (punct_pins_operator_call(prev->punct_id) || prev->punct_id == PunctuatorId::DotStar
        || prev->punct_id == PunctuatorId::ArrowStar) return true;
    if (p.kind == NodeKind::ClassBody || p.kind == NodeKind::NamespaceBody
        || p.kind == NodeKind::Root) return false;
    return expression_frame_call_pin(p, i, call);
}

// Is the operator-function-id at `i`, `tail` behind it, an operand of an expression? Without a
// parameter list it is no declarator: `auto p = &operator+;`, `apply(operator+, 1)`, `f = ::operator new;`.
// What a class or a namespace qualifies is named after the parse (parser_rescue.cpp), and so is what
// is alone in parentheses: `V (operator+)(V, V);` declares it, `f(operator+)` does not.
bool names_an_operand(const Node& p, std::size_t i, const Node* tail) {
    const Node* const before_it = peek(p, i, -1);
    if ((!before_it || is_punct(before_it, PunctuatorId::LeftParen))
        && (tail ? is_punct(tail, PunctuatorId::RightParen)
                 : p.kind == NodeKind::ParenGroup || p.kind == NodeKind::ParenExpr)) return false;
    if (is_punct(before_it, PunctuatorId::ScopeResolution)) {
        const Node* before = peek(p, i, -2);
        if (before && before->kind != NodeKind::TokenPunct && !is_kw(before, KeywordId::Return)
            && !is_kw(before, KeywordId::Using)) return false;
        if (is_punct(before, PunctuatorId::Greater)) return false;
    }
    return !tail || is_punct(tail, PunctuatorId::Semicolon) || is_punct(tail, PunctuatorId::Comma)
        || is_punct(tail, PunctuatorId::RightParen) || is_punct(tail, PunctuatorId::Colon)
        || is_punct(tail, PunctuatorId::Greater) || is_punct(tail, PunctuatorId::Question)
        || is_punct(tail, PunctuatorId::Equal) || is_punct(tail, PunctuatorId::NotEqual)
        || is_punct(tail, PunctuatorId::LogicalAnd) || is_punct(tail, PunctuatorId::LogicalOr);
}

// #655 — `explicit_call_pin` (rule_helpers.h) is the LEFT PIN for an
// explicit call of a free operator function; `paren-expr` shares it for
// the parenthesised callee `(operator+)(a, b)` (#2659).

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
            // #1218 — explicit template arguments sit between the name
            // and the call (`operator+ <int>(a, 4)`): a `<` after the
            // pinned name opens them, and template-id then folds the
            // NameRef head like any `f<int>(…)`.
            const Node* tail = peek(p, i, 2);
            const bool named = names_an_operand(p, i, tail);
            if (named || (tail && (tail->kind == NodeKind::ParenGroup
                          || tail->kind == NodeKind::ParenExpr
                          || is_punct(tail, PunctuatorId::LeftParen)
                          || is_punct(tail, PunctuatorId::Less)))) {
                if (named || explicit_call_pin(p, i)
                    || expression_frame_call_pin(p, i, tail)) {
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
        } else if ((arg->kind == NodeKind::ParenGroup
                     || arg->kind == NodeKind::BracketGroup)
                    && arg->children.empty()) {
            rep->punct_id = arg->kind == NodeKind::ParenGroup
                                ? PunctuatorId::LeftParen
                                : PunctuatorId::LeftBracket;
            // #1794 — an explicit call by the unqualified name of a
            // member `operator()` / `operator[]` (`return operator()(1);`,
            // [over.call]/[over.sub] via [class.mfct.non.static]/2: an
            // implicit `this->`): the #655 NameRef spelling under the
            // same left pin and call tail the punctuator operators use.
            // A declarator keeps the OperatorName — it always has a
            // return type or a qualifier to its left.
            // #3058 — explicit template arguments of a member
            // `template<class T> int operator()(T)` (`return
            // operator()<int>(1);`) sit between the name and the call,
            // as #1218 lets them for the punctuator operators.
            const Node* tail = peek(p, i, 2);
            if (tail && (tail->kind == NodeKind::ParenGroup
                          || tail->kind == NodeKind::ParenExpr
                          || is_punct(tail, PunctuatorId::LeftParen)
                          || is_punct(tail, PunctuatorId::Less))
                && (explicit_call_pin(p, i)
                    || expression_frame_call_pin(p, i, tail))) {
                auto nr = fresh(NodeKind::NameRef, *kw, *arg);
                nr->text = spell_operator_punct(rep->punct_id);
                const std::size_t span = raw_span(p, i, 2);
                if (!span) return {};
                return {span, std::move(nr)};
            }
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
            // #2300 T7d-2b review r1 B2 — an explicit call of a global
            // allocation / deallocation function (`::operator new(n)`,
            // `operator delete(p)`, [new.delete]): the #655 NameRef
            // spelling, under the pin a free operator call uses. The
            // array form keeps its `[]` in the name, which is the key
            // `scope_builder` files it under.
            const Node* tail = peek(p, i, alive);
            if (names_an_operand(p, i, tail)
                || (tail && (tail->kind == NodeKind::ParenGroup
                          || tail->kind == NodeKind::ParenExpr
                          || is_punct(tail, PunctuatorId::LeftParen))
                && (explicit_call_pin(p, i) || expression_frame_call_pin(p, i, tail)))) {
                auto nr = fresh(NodeKind::NameRef, *kw, *peek(p, i, alive - 1));
                nr->text = rep->keyword_id == KeywordId::New
                               ? (alive == 3 ? "operator new[]" : "operator new")
                               : (alive == 3 ? "operator delete[]" : "operator delete");
                const std::size_t span = raw_span(p, i, alive);
                if (!span) return {};
                return {span, std::move(nr)};
            }
        } else if (is_kw(arg, KeywordId::CoAwait)) {
            // #775 — `operator co_await` ([over.oper]/1), the one
            // overloadable unary operator spelled by a keyword: a
            // member `A operator co_await()` or a non-member `A operator
            // co_await(T)`, applied by the coroutine lowering to a
            // `co_await` operand ([expr.await]/3.3). Marked like `new` /
            // `delete`; an explicit call takes the #655 NameRef
            // spelling under the same left pin.
            rep->keyword_id = KeywordId::CoAwait;
            const Node* tail = peek(p, i, 2);
            if (tail && (tail->kind == NodeKind::ParenGroup
                          || tail->kind == NodeKind::ParenExpr
                          || is_punct(tail, PunctuatorId::LeftParen))
                && (explicit_call_pin(p, i) || expression_frame_call_pin(p, i, tail))) {
                auto nr = fresh(NodeKind::NameRef, *kw, *arg);
                nr->text = "operator co_await";
                const std::size_t span = raw_span(p, i, 2);
                if (!span) return {};
                return {span, std::move(nr)};
            }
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
            NodePtr placeholder = constrained_placeholder(*arg, peek(p, i, 2));
            if (placeholder) alive = 3;
            // Conversion operator with a user-defined target type:
            // `operator MyClass()`. #1223 r2 — the NameRef rides as
            // the ONE child (it used to be flattened into `text`), so a
            // class template's `operator T()` is substituted with the
            // rest of the member and its instance spells `operator
            // int` from the name itself.
            rep->children.push_back(placeholder ? std::move(placeholder) : deep_copy(*arg));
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
            if (NodePtr placeholder = constrained_placeholder(*arg, peek(p, i, 2))) {
                alive = 3;
                rep->children.push_back(std::move(placeholder));
            } else {
                if (!spellable_conversion_target(*arg)) return {};
                rep->children.push_back(deep_copy(*arg));
            }
        } else if (arg->kind == NodeKind::QualifiedType
                   || arg->kind == NodeKind::DecltypeExpr
                   || arg->kind == NodeKind::PointerType
                   || arg->kind == NodeKind::ReferenceType) {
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
        // The conversion declarator belongs to the name at both a
        // declaration and an explicit member call (`s.operator T&()`).
        // A cv-qualifier in it is part of the conversion-type-id too
        // ([class.conv.fct]/1, `ptr-operator: * cv-qualifier-seq(opt)`):
        // `operator int* const&()` converts to a reference to a CONST
        // POINTER, `operator int const*()` to a pointer to const int.
        // Before, the loop stopped at the `const`, the member never
        // folded, and the class silently had no conversion function
        // (wave-d10 residue: `int* q = b;` read garbage).
        if (!rep->children.empty()) {
            while (const Node* tail = peek(p, i, alive)) {
                NodeKind kind;
                // `s.operator int V::*()`: the class of a pointer to member, whose name folds first.
                const bool named = tail->kind == NodeKind::NameRef || tail->kind == NodeKind::QualifiedName
                    || tail->kind == NodeKind::TemplateId;
                if (named && is_punct(peek(p, i, alive + 1), PunctuatorId::Less)) return {};
                if (named && is_punct(peek(p, i, alive + 1), PunctuatorId::ScopeResolution)) {
                    const Node* const star = peek(p, i, alive + 2);
                    if (!is_punct(star, PunctuatorId::Star)) return {};
                    auto wrapped = fresh(NodeKind::MemberPointerType, *rep->children[0], *star);
                    wrapped->children.push_back(std::move(rep->children[0]));
                    wrapped->children.push_back(deep_copy(*tail));
                    rep->children[0] = std::move(wrapped);
                    rep->end_loc = star->end_loc;
                    alive += 3;
                    continue;
                }
                if (is_punct(tail, PunctuatorId::Star)) kind = NodeKind::PointerType;
                else if (is_punct(tail, PunctuatorId::Amp)
                         || is_punct(tail, PunctuatorId::LogicalAnd))
                    kind = NodeKind::ReferenceType;
                else if (is_kw(tail, KeywordId::Const)
                         || is_kw(tail, KeywordId::Volatile))
                    kind = NodeKind::QualifiedType;
                else break;
                auto wrapped = fresh(kind, *rep->children[0], *tail);
                if (kind == NodeKind::QualifiedType)
                    wrapped->keyword_id = tail->keyword_id;
                else
                    wrapped->punct_id = tail->punct_id;
                wrapped->children.push_back(std::move(rep->children[0]));
                rep->children[0] = std::move(wrapped);
                rep->end_loc = tail->end_loc;
                ++alive;
            }
        }
        const std::size_t consumed = raw_span(p, i, alive);
        if (!consumed) return {};
        // #3059 — an explicit call by the unqualified conversion-
        // function-id (`bool b = operator bool();`, `return operator
        // bool() ? 42 : 50;`). A conversion function is always a
        // non-static member, so in a member function the name means
        // `(*this).operator bool` ([class.mfct.non.static]/2): build
        // the `this->operator T` MemberAccess the explicit spelling
        // folds to, and the call tail composes as it does there.
        if (!rep->children.empty()) {
            const Node* call = peek(p, i, alive);
            if (call && call->kind == NodeKind::ParenGroup
                && call->children.empty()
                && conversion_call_pin(p, i, call)) {
                auto self = fresh(NodeKind::ThisExpr, *kw, *kw);
                auto name = fresh(NodeKind::NameRef, *rep, *rep);
                name->children.push_back(std::move(rep));
                auto access = fresh(NodeKind::MemberAccess, *kw, *name);
                access->punct_id = PunctuatorId::Arrow;
                access->children.push_back(std::move(self));
                access->children.push_back(std::move(name));
                return {consumed, std::move(access)};
            }
        }
        // #3089 — an explicit call of a literal operator by its
        // literal-operator-id (`operator""_k(21)`, [over.literal]/1): an
        // ordinary function call, under the same pins as a punctuator
        // operator's, so the callee takes the NameRef spelling
        // `operator""_k` that scope-builder files the function under.
        if (!rep->ud_suffix.empty()) {
            const Node* call = peek(p, i, alive);
            if (call && (call->kind == NodeKind::ParenGroup
                          || call->kind == NodeKind::ParenExpr)
                && (explicit_call_pin(p, i)
                    || expression_frame_call_pin(p, i, call))) {
                auto nr = fresh(NodeKind::NameRef, *kw, *rep);
                nr->text = literal_operator_name_text(rep->ud_suffix);
                return {consumed, std::move(nr)};
            }
        }
        return {consumed, std::move(rep)};
    }
};

}  // namespace

RulePtr make_operator_name_rule() { return std::make_unique<OperatorNameRule>(); }
