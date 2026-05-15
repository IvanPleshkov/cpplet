#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// Apply one type-keyword to the (primary, modifiers) accumulator.
// `Long` becomes `LongLong` on second occurrence; `Short` and the
// signedness keywords don't stack the same way. Returns false on a
// blatant conflict (e.g. two primaries, or `Short` after `Long`).
bool apply_type_kw(KeywordId k,
                    KeywordId& primary,
                    std::uint8_t& mods) {
    if (is_primary_type_kw(k)) {
        if (primary != KeywordId::Invalid) return false;
        primary = k;
        return true;
    }
    switch (k) {
        case KeywordId::Signed:
            if (mods & kTypeModUnsigned) return false;
            mods |= kTypeModSigned;
            return true;
        case KeywordId::Unsigned:
            if (mods & kTypeModSigned) return false;
            mods |= kTypeModUnsigned;
            return true;
        case KeywordId::Short:
            if (mods & (kTypeModLong | kTypeModLongLong)) return false;
            mods |= kTypeModShort;
            return true;
        case KeywordId::Long:
            if (mods & kTypeModShort) return false;
            if (mods & kTypeModLongLong) return false;  // long^3 is invalid
            if (mods & kTypeModLong) {
                // Second `long` → `long long`.
                mods &= ~kTypeModLong;
                mods |= kTypeModLongLong;
            } else {
                mods |= kTypeModLong;
            }
            return true;
        default:
            return false;
    }
}

// `[TokenKw, TokenKw, ...]` consecutive type-keywords →
// one `BuiltinType` carrying the primary keyword in `keyword_id`
// and any composing keywords in `type_modifiers`. Single-keyword
// types (`int`, `char`, …) fold the same way — just consume one.
// Modifier-only sequences (`unsigned`, `long`, …) imply `Int` as
// the primary, matching the C++ convention.
class TypeKeywordRule : public Rule {
public:
    std::string_view name() const override { return "type-kw->builtin"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::TokenKw; }
    bool accepts_first_keyword_id(KeywordId k) const override { return is_type_kw(k); }
    std::size_t lookforward() const override { return 2; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* first = peek(p, i);
        if (!first || first->kind != NodeKind::TokenKw) return {};
        if (!is_type_kw(first->keyword_id)) return {};

        KeywordId primary = KeywordId::Invalid;
        std::uint8_t mods = 0;
        std::size_t end = i;
        while (true) {
            const Node* c = peek(p, end);
            if (!c || c->kind != NodeKind::TokenKw) break;
            if (!is_type_kw(c->keyword_id)) break;
            if (!apply_type_kw(c->keyword_id, primary, mods)) break;
            ++end;
        }
        if (end == i) return {};

        if (primary == KeywordId::Invalid) {
            // Pure-modifier sequence (`unsigned`, `long long`, …) →
            // implicit `int`.
            primary = KeywordId::Int;
        }
        auto rep = fresh(NodeKind::BuiltinType, *first, *p.children[end - 1]);
        rep->keyword_id = primary;
        rep->type_modifiers = mods;
        return {end - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_type_keyword_rule() { return std::make_unique<TypeKeywordRule>(); }
