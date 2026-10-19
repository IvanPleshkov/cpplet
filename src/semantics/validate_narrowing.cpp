#include "semantics/validate_narrowing.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// A fundamental arithmetic type reduced to the three properties
// [dcl.init.list]/7 actually asks about: floating vs integral, the
// value range, and signedness. `bits` for a floating type is its
// precision rank, not a range — the two are never compared to each
// other numerically across the is_float boundary.
struct Scalar {
    bool is_float = false;
    int bits = 0;
    bool is_unsigned = false;
};

// Widths are the platform the interpreter models (LP64): `long` and
// `long long` are both 64-bit, `wchar_t` is signed 32-bit, plain `char`
// is signed. `long double` is ranked above `double` so that
// `double -> long double` is never reported.
bool classify_builtin(const Node* t, Scalar& out) {
    if (!t || t->kind != NodeKind::BuiltinType) return false;
    const std::uint8_t m = t->type_modifiers;
    const bool mod_unsigned = (m & kTypeModUnsigned) != 0;
    const bool mod_signed = (m & kTypeModSigned) != 0;
    const bool mod_short = (m & kTypeModShort) != 0;
    const bool mod_long = (m & kTypeModLong) != 0;
    const bool mod_long_long = (m & kTypeModLongLong) != 0;

    switch (t->keyword_id) {
        case KeywordId::Bool:
            if (m != 0) return false;
            out = Scalar{false, 1, true};
            return true;
        case KeywordId::Char:
            if (mod_short || mod_long || mod_long_long) return false;
            out = Scalar{false, 8, mod_unsigned};
            return true;
        case KeywordId::Char8T:
            if (m != 0) return false;
            out = Scalar{false, 8, true};
            return true;
        case KeywordId::Char16T:
            if (m != 0) return false;
            out = Scalar{false, 16, true};
            return true;
        case KeywordId::Char32T:
            if (m != 0) return false;
            out = Scalar{false, 32, true};
            return true;
        case KeywordId::WCharT:
            if (m != 0) return false;
            out = Scalar{false, 32, false};
            return true;
        // `short` / `long` / `unsigned` written without `int` still fold
        // to keyword_id Int with the modifier bits set.
        case KeywordId::Int: {
            int bits = 32;
            if (mod_short) bits = 16;
            else if (mod_long || mod_long_long) bits = 64;
            out = Scalar{false, bits, mod_unsigned};
            return true;
        }
        case KeywordId::Float:
            if (m != 0) return false;
            out = Scalar{true, 32, false};
            return true;
        case KeywordId::Double:
            if (mod_short || mod_unsigned || mod_signed) return false;
            out = Scalar{true, mod_long ? 128 : 64, false};
            return true;
        default:
            // void, auto, the C++23 extended float types, and anything
            // that is not a fundamental arithmetic type: stay silent.
            return false;
    }
}

// Best-effort spelling of a BuiltinType, for diagnostic text only.
// Mirrors the `--dump-ast` rendering in ast.cpp.
std::string spell_builtin(const Node& t) {
    const std::uint8_t m = t.type_modifiers;
    if (m == 0) return std::string(keyword_spelling(t.keyword_id));
    std::string s;
    auto emit = [&](std::string_view w) {
        if (!s.empty()) s += ' ';
        s += w;
    };
    if (m & kTypeModUnsigned) emit("unsigned");
    else if (m & kTypeModSigned) emit("signed");
    if (m & kTypeModShort) emit("short");
    if (m & kTypeModLongLong) emit("long long");
    else if (m & kTypeModLong) emit("long");
    emit(keyword_spelling(t.keyword_id));
    return s;
}

using ast_helpers::peel_parens;   // #1052 D1 — one definition

// Can every value of `src` be represented in `dst`? Both integral.
bool integer_range_covers(const Scalar& src, const Scalar& dst) {
    if (src.is_unsigned == dst.is_unsigned) return dst.bits >= src.bits;
    if (src.is_unsigned) return dst.bits > src.bits;  // needs a spare bit
    return false;                                     // signed -> unsigned
}

// Does the constant `v` fit in the integral type `dst`?
bool constant_fits(std::int64_t v, const Scalar& dst) {
    if (dst.is_unsigned) {
        if (v < 0) return false;
        if (dst.bits >= 64) return true;
        return static_cast<std::uint64_t>(v)
               <= ((std::uint64_t{1} << dst.bits) - 1);
    }
    if (dst.bits >= 64) return true;
    const std::int64_t limit = std::int64_t{1} << (dst.bits - 1);
    return v >= -limit && v <= limit - 1;
}

// An integral constant the pass can evaluate exactly. Unary `+`/`-` on
// a literal is folded; nothing else counts as constant here, which is
// what keeps the [dcl.init.list]/7 carve-out from being over-applied.
bool integral_constant(const Node* e, std::int64_t& out) {
    e = peel_parens(e);
    if (!e) return false;
    if (e->kind == NodeKind::UnaryOp && e->children.size() == 1
        && e->children[0]
        && (e->punct_id == PunctuatorId::Plus
            || e->punct_id == PunctuatorId::Minus)) {
        std::int64_t inner = 0;
        if (!integral_constant(e->children[0].get(), inner)) return false;
        out = (e->punct_id == PunctuatorId::Minus) ? -inner : inner;
        return true;
    }
    // Only `IntegerLit` — a `CharLit` keeps its content in `text`, not in
    // `int_value`, and a character/boolean source never narrows to any
    // integral type wide enough to be worth the risk of reading a payload
    // this pass has not verified.
    if (e->kind == NodeKind::IntegerLit) {
        out = e->int_value;
        return true;
    }
    return false;
}

// Is `e` a floating-point literal (possibly signed)? The *value* is not
// used: a floating literal carries no type information here (the `f` /
// `L` suffix is not on the node), so only the "floating -> integer is
// always narrowing" rule may consult this.
bool is_float_literal(const Node* e) {
    e = peel_parens(e);
    if (!e) return false;
    if (e->kind == NodeKind::UnaryOp && e->children.size() == 1
        && e->children[0]
        && (e->punct_id == PunctuatorId::Plus
            || e->punct_id == PunctuatorId::Minus)) {
        return is_float_literal(e->children[0].get());
    }
    return e->kind == NodeKind::FloatLit;
}

// The declared type slot of a variable-shaped declaration.
const Node* declared_type_of(const Declaration& d) {
    const Node* n = d.ast_node;
    if (!n) return nullptr;
    if (n->kind != NodeKind::VarDecl && n->kind != NodeKind::ParamDecl) {
        return nullptr;
    }
    if (n->children.empty()) return nullptr;
    return n->children[0].get();
}

// `e` is a plain unqualified name that ordinary lookup pins to exactly
// one variable whose declared type is a bare fundamental type. A
// `const` / `constexpr` source carries a `QualifiedType` wrapper and so
// fails `classify_builtin` — deliberately, because such a source may be
// a constant expression and the constant carve-out would then apply.
bool nonconstant_scalar_source(const Node* e, Scope* from,
                               const SymbolTable& st, Scalar& out,
                               const Node*& type_node,
                               SymbolTable* alias_context = nullptr) {
    e = peel_parens(e);
    if (!e || e->kind != NodeKind::NameRef || e->text.empty()) return false;
    LookupRequest req;
    req.path.push_back(e->text);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return false;
    const Declaration* var = nullptr;
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Variable) return false;
        if (var) return false;  // more than one — stay silent
        var = d;
    }
    if (!var || var->is_dependent || var->is_template) return false;
    // `constexpr long k = 7; char c{k};` is well-formed — the source is a
    // constant expression whose value survives. Unlike `const`, which
    // shows up as a `QualifiedType` wrapper on the type and is filtered
    // by `classify_builtin`, `constexpr` lives on a `DeclModifierList`
    // sibling and leaves the type slot bare, so it needs its own gate.
    if (var->is_constexpr || var->is_consteval || var->is_constinit) {
        return false;
    }
    const Node* t = declared_type_of(*var);
    // The list-conversion reader supplies already reduced operand types,
    // but this nonconstant proof must inspect the DECLARATION as well.
    // Follow aliases in their owning scope without stripping cv/reference
    // wrappers: `using L = long` is a runtime scalar, while aliases to
    // `const long` or `long&` must retain the constant-expression exclusions.
    // The original diagnostic pass leaves alias_context null and keeps its
    // deliberately bare-builtin-only behavior.
    if (alias_context) {
        t = peel_type_alias_chain(t, *alias_context,
            var->owning_scope ? var->owning_scope : from,
            alias_context->instance_registry());
    }
    if (!classify_builtin(t, out)) return false;
    type_node = t;
    return true;
}

// The single element of a braced initializer, or null. `int x{}` and
// aggregates with more than one element are not this pass's business.
const Node* sole_braced_element(const Node* init) {
    if (!init || init->kind != NodeKind::InitList) return nullptr;
    if (init->children.size() != 1 || !init->children[0]) return nullptr;
    return init->children[0].get();
}

void report(Diagnostics& diag, const Node& at, const std::string& from,
            const Node& to_type) {
    diag.error(loc_of(at), "narrowing conversion from '" + from + "' to '"
                               + spell_builtin(to_type)
                               + "' in a braced initializer");
}

void check_var_decl(const Node& n, Scope* current, const SymbolTable& st,
                    Diagnostics& diag) {
    // VarDecl children are (Type, Name, Init?).
    if (n.children.size() < 3) return;
    const Node* type_n = n.children[0].get();
    Scalar dst;
    if (!classify_builtin(type_n, dst)) return;
    const Node* elem = sole_braced_element(n.children[2].get());
    if (!elem) return;

    // [dcl.init.list]/7.1 — floating to integer is narrowing with no
    // constant carve-out.
    if (is_float_literal(elem)) {
        if (!dst.is_float) report(diag, *elem, "double", *type_n);
        // floating -> floating from a literal is skipped: the literal's
        // own type (`1.1f` vs `1.1`) is not recoverable from the node.
        return;
    }

    // [dcl.init.list]/7.4 — an integral constant is narrowing only when
    // the value does not survive the conversion.
    std::int64_t value = 0;
    if (integral_constant(elem, value)) {
        if (!dst.is_float && !constant_fits(value, dst)) {
            // A decimal integer literal takes the first of int / long
            // that holds it ([lex.icon]); name that in the message so
            // the text lines up with what other compilers print.
            const Scalar as_int{false, 32, false};
            report(diag, *elem,
                   constant_fits(value, as_int) ? "int" : "long int",
                   *type_n);
        }
        return;
    }

    Scalar src;
    const Node* src_type = nullptr;
    if (!nonconstant_scalar_source(elem, current, st, src, src_type)) return;

    bool narrows = false;
    if (src.is_float) {
        // 7.1 floating -> integer; 7.2 floating -> narrower floating.
        narrows = !dst.is_float || dst.bits < src.bits;
    } else if (!dst.is_float) {
        // 7.4 integer -> integer that cannot hold the whole range.
        narrows = !integer_range_covers(src, dst);
    }
    if (narrows) report(diag, *elem, spell_builtin(*src_type), *type_n);
}

void walk(Node& n, Scope* current, SymbolTable& st, Diagnostics& diag) {
    Scope* child_scope = current;
    if (Scope* s = st.scope_for(&n)) child_scope = s;

    if (n.kind == NodeKind::VarDecl) check_var_decl(n, current, st, diag);

    for (auto& c : n.children) {
        if (c) walk(*c, child_scope, st, diag);
    }
}

}  // namespace

bool list_conversion_provably_narrows(const Node& expression,
                                       const Node& source_type,
                                       const Node& target_type,
                                       SymbolTable& st,
                                       const Scope* scope) {
    auto core_type = [](const Node* t) {
        while (t && (t->kind == NodeKind::QualifiedType
                     || t->kind == NodeKind::ReferenceType)) {
            t = t->children.empty() ? nullptr : t->children[0].get();
        }
        return t;
    };
    const Node* from = core_type(&source_type);
    const Node* to = core_type(&target_type);
    Scalar dst;
    if (!classify_builtin(to, dst)) return false;
    if (to->keyword_id == KeywordId::Bool && from
        && (from->kind == NodeKind::PointerType
            || from->kind == NodeKind::MemberPointerType)) {
        return true;
    }
    Scalar src;
    if (!classify_builtin(from, src)) return false;
    if (src.is_float && !dst.is_float) return true;
    if (!src.is_float && !dst.is_float && integer_range_covers(src, dst)) {
        return false;
    }
    if (src.is_float && dst.is_float && dst.bits >= src.bits) return false;

    // The constant folder preserves integral types and reads constexpr
    // initializers. A plain name not pinned yet can be looked up on a
    // local copy; proving a conversion must not change the caller's AST.
    const Node* expr = peel_parens(&expression);
    NodePtr pinned;
    if (expr && expr->kind == NodeKind::NameRef && !expr->resolved_decl) {
        LookupRequest req;
        req.path.push_back(expr->text);
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (!res.is_ambiguous && res.candidates.size() == 1) {
            pinned = deep_copy(*expr);
            pinned->resolved_decl = res.candidates[0];
            expr = pinned.get();
        }
    }
    if (!src.is_float && expr) {
        if (auto value = semantics::nttp_value(*expr)) {
            // nttp_value stores an unsigned 64-bit constant's bits in
            // int64_t. A negative payload then denotes a positive value
            // above INT64_MAX, not a negative source expression.
            const bool high_unsigned = src.is_unsigned && src.bits == 64
                                       && *value < 0;
            if (!dst.is_float) {
                if (high_unsigned) return !(dst.is_unsigned && dst.bits == 64);
                return !constant_fits(*value, dst);
            }
            // Binary32 / binary64 represent an integer exactly when
            // its significant bits fit the significand. Avoid a host
            // float round trip (and any overflowing integer conversion).
            const int precision = dst.bits == 32 ? 24
                                  : dst.bits == 64 ? 53 : 0;
            if (!precision) return false;  // long double model unknown
            std::uint64_t magnitude = static_cast<std::uint64_t>(*value);
            if (!src.is_unsigned && *value < 0) magnitude = 0 - magnitude;
            if (!magnitude) return false;
            while ((magnitude & 1) == 0) magnitude >>= 1;
            int significant_bits = 0;
            while (magnitude) {
                ++significant_bits;
                magnitude >>= 1;
            }
            return significant_bits > precision;
        }
    }

    // Failure to fold is not proof of a nonconstant expression: a
    // constexpr call may simply exceed this AST folder's capabilities.
    // Reuse the diagnostic pass's nonconstant-name exclusions, also reading
    // aliases without erasing const/reference wrappers or declaration flags.
    Scalar named_src;
    const Node* named_type = nullptr;
    if (!nonconstant_scalar_source(expr, const_cast<Scope*>(scope), st,
                                   named_src, named_type, &st)) {
        return false;
    }
    if (src.is_float) return dst.is_float && dst.bits < src.bits;
    return dst.is_float || !integer_range_covers(src, dst);
}

void validate_narrowing(SymbolTable& st, Diagnostics& diag, Node& root) {
    walk(root, &st.root(), st, diag);
}
