#include "semantics/builtin_kinds.h"

#include <algorithm>
#include <cstring>
#include <vector>

#include "diagnostics/diagnostics.h"
#include "ir/softfloat.h"

#include "parser/literal_value.h"
#include "semantics/ast_helpers.h"
#include "semantics/ast_layout.h"

#include <cstdio>
#include <cstdlib>

namespace semantics {

using target::FloatKind;
using target::IntKind;
using target::TargetInfo;

// ---- the mapping ---------------------------------------------------------

std::optional<IntKind> int_kind_of(const Node& t) {
    if (t.kind != NodeKind::BuiltinType) return std::nullopt;
    const std::uint8_t m = t.type_modifiers;
    const bool uns = (m & kTypeModUnsigned) != 0;
    const bool sgn = (m & kTypeModSigned) != 0;
    const bool shrt = (m & kTypeModShort) != 0;
    const bool lng = (m & kTypeModLong) != 0;
    const bool llng = (m & kTypeModLongLong) != 0;
    switch (t.keyword_id) {
        case KeywordId::Bool:    return IntKind::Bool;
        case KeywordId::Char:
            if (uns) return IntKind::UChar;
            return sgn ? IntKind::SChar : IntKind::Char;
        case KeywordId::Char8T:  return IntKind::Char8;
        case KeywordId::Char16T: return IntKind::Char16;
        case KeywordId::Char32T: return IntKind::Char32;
        case KeywordId::WCharT:  return IntKind::WChar;
        case KeywordId::Int128:  return uns ? IntKind::UInt128 : IntKind::Int128;
        case KeywordId::Short:
            return uns ? IntKind::UShort : IntKind::Short;
        case KeywordId::Long:
            if (llng) return uns ? IntKind::ULongLong : IntKind::LongLong;
            return uns ? IntKind::ULong : IntKind::Long;
        case KeywordId::Unsigned:
        case KeywordId::Signed:
        case KeywordId::Int: {
            const bool u = uns || t.keyword_id == KeywordId::Unsigned;
            if (shrt) return u ? IntKind::UShort : IntKind::Short;
            if (llng) return u ? IntKind::ULongLong : IntKind::LongLong;
            if (lng) return u ? IntKind::ULong : IntKind::Long;
            return u ? IntKind::UInt : IntKind::Int;
        }
        default:
            return std::nullopt;
    }
}

std::optional<FloatKind> float_kind_of(const Node& t, const TargetInfo& ti) {
    (void)ti;   // every keyword names one kind; presence is the target's
    if (t.kind != NodeKind::BuiltinType) return std::nullopt;
    const bool lng = (t.type_modifiers & kTypeModLong) != 0;
    switch (t.keyword_id) {
        case KeywordId::Float:
            return lng ? FloatKind::LongDouble : FloatKind::Float;
        case KeywordId::Double:
            return lng ? FloatKind::LongDouble : FloatKind::Double;
        case KeywordId::Float16:  return FloatKind::Float16;
        case KeywordId::BFloat16: return FloatKind::BFloat16;
        case KeywordId::Float128: return FloatKind::Float128;
        case KeywordId::GnuFloat128: return FloatKind::GnuFloat128;
        // their own kinds (#2571), never `float` / `double`'s
        case KeywordId::Float32:  return FloatKind::Float32;
        case KeywordId::Float64:  return FloatKind::Float64;
        default:
            return std::nullopt;
    }
}

NodePtr int_kind_type_node(IntKind k, const Node& loc) {
    auto t = std::make_unique<Node>();
    t->kind = NodeKind::BuiltinType;
    t->start_loc = loc.start_loc;
    t->end_loc = loc.end_loc;
    t->keyword_id = KeywordId::Int;
    std::uint8_t m = 0;
    switch (k) {
        case IntKind::Bool:   t->keyword_id = KeywordId::Bool; break;
        case IntKind::Char:   t->keyword_id = KeywordId::Char; break;
        case IntKind::SChar:
            t->keyword_id = KeywordId::Char; m = kTypeModSigned; break;
        case IntKind::UChar:
            t->keyword_id = KeywordId::Char; m = kTypeModUnsigned; break;
        case IntKind::WChar:  t->keyword_id = KeywordId::WCharT; break;
        case IntKind::Char8:  t->keyword_id = KeywordId::Char8T; break;
        case IntKind::Char16: t->keyword_id = KeywordId::Char16T; break;
        case IntKind::Char32: t->keyword_id = KeywordId::Char32T; break;
        case IntKind::Short:  m = kTypeModShort; break;
        case IntKind::UShort: m = kTypeModShort | kTypeModUnsigned; break;
        case IntKind::Int:    break;
        case IntKind::UInt:   m = kTypeModUnsigned; break;
        case IntKind::Long:   m = kTypeModLong; break;
        case IntKind::ULong:  m = kTypeModLong | kTypeModUnsigned; break;
        case IntKind::LongLong:  m = kTypeModLongLong; break;
        case IntKind::ULongLong: m = kTypeModLongLong | kTypeModUnsigned; break;
        case IntKind::Int128:    t->keyword_id = KeywordId::Int128; break;
        case IntKind::UInt128:
            t->keyword_id = KeywordId::Int128; m = kTypeModUnsigned; break;
    }
    t->type_modifiers = m;
    return t;
}

NodePtr float_kind_type_node(FloatKind k, const Node& loc) {
    auto t = std::make_unique<Node>();
    t->kind = NodeKind::BuiltinType;
    t->start_loc = loc.start_loc;
    t->end_loc = loc.end_loc;
    switch (k) {
        case FloatKind::Float:    t->keyword_id = KeywordId::Float; break;
        case FloatKind::Double:   t->keyword_id = KeywordId::Double; break;
        case FloatKind::LongDouble:
            t->keyword_id = KeywordId::Double;
            t->type_modifiers = kTypeModLong;
            break;
        case FloatKind::Float16:  t->keyword_id = KeywordId::Float16; break;
        case FloatKind::BFloat16: t->keyword_id = KeywordId::BFloat16; break;
        case FloatKind::Float128: t->keyword_id = KeywordId::Float128; break;
        case FloatKind::GnuFloat128: t->keyword_id = KeywordId::GnuFloat128; break;
        case FloatKind::Float32:  t->keyword_id = KeywordId::Float32; break;
        case FloatKind::Float64:  t->keyword_id = KeywordId::Float64; break;
    }
    return t;
}

// ---- kind algebra --------------------------------------------------------

int integer_conversion_rank(IntKind k) {
    // [conv.rank]/1: bool < char = signed char = unsigned char < short <
    // int < long < long long < (extended); char8_t / char16_t / char32_t
    // / wchar_t rank as their underlying types (1.8) — `unsigned char`,
    // `uint_least16_t`, `uint_least32_t` and the target's choice for
    // `wchar_t` — which the rules below never need: every one of them
    // promotes first, and the comparison rules run on promoted kinds.
    switch (k) {
        case IntKind::Bool:      return 0;
        case IntKind::Char:
        case IntKind::SChar:
        case IntKind::UChar:
        case IntKind::Char8:     return 1;
        case IntKind::Char16:
        case IntKind::Short:
        case IntKind::UShort:    return 2;
        case IntKind::Char32:
        case IntKind::WChar:
        case IntKind::Int:
        case IntKind::UInt:      return 3;
        case IntKind::Long:
        case IntKind::ULong:     return 4;
        case IntKind::LongLong:
        case IntKind::ULongLong: return 5;
        case IntKind::Int128:
        case IntKind::UInt128:   return 6;
    }
    return 0;
}

// ---- target facts by kind ------------------------------------------------

unsigned int_width(IntKind k, const TargetInfo& ti) {
    return ti.int_rep(k).width_bits;
}

bool int_is_signed(IntKind k, const TargetInfo& ti) {
    return ti.is_signed(k);
}

bool int_kind_holds_all_of(IntKind to, IntKind from, const TargetInfo& ti) {
    const unsigned wt = int_width(to, ti), wf = int_width(from, ti);
    const bool st = int_is_signed(to, ti), sf = int_is_signed(from, ti);
    if (wt == 0 || wf == 0) return false;   // a kind the target lacks
    if (st == sf) return wt >= wf;
    if (sf) return false;                   // signed into unsigned
    return wt > wf;                         // unsigned into signed: a spare bit
}

bool int_kind_holds_value(IntKind k, std::int64_t bits, bool is_u64,
                          const TargetInfo& ti) {
    const unsigned w = int_width(k, ti);
    const bool s = int_is_signed(k, ti);
    if (w == 0) return false;
    if (!is_u64 && bits < 0) {
        if (!s) return false;
        if (w >= 64) return true;
        return bits >= -(std::int64_t{1} << (w - 1));
    }
    const std::uint64_t u = static_cast<std::uint64_t>(bits);
    if (s) {
        if (w > 64) return true;
        return u <= (std::uint64_t{1} << (w - 1)) - 1;
    }
    if (w >= 64) return true;
    return u <= (std::uint64_t{1} << w) - 1;
}

std::int64_t convert_to_int_kind(std::int64_t v, IntKind k,
                                 const TargetInfo& ti) {
    if (k == IntKind::Bool) return v != 0 ? 1 : 0;
    const unsigned w = int_width(k, ti);
    if (w == 0 || w >= 64) return v;
    const std::uint64_t mask = (std::uint64_t{1} << w) - 1;
    std::uint64_t raw = static_cast<std::uint64_t>(v) & mask;
    if (int_is_signed(k, ti) && (raw & (std::uint64_t{1} << (w - 1))) != 0) {
        raw |= ~mask;
    }
    return static_cast<std::int64_t>(raw);
}

bool int_kind_fits_folder(IntKind k, const TargetInfo& ti) {
    const unsigned w = int_width(k, ti);
    return w != 0 && w <= 64;
}

// ---- the §3.1 rules ------------------------------------------------------

namespace {

// The [conv.prom]/2 / [dcl.enum]/7 / [conv.prom]/3 ladder: int, unsigned
// int, long, unsigned long, long long, unsigned long long.
constexpr IntKind kPromotionLadder[] = {
    IntKind::Int, IntKind::UInt, IntKind::Long, IntKind::ULong,
    IntKind::LongLong, IntKind::ULongLong,
};

}  // namespace

IntKind promoted_int_kind(IntKind k, const TargetInfo& ti) {
    switch (k) {
        case IntKind::Bool:
            return IntKind::Int;   // [conv.prom]/6
        case IntKind::WChar:
        case IntKind::Char8:
        case IntKind::Char16:
        case IntKind::Char32:
            // [conv.prom]/2: the first type of the ladder that holds
            // every value of the type.
            for (IntKind c : kPromotionLadder) {
                if (int_kind_holds_all_of(c, k, ti)) return c;
            }
            return k;
        default:
            break;
    }
    // [conv.prom]/1: below int's rank.
    if (integer_conversion_rank(k) < integer_conversion_rank(IntKind::Int)) {
        return int_kind_holds_all_of(IntKind::Int, k, ti) ? IntKind::Int
                                                          : IntKind::UInt;
    }
    return k;
}

std::optional<IntKind> promoted_bit_field_kind(IntKind k, unsigned width,
                                               const TargetInfo& ti) {
    if (width == 0) return std::nullopt;
    const bool s = int_is_signed(k, ti);
    // A signed field of `width` bits holds [-2^(w-1), 2^(w-1)); an
    // unsigned one [0, 2^w).
    const unsigned need_signed = s ? width : width + 1;   // bits int needs
    if (need_signed <= int_width(IntKind::Int, ti)) return IntKind::Int;
    if (!s && width <= int_width(IntKind::UInt, ti)) return IntKind::UInt;
    return std::nullopt;
}

IntKind usual_arithmetic_int_kind(IntKind a, IntKind b, const TargetInfo& ti) {
    a = promoted_int_kind(a, ti);
    b = promoted_int_kind(b, ti);
    if (a == b) return a;                                    // 1.5.1
    const bool sa = int_is_signed(a, ti), sb = int_is_signed(b, ti);
    const int ra = integer_conversion_rank(a), rb = integer_conversion_rank(b);
    if (sa == sb) return ra >= rb ? a : b;                   // 1.5.2
    const IntKind u = sa ? b : a, s = sa ? a : b;
    if (integer_conversion_rank(u) >= integer_conversion_rank(s)) return u;  // 1.5.3
    if (int_kind_holds_all_of(s, u, ti)) return s;           // 1.5.4
    return target::unsigned_counterpart(s);                  // 1.5.5
}

std::optional<IntKind> integer_literal_kind(std::uint64_t magnitude,
                                            IntLiteralForm form,
                                            const TargetInfo& ti) {
    // [lex.icon]/3, Table 8. At most six candidates.
    IntKind cands[6];
    int n = 0;
    auto add = [&](IntKind k) { cands[n++] = k; };
    const bool dec = !form.non_decimal;
    const bool u = form.is_unsigned;
    switch (form.size) {
        case IntLiteralSize::None:
            if (u) {
                add(IntKind::UInt); add(IntKind::ULong); add(IntKind::ULongLong);
            } else if (dec) {
                add(IntKind::Int); add(IntKind::Long); add(IntKind::LongLong);
            } else {
                for (IntKind k : kPromotionLadder) add(k);
            }
            break;
        case IntLiteralSize::Long:
            if (u) {
                add(IntKind::ULong); add(IntKind::ULongLong);
            } else if (dec) {
                add(IntKind::Long); add(IntKind::LongLong);
            } else {
                add(IntKind::Long); add(IntKind::ULong);
                add(IntKind::LongLong); add(IntKind::ULongLong);
            }
            break;
        case IntLiteralSize::LongLong:
            if (u) {
                add(IntKind::ULongLong);
            } else if (dec) {
                add(IntKind::LongLong);
            } else {
                add(IntKind::LongLong); add(IntKind::ULongLong);
            }
            break;
        case IntLiteralSize::Size: {
            // `z`: the signed integer type corresponding to std::size_t;
            // `uz`: std::size_t.
            const IntKind sz = ti.size_type;
            const IntKind ssz = target::signed_counterpart(sz);
            if (u) {
                add(sz);
            } else if (dec) {
                add(ssz);
            } else {
                add(ssz); add(sz);
            }
            break;
        }
    }
    const std::int64_t bits = static_cast<std::int64_t>(magnitude);
    const bool is_u64 = bits < 0;
    for (int i = 0; i < n; ++i) {
        if (int_kind_holds_value(cands[i], bits, is_u64, ti)) return cands[i];
    }
    // No candidate holds it: [lex.icon]/4 — only an extended integer type
    // could, and `__int128` is not one, so the literal has no type and
    // the program is ill-formed (`validate_integer_literals` reports it).
    return std::nullopt;
}

std::optional<IntKind> integer_literal_kind_of(const Node& lit,
                                               const TargetInfo& ti) {
    if (lit.kind != NodeKind::IntegerLit || !lit.ud_suffix.empty()) {
        return std::nullopt;
    }
    IntLiteralForm form;
    form.is_unsigned = (lit.type_modifiers & kTypeModUnsigned) != 0;
    if (lit.int_literal_form & kIntLitExactKind) {
        // A synthesised literal: its kind is stated exactly, whatever the
        // (possibly negative) value — `stamp_int_literal_kind`.
        const unsigned idx = static_cast<unsigned>(lit.int_literal_form)
                             >> kIntLitKindShift;
        if (idx >= 1 && idx <= target::kIntKindCount) {
            return static_cast<IntKind>(idx - 1);
        }
        return std::nullopt;   // malformed stamp: no type, never a guess
    }
    form.non_decimal = (lit.int_literal_form & kIntLitNonDecimal) != 0;
    if (lit.int_literal_form & kIntLitSizeSuffix) {
        form.size = IntLiteralSize::Size;
    } else if (lit.type_modifiers & kTypeModLongLong) {
        form.size = IntLiteralSize::LongLong;
    } else if (lit.type_modifiers & kTypeModLong) {
        form.size = IntLiteralSize::Long;
    }
    return integer_literal_kind(static_cast<std::uint64_t>(lit.int_value),
                                form, ti);
}

bool stamp_int_literal_kind(Node& lit, IntKind k) {
    // The suffix that spells `k` where one does (so a dump and a re-read
    // agree); a kind no suffix names — a character type, `short` — has
    // none, and the stamped kind alone carries it (T2 review N2: an NTTP
    // of type `short` / `char` substitutes a literal OF THAT TYPE, not of
    // its promoted one).
    std::uint8_t m = 0;
    switch (k) {
        case IntKind::UInt:      m = kTypeModUnsigned; break;
        case IntKind::Long:      m = kTypeModLong; break;
        case IntKind::ULong:     m = kTypeModLong | kTypeModUnsigned; break;
        case IntKind::LongLong:  m = kTypeModLongLong; break;
        case IntKind::ULongLong: m = kTypeModLongLong | kTypeModUnsigned; break;
        case IntKind::Bool:      return false;   // a BoolLit's, not a literal's
        default:                 break;
    }
    lit.type_modifiers = static_cast<std::uint8_t>(
        (lit.type_modifiers
         & ~(kTypeModUnsigned | kTypeModLong | kTypeModLongLong)) | m);
    lit.int_literal_form = static_cast<std::uint8_t>(
        kIntLitExactKind
        | ((static_cast<unsigned>(k) + 1) << kIntLitKindShift));
    return true;
}

IntKind character_literal_kind_of(const Node& lit) {
    // THE prefix -> kind mapping lives with the payload decoder (D12).
    return ast_literals::character_kind(lit);
}

std::optional<FloatKind> floating_literal_kind_of(const Node& lit, const TargetInfo& ti) {
    if (lit.kind != NodeKind::FloatLit || !lit.ud_suffix.empty()) {
        return std::nullopt;
    }
    // ast.cpp stamps the suffix as the type's keyword (`f` Float, `l`
    // Double + Long, none Double, `f16` / `f32` / `f64` / `f128` / `bf16`
    // their own, GNU `q` GnuFloat128): the literal's kind is the type
    // keyword's, the ONE mapping (`float_kind_of`; `f32` is `float` only
    // where `float` is binary32).
    Node as_type;
    as_type.kind = NodeKind::BuiltinType;
    as_type.keyword_id = lit.keyword_id;
    as_type.type_modifiers = lit.type_modifiers & kTypeModLong;
    return float_kind_of(as_type, ti);
}

void stamp_float_literal_value(Node& n, const TargetInfo& ti) {
    if (n.kind != NodeKind::FloatLit || n.float_spelling().empty()) return;
    // (a kind the target lacks is validate_target_float_kinds'
    // diagnostic; it has no format to stamp)
    const std::optional<FloatKind> k = floating_literal_kind_of(n, ti);
    if (!k || !ti.has_float(*k)) return;
    const target::FloatFormat f = ti.float_format(*k);
    if (f == target::FloatFormat::IEEESingle || f == target::FloatFormat::IEEEDouble
        || !ir::soft_supports(f))
        return;
    ir::SoftFloat v;
    if (ir::soft_parse_constant(n.float_spelling(), f, v))
        n.set_float_ext(v.sig.lo, v.sig.hi, v.se);
}

void stamp_float_literal_values(Node& root, const TargetInfo& ti) {
    std::vector<Node*> work{&root};
    while (!work.empty()) {
        Node* n = work.back();
        work.pop_back();
        stamp_float_literal_value(*n, ti);
        for (auto& c : n->children)
            if (c) work.push_back(c.get());
    }
}

namespace {
bool built_of_literals_and_builtin_types(const Node& n) {
    switch (n.kind) {
    case NodeKind::IntegerLit: case NodeKind::BoolLit: case NodeKind::CharLit: case NodeKind::FloatLit:
    case NodeKind::NullPtrLit: case NodeKind::BuiltinType:
        return true;
    case NodeKind::ParenExpr: case NodeKind::PointerType: case NodeKind::QualifiedType:
    case NodeKind::SizeofExpr: case NodeKind::SizeofType:
        return !n.children.empty() && std::all_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
            return c && built_of_literals_and_builtin_types(*c); });
    default:
        return false;
    }
}

NodePtr type_of_constant_decltype(const Node& n, const TargetInfo& ti) {
    if (n.kind != NodeKind::DecltypeExpr || n.children.size() != 1 || !n.children[0]
        || !built_of_literals_and_builtin_types(*n.children[0])) return nullptr;
    const Node& operand = *ast_helpers::peel_parens(n.children[0].get());
    NodePtr type;
    if (operand.kind == NodeKind::SizeofExpr || operand.kind == NodeKind::SizeofType) {
        type = size_t_type_node(n, ti);
    } else if (operand.kind == NodeKind::IntegerLit) {
        if (const std::optional<IntKind> k = integer_literal_kind_of(operand, ti)) type = int_kind_type_node(*k, n);
    }
    if (type) type->tu_order = n.tu_order;
    return type;
}
}  // namespace

void name_types_of_constant_decltypes(Node& root, const TargetInfo& ti) {
    std::vector<Node*> work{&root};
    while (!work.empty()) {
        Node* const n = work.back();
        work.pop_back();
        for (auto& c : n->children) {
            if (!c) continue;
            if (NodePtr type = n->kind == NodeKind::MemberAccess ? nullptr : type_of_constant_decltype(*c, ti)) c = std::move(type);
            else work.push_back(c.get());
        }
    }
}

std::optional<BuiltinFloatSpecial> builtin_float_special(std::string_view name) {
    struct Base { std::string_view text; BuiltinFloatSpecial::What what; };
    static constexpr Base kBases[] = {
        {"__builtin_huge_val", BuiltinFloatSpecial::What::Inf},
        {"__builtin_inf", BuiltinFloatSpecial::What::Inf},
        {"__builtin_nans", BuiltinFloatSpecial::What::SignalingNaN},
        {"__builtin_nan", BuiltinFloatSpecial::What::QuietNaN},
    };
    struct Suffix { std::string_view text; FloatKind kind; };
    static constexpr Suffix kSuffixes[] = {
        {"", FloatKind::Double}, {"f", FloatKind::Float}, {"l", FloatKind::LongDouble},
        {"f16", FloatKind::Float16}, {"f32", FloatKind::Float32},
        {"f64", FloatKind::Float64}, {"f128", FloatKind::Float128},
        {"q", FloatKind::GnuFloat128}, {"f16b", FloatKind::BFloat16},
    };
    for (const Base& b : kBases) {
        if (name.substr(0, b.text.size()) != b.text) continue;
        const std::string_view suffix = name.substr(b.text.size());
        for (const Suffix& s : kSuffixes) {
            if (suffix != s.text) continue;
            // GCC 13 has `__builtin_nansf16b` ONLY: `__builtin_nanf16b`,
            // `__builtin_inff16b` and `__builtin_huge_valf16b` are
            // undeclared there, so they stay unresolved calls here too
            if (s.kind == FloatKind::BFloat16
                && b.what != BuiltinFloatSpecial::What::SignalingNaN)
                return std::nullopt;
            return BuiltinFloatSpecial{s.kind, b.what};
        }
    }
    return std::nullopt;
}

// #2300 T6 S4 — a floating type the target does not have (GCC i686 has
// no `_Float16` / `__bf16`, aarch64 no `__float128`): its g++ refuses the
// type, and so does cpplet, in g++'s words, at every spelling — a
// declaration's type, a cast, `sizeof`, a literal's suffix (`1.0q` on
// aarch64). Every node, template bodies included: a non-dependent type
// in a template is diagnosed at its definition. Without this pass the
// type would reach `TargetInfo::float_format`, which throws.
// `__int128`, which i386 has not, is refused the same way.
void validate_target_float_kinds(const Node& root, Diagnostics& diag, const TargetInfo& ti) {
    std::vector<const Node*> work{&root};
    while (!work.empty()) {
        const Node* n = work.back();
        work.pop_back();
        std::optional<FloatKind> k;
        if (n->kind == NodeKind::BuiltinType) k = float_kind_of(*n, ti);
        else if (n->kind == NodeKind::FloatLit) k = floating_literal_kind_of(*n, ti);
        const bool absent_integer = n->kind == NodeKind::BuiltinType && n->keyword_id == KeywordId::Int128
            && int_width(IntKind::Int128, ti) == 0;
        if (absent_integer || (k && !ti.has_float(*k))) {
            DiagnosticLocation loc;
            loc.line = static_cast<std::uint32_t>(n->start_loc.line);
            loc.column = static_cast<std::uint32_t>(n->start_loc.column);
            diag.error(loc, std::string("'") + (absent_integer ? "__int128" : target::float_spelling(*k))
                                + "' is not supported on this target (" + ti.triple + ")");
        }
        for (const auto& c : n->children)
            if (c) work.push_back(c.get());
    }
}

bool same_float_literal_value(const Node& a, const Node& b) {
    if (a.float_ext() != b.float_ext()) return false;
    if (a.float_ext())
        return a.float_ext_sig() == b.float_ext_sig() && a.float_ext_sig_hi() == b.float_ext_sig_hi()
               && a.float_ext_se() == b.float_ext_se();
    // binary64 identity: the bits (so -0.0 and 0.0 are two values, as
    // [temp.type] requires, and a NaN is not "unequal to itself").
    return std::memcmp(&a.float_value, &b.float_value, sizeof(double)) == 0;
}

std::optional<IntKind> unfixed_enum_promoted_kind(std::int64_t lo,
                                                  std::int64_t hi,
                                                  bool hi_is_u64,
                                                  const TargetInfo& ti) {
    for (IntKind k : kPromotionLadder) {
        if (int_kind_holds_value(k, lo, false, ti)
            && int_kind_holds_value(k, hi, hi_is_u64, ti)) {
            return k;
        }
    }
    return std::nullopt;
}

std::optional<IntKind> unfixed_enum_underlying_kind(std::int64_t lo,
                                                    std::int64_t hi,
                                                    bool hi_is_u64,
                                                    const TargetInfo& ti) {
    switch (ti.enum_underlying_policy) {
        case target::EnumUnderlyingPolicy::UnsignedIfNonNegative: {
            static constexpr IntKind kUnsigned[] = {
                IntKind::UInt, IntKind::ULong, IntKind::ULongLong};
            static constexpr IntKind kSigned[] = {
                IntKind::Int, IntKind::Long, IntKind::LongLong};
            const bool non_negative = hi_is_u64 ? lo >= 0 : (lo >= 0 && hi >= 0);
            const IntKind* first = non_negative ? kUnsigned : kSigned;
            for (int i = 0; i < 3; ++i) {
                if (int_kind_holds_value(first[i], lo, false, ti)
                    && int_kind_holds_value(first[i], hi, hi_is_u64, ti)) {
                    return first[i];
                }
            }
            return std::nullopt;
        }
    }
    return std::nullopt;
}

std::optional<IntKind> packed_enum_underlying_kind(std::int64_t lo,
                                                   std::int64_t hi,
                                                   bool hi_is_u64,
                                                   const TargetInfo& ti) {
    static constexpr IntKind kUnsigned[] = {
        IntKind::UChar, IntKind::UShort, IntKind::UInt, IntKind::ULong,
        IntKind::ULongLong};
    static constexpr IntKind kSigned[] = {
        IntKind::SChar, IntKind::Short, IntKind::Int, IntKind::Long,
        IntKind::LongLong};
    const bool non_negative = hi_is_u64 ? lo >= 0 : (lo >= 0 && hi >= 0);
    const IntKind* first = non_negative ? kUnsigned : kSigned;
    for (int i = 0; i < 5; ++i) {
        if (int_kind_holds_value(first[i], lo, false, ti)
            && int_kind_holds_value(first[i], hi, hi_is_u64, ti)) {
            return first[i];
        }
    }
    return std::nullopt;
}

namespace {

// [conv.rank]/2 for two floating kinds on the target: -1 / 0 / +1 as `a`
// ranks below / equal to / above `b`, 2 when the ranks are unordered.
// The three standard kinds rank float < double < long double whatever
// their formats (2.1); an extended kind ranks against any kind by the
// inclusion of the two formats' value sets (2.2-2.4), which for binary
// formats is the inclusion of significand digits and exponent range.
// The standard kinds' order (2.1); -1 for an extended kind.
int standard_floating_rank(FloatKind k) {
    switch (k) {
        case FloatKind::Float:      return 0;
        case FloatKind::Double:     return 1;
        case FloatKind::LongDouble: return 2;
        case FloatKind::Float16:
        case FloatKind::BFloat16:
        case FloatKind::Float128:
        case FloatKind::GnuFloat128:
        case FloatKind::Float32:
        case FloatKind::Float64:
            return -1;
    }
    throw std::logic_error("standard_floating_rank: not a FloatKind");
}

bool is_standard_floating(FloatKind k) { return standard_floating_rank(k) >= 0; }



bool format_values_within(target::FloatFormat a, target::FloatFormat b) {
    if (a == b) return true;
    const target::FormatParams pa = target::format_params(a);
    const target::FormatParams pb = target::format_params(b);
    if (pa.mant_dig == 0 || pb.mant_dig == 0) return false;
    return pa.mant_dig <= pb.mant_dig && pa.max_exp <= pb.max_exp
           && pa.min_exp >= pb.min_exp;
}

int compare_floating_rank(FloatKind a, FloatKind b, const TargetInfo& ti) {
    if (a == b) return 0;
    if (is_standard_floating(a) && is_standard_floating(b)) {
        return standard_floating_rank(a) < standard_floating_rank(b) ? -1 : 1;
    }
    const target::FloatFormat fa = ti.float_format(a), fb = ti.float_format(b);
    const bool a_in_b = format_values_within(fa, fb);
    const bool b_in_a = format_values_within(fb, fa);
    if (a_in_b && b_in_a) {
        // The same set of values: an extended kind has the rank of the
        // standard one ([conv.rank]/2.3; double's when several match).
        return 0;
    }
    if (a_in_b) return -1;
    if (b_in_a) return 1;
    return 2;
}

}  // namespace

std::optional<FloatKind> usual_arithmetic_float_kind(FloatKind a, FloatKind b,
                                                     const TargetInfo& ti) {
    const int c = compare_floating_rank(a, b, ti);
    if (c == 2) return std::nullopt;
    if (c < 0) return b;
    if (c > 0) return a;
    if (a == b) return a;
    // Equal rank: the greater subrank, which is the extended kind's
    // ([conv.rank]/2.5). Of two EXTENDED kinds of equal rank, GNU
    // `__float128` has the lesser subrank: g++ makes `__float128 +
    // _Float128` a `_Float128`, either order (#2300 T6 S4, measured).
    if (!is_standard_floating(a) && !is_standard_floating(b)) {
        if (a == FloatKind::GnuFloat128) return b;
        if (b == FloatKind::GnuFloat128) return a;
    }
    return is_standard_floating(a) ? b : a;
}

bool equal_floating_conversion_rank(FloatKind a, FloatKind b,
                                    const TargetInfo& ti) {
    if (a == b) return true;
    if (!ti.has_float(a) || !ti.has_float(b)) return false;
    return compare_floating_rank(a, b, ti) == 0;
}

NodePtr size_t_type_node(const Node& loc, const TargetInfo& ti) {
    return int_kind_type_node(ti.size_type, loc);
}

NodePtr ptrdiff_t_type_node(const Node& loc, const TargetInfo& ti) {
    return int_kind_type_node(ti.ptrdiff_type, loc);
}

std::int64_t builtin_sizeof(const Node& t, const TargetInfo& ti) {
    switch (t.kind) {
        case NodeKind::QualifiedType:
            // cv-qualifiers do not change the size.
        case NodeKind::ReferenceType:
            // [expr.sizeof]/2 — `sizeof` of a reference is the size of the
            // REFERENCED type, not the pointer slot a reference occupies
            // in a class layout (#586); the IR's `sizeof` peels the same.
            return t.children.empty() || !t.children[0]
                       ? -1
                       : builtin_sizeof(*t.children[0], ti);
        case NodeKind::PointerType:
            return ti.pointer_rep(target::AddressSpace::Data).size;
        case NodeKind::BuiltinType:
            break;
        default:
            return -1;
    }
    if (const std::optional<IntKind> k = int_kind_of(t)) {
        const std::uint16_t sz = ti.int_rep(*k).size;
        return sz ? sz : -1;
    }
    if (const std::optional<FloatKind> f = float_kind_of(t, ti)) {
        const std::uint16_t sz = ti.float_rep(*f).size;
        return sz ? sz : -1;
    }
    return -1;
}

std::int64_t builtin_alignof(const Node& t, const TargetInfo& ti) {
    switch (t.kind) {
        case NodeKind::QualifiedType:
        case NodeKind::ReferenceType:
        case NodeKind::ArrayType:
            // cv does not change an alignment; a reference aligns as the
            // referenced type and an array as its element ([expr.alignof]/3).
            return t.children.empty() || !t.children[0]
                       ? -1
                       : builtin_alignof(*t.children[0], ti);
        case NodeKind::PointerType:
            return ti.pointer_rep(target::AddressSpace::Data).align;
        case NodeKind::BuiltinType:
            break;
        default:
            return -1;
    }
    if (const std::optional<IntKind> k = int_kind_of(t)) {
        const target::ScalarRep r = ti.int_rep(*k);
        return r.size ? r.align : -1;
    }
    if (const std::optional<FloatKind> f = float_kind_of(t, ti)) {
        const target::ScalarRep r = ti.float_rep(*f);
        return r.size ? r.align : -1;
    }
    return -1;
}

std::int64_t builtin_sizeof_or_alignof(const Node& n, const TargetInfo& ti) {
    if ((n.kind != NodeKind::SizeofExpr && n.kind != NodeKind::SizeofType)
        || n.children.size() != 1 || !n.children[0])
        return -1;
    if (n.keyword_id != KeywordId::Alignof) return builtin_sizeof(*n.children[0], ti);
    const Node* element = n.children[0].get();
    while (element && (element->kind == NodeKind::QualifiedType || element->kind == NodeKind::ReferenceType
                       || element->kind == NodeKind::ArrayType)) element = element->children.empty() ? nullptr : element->children[0].get();
    return asked_alignment(n, element ? builtin_sizeof(*element, ti) : -1, builtin_alignof(*n.children[0], ti));
}

bool is_floating_type_keyword(KeywordId k) {
    switch (k) {
        case KeywordId::Float:
        case KeywordId::Double:
        case KeywordId::Float16:
        case KeywordId::Float32:
        case KeywordId::Float64:
        case KeywordId::Float128:
        case KeywordId::BFloat16:
        case KeywordId::GnuFloat128:
            return true;
        default:
            return false;
    }
}

}  // namespace semantics
