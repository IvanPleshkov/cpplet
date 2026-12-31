#include "semantics/validate_narrowing.h"

#include "diagnostics/diagnostics.h"
#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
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

// A fundamental arithmetic type reduced to the properties
// [dcl.init.list]/7 asks about: floating vs integral, the value range
// and signedness of an integer KIND (`bits` is its width), and for a
// floating kind its floating-point conversion RANK ([conv.rank]/2,
// `bits`: float < double < long double — 7.2 is a rank rule, never a
// representation one, T2 N4) plus the format's significand digits
// (`digits`), which only the 7.3 constant-value exception reads. Width
// and rank are never compared across the is_float boundary.
struct Scalar {
    bool is_float = false;
    int bits = 0;
    bool is_unsigned = false;
    int digits = 0;
};

// [conv.rank]/2 among the three standard floating types.
int floating_conversion_rank(target::FloatKind f) {
    switch (f) {
        case target::FloatKind::Float:      return 0;
        case target::FloatKind::Double:     return 1;
        case target::FloatKind::LongDouble: return 2;
        case target::FloatKind::Float16:
        case target::FloatKind::BFloat16:
        case target::FloatKind::Float128:
        case target::FloatKind::GnuFloat128:
        case target::FloatKind::Float32:
        case target::FloatKind::Float64:
            return -1;   // extended: not judged by this one-sided pass
    }
    return -1;
}

// T2 (#2300) — through the ONE mapping (`int_kind_of` / `float_kind_of`,
// builtin_kinds.h) and the compilation's target: widths, signedness
// (plain `char`, `wchar_t`) and floating precisions are the target's,
// never this pass's own table. Only `float`, `double` and `long double`
// are judged among the floating types: the C++23 extended ones rank by
// [conv.rank]/2's own rules, which this one-sided pass does not model.
bool classify_builtin(const Node* t, Scalar& out, const target::TargetInfo& ti) {
    if (!t || t->kind != NodeKind::BuiltinType) return false;
    if (const std::optional<target::IntKind> k = semantics::int_kind_of(*t)) {
        const unsigned w = semantics::int_width(*k, ti);
        if (w == 0) return false;
        out = Scalar{false, static_cast<int>(w),
                     !semantics::int_is_signed(*k, ti), 0};
        return true;
    }
    if (t->keyword_id != KeywordId::Float && t->keyword_id != KeywordId::Double) {
        return false;
    }
    const std::optional<target::FloatKind> f = semantics::float_kind_of(*t, ti);
    if (!f) return false;
    const int rank = floating_conversion_rank(*f);
    const int digits = target::format_params(ti.float_format(*f)).mant_dig;
    if (rank < 0 || digits <= 0) return false;   // no binary parameters
    out = Scalar{true, rank, false, digits};
    return true;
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

// Does the constant fit in the integral type `dst`? `v` is the value,
// or — `v_is_u64` — the bit pattern of a value above INT64_MAX (the
// folder's representation of a 64-bit unsigned constant).
bool constant_fits(std::int64_t v, bool v_is_u64, const Scalar& dst) {
    if (v_is_u64) return dst.is_unsigned && dst.bits >= 64;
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

// Exact integer representability in the target binary floating format.
bool integer_fits_float(std::int64_t value, bool is_unsigned, int precision) {
    std::uint64_t magnitude = static_cast<std::uint64_t>(value);
    if (!is_unsigned && value < 0) magnitude = 0 - magnitude;
    if (!magnitude) return true;
    while ((magnitude & 1) == 0) magnitude >>= 1;
    int significant_bits = 0;
    while (magnitude) {
        ++significant_bits;
        magnitude >>= 1;
    }
    return significant_bits <= precision;
}

// An integral constant the pass evaluates EXACTLY, with its TYPE: an
// integer literal, or an expression over literals the ONE constant
// folder reduces (`-1u`, `-0x80000000`, `1 << 40`) — the folder types
// every literal by the ONE [lex.icon]/3 rule and computes in the
// promoted / common type on the target (T2 B1: this pass used to read a
// literal's `int_value` as an int64 and negate it typeless, so `-1u`
// was -1 and `0xFFFFFFFFFFFFFFFF` was -1 too). A name, a character or
// boolean literal is not judged here (the name leg below decides names).
struct TypedConstant {
    std::int64_t value = 0;
    bool is_u64 = false;          // `value` is a 64-bit unsigned pattern
    target::IntKind kind = target::IntKind::Int;
};
bool integral_constant(const Node* e, const target::TargetInfo& ti,
                       TypedConstant& out) {
    e = peel_parens(e);
    if (!e) return false;
    switch (e->kind) {
        case NodeKind::IntegerLit:
        case NodeKind::UnaryOp:
        case NodeKind::BinaryOp:
            break;
        default:
            return false;
    }
    NodePtr folded;
    const Node* lit = e;
    if (e->kind != NodeKind::IntegerLit) {
        folded = semantics::try_fold_constant(*e, ti);
        lit = folded.get();
    }
    if (!lit || lit->kind != NodeKind::IntegerLit) return false;
    const std::optional<target::IntKind> k =
        semantics::integer_literal_kind_of(*lit, ti);
    if (!k) return false;
    out.kind = *k;
    out.value = lit->int_value;
    out.is_u64 = !semantics::int_is_signed(*k, ti)
        && semantics::int_width(*k, ti) >= 64 && lit->int_value < 0;
    return true;
}

// The floating-point literal `e` is (possibly signed), or null. Its
// *value* is not used — only the "floating -> integer is always
// narrowing" rule consults it; its TYPE comes from the one [lex.fcon]/1
// rule, `floating_literal_kind_of`.
const Node* float_literal_of(const Node* e) {
    e = peel_parens(e);
    if (!e) return nullptr;
    if (e->kind == NodeKind::UnaryOp && e->children.size() == 1
        && e->children[0]
        && (e->punct_id == PunctuatorId::Plus
            || e->punct_id == PunctuatorId::Minus)) {
        return float_literal_of(e->children[0].get());
    }
    return e->kind == NodeKind::FloatLit ? e : nullptr;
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

bool names_enumeration(const Node& type, SymbolTable& st, const Scope* scope) {
    const Declaration* const d = class_decl_for_type(type, st, scope, st.instance_registry());
    return d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl;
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
    // `static_cast<T&&>(a)` names `a`.
    while (alias_context && e && e->kind == NodeKind::NamedCast && e->keyword_id == KeywordId::StaticCast
           && e->children.size() == 2 && e->children[0] && e->children[0]->kind == NodeKind::ReferenceType)
        e = peel_parens(e->children[1].get());
    if (!e || e->kind != NodeKind::NameRef || e->text.empty()) return false;
    LookupRequest req;
    req.path.push_back(e->text);
    req.from_scope = from;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup_declared_before(st, req, e->tu_order);   // #2612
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
    // A parameter of a requires-expression has its type substituted.
    const Node* t = alias_context && var->synthesized_type ? var->synthesized_type.get()
                                                           : declared_type_of(*var);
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
        // A parameter is no constant, whatever it is bound to or qualified with ([expr.const]).
        while (var->ast_node && var->ast_node->kind == NodeKind::ParamDecl && t
               && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType) && !t->children.empty())
            t = peel_type_alias_chain(t->children[0].get(), *alias_context,
                                      var->owning_scope ? var->owning_scope : from, alias_context->instance_registry());
    }
    if (!classify_builtin(t, out, st.target_info())
        && !(alias_context && t && t->kind != NodeKind::QualifiedType && t->kind != NodeKind::ReferenceType
             && names_enumeration(*t, *alias_context, var->owning_scope ? var->owning_scope : from)))
        return false;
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
    if (!classify_builtin(type_n, dst, st.target_info())) return;
    const Node* elem = sole_braced_element(n.children[2].get());
    if (!elem) return;

    // #2579 — a floating CONSTANT source (a literal, `-1e39L`, `1e20L * 1e19L`,
    // a constexpr object), evaluated by the one floating evaluator
    // (`fold_floating_constant`, fold_constants.cpp) in the target's
    // formats: its TYPE is the folded literal's.
    //   7.1 floating -> integer: always narrowing, constant or not.
    //   7.2 floating -> a floating type of LOWER conversion rank: narrowing
    //       unless the value after conversion is within the destination's
    //       range, even if not exact (`float f{0.1}` is fine, `float
    //       f{1e39L}` is not). `fold_floating_constant_as` refuses exactly
    //       a finite value that converts to a non-finite one.
    // This pass runs before names are pinned: a constant NAMED as the whole
    // initializer (`float c{big}`) is looked up here, on a copy (proving a
    // conversion must not change the tree), as `list_conversion_provably_
    // narrows` does.
    const Node* source = elem;
    NodePtr pinned;
    if (const Node* bare = peel_parens(elem);
        bare && bare->kind == NodeKind::NameRef && !bare->resolved_decl
        && !bare->text.empty()) {
        LookupRequest req;
        req.path.push_back(bare->text);
        req.from_scope = current;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (!res.is_ambiguous && res.candidates.size() == 1
            && res.candidates[0]->kind == DeclKind::Variable) {
            pinned = deep_copy(*bare);
            pinned->resolved_decl = res.candidates[0];
            source = pinned.get();
        }
    }
    if (const NodePtr folded = semantics::fold_floating_constant(*source, st.target_info())) {
        Node src_t;
        src_t.kind = NodeKind::BuiltinType;
        src_t.keyword_id = folded->keyword_id;
        src_t.type_modifiers = folded->type_modifiers;
        if (!dst.is_float) {
            if (const auto fk = semantics::floating_literal_kind_of(*folded, st.target_info())) {
                const NodePtr named = semantics::float_kind_type_node(*fk, *elem);
                report(diag, *elem, spell_builtin(*named), *type_n);
            }
            return;
        }
        Scalar src;
        if (classify_builtin(&src_t, src, st.target_info()) && src.is_float
            && dst.bits < src.bits
            && !semantics::fold_floating_constant_as(*source, *type_n, st.target_info())) {
            report(diag, *elem, spell_builtin(src_t), *type_n);
        }
        return;
    }

    // [dcl.init.list]/7.1 — floating to integer is narrowing with no
    // constant carve-out.
    if (const Node* flit = float_literal_of(elem)) {
        if (!dst.is_float) {
            // Named by the literal's own type, as g++ and clang name it:
            // `int a{1.0L}` narrows from 'long double', `{1.0f}` from
            // 'float'. A user-defined literal (no kind) is not a FloatLit
            // of a builtin type and is left alone.
            if (const auto fk = semantics::floating_literal_kind_of(*flit, st.target_info())) {
                const NodePtr src_t = semantics::float_kind_type_node(*fk, *elem);
                report(diag, *elem, spell_builtin(*src_t), *type_n);
            }
        }
        // floating -> floating from a literal is skipped: the literal's
        // own type (`1.1f` vs `1.1`) is not recoverable from the node.
        return;
    }

    // [dcl.init.list]/7.4 — an integral constant is narrowing only when
    // the value does not survive the conversion. The message names the
    // constant's own type (the [lex.icon]/3 one for a literal), as g++
    // and clang do: `int a{0x80000000}` narrows from 'unsigned int'.
    TypedConstant c;
    if (integral_constant(elem, st.target_info(), c)) {
        if (dst.is_float ? !integer_fits_float(c.value, c.is_u64, dst.digits)
                         : !constant_fits(c.value, c.is_u64, dst)) {
            const NodePtr src_t = semantics::int_kind_type_node(c.kind, *elem);
            report(diag, *elem, spell_builtin(*src_t), *type_n);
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
    } else {
        narrows = true; // nonconstant integral -> floating, [dcl.init.list]/7.3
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
                                       const Scope* scope, bool never_constant) {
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
    if (!classify_builtin(to, dst, st.target_info())) return false;
    if (to->keyword_id == KeywordId::Bool && from
        && (from->kind == NodeKind::PointerType
            || from->kind == NodeKind::MemberPointerType)) {
        return true;
    }
    Scalar src;
    if (!classify_builtin(from, src, st.target_info())) return false;
    if (src.is_float && !dst.is_float) return true;
    if (!src.is_float && !dst.is_float && integer_range_covers(src, dst)) {
        return false;
    }
    if (src.is_float && dst.is_float && dst.bits >= src.bits) return false;
    if (never_constant) return true;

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
        LookupResult res = lookup_declared_before(st, req, expr->tu_order);   // #2612
        if (!res.is_ambiguous && res.candidates.size() == 1) {
            pinned = deep_copy(*expr);
            pinned->resolved_decl = res.candidates[0];
            expr = pinned.get();
        }
    }
    if (expr && expr->kind == NodeKind::CallExpr && expr->children.size() == 2
        && expr->children[0] && expr->children[1]) {
        const UnevaluatedPick pick = pick_unevaluated_call(st, *expr->children[0],
            const_cast<Scope*>(scope), *expr->children[1]);
        if (pick.decl && (pick.decl->is_constexpr || pick.decl->is_consteval)) {
            pinned = deep_copy(*expr);
            pinned->children[0]->resolved_decl = pick.decl;
            expr = pinned.get();
        }
    }
    if (!src.is_float && expr) {
        if (auto value = semantics::nttp_value(*expr, st.target_info())) {
            // nttp_value stores an unsigned 64-bit constant's bits in
            // int64_t. A negative payload then denotes a positive value
            // above INT64_MAX, not a negative source expression.
            const bool high_unsigned = src.is_unsigned && src.bits >= 64
                                       && *value < 0;
            if (!dst.is_float) {
                return !constant_fits(*value, high_unsigned, dst);
            }
            // [dcl.init.list]/7.3 — a binary floating format represents
            // an integer exactly when its significant bits fit the
            // significand (`dst.digits`, the target format's). Avoid a
            // host float round trip (and any overflowing integer
            // conversion).
            return !integer_fits_float(*value, src.is_unsigned, dst.digits);
        }
    }

    // Failure to fold is not proof of a nonconstant expression: a
    // constexpr call may simply exceed this AST folder's capabilities.
    // Reuse the diagnostic pass's nonconstant-name exclusions, also reading
    // aliases without erasing const/reference wrappers or declaration flags.
    if (expr && expr->kind == NodeKind::CallExpr && expr->children.size() == 2
        && expr->children[0] && expr->children[1]) {
        const UnevaluatedPick pick = pick_unevaluated_call(st, *expr->children[0],
            const_cast<Scope*>(scope), *expr->children[1]);
        // A call to a non-constexpr function cannot use the constant-value
        // exception, including declval-like declarations in a decltype.
        if (pick.decl && !pick.decl->is_constexpr && !pick.decl->is_consteval) {
            if (src.is_float) return dst.is_float && dst.bits < src.bits;
            return dst.is_float || !integer_range_covers(src, dst);
        }
    }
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

namespace {
// The enumeration without a fixed underlying type that `type` names, null for any other type.
const Declaration* enumeration_without_base(const Node* type, SymbolTable& st, const Scope* scope) {
    type = type ? ast_helpers::peel_cv(type) : nullptr;
    if (!type || (type->kind != NodeKind::NameRef && type->kind != NodeKind::QualifiedName) || tree_has_dependent_name_ref(*type)) return nullptr;
    const Declaration* const d = class_decl_for_type(*type, st, scope, st.instance_registry());
    const Node* const e = d ? d->ast_node.get() : nullptr;
    return e && e->kind == NodeKind::EnumDecl && e->keyword_id != KeywordId::Class && e->keyword_id != KeywordId::Struct
            && !ast_helpers::enum_decl_parts(*e).base ? d : nullptr;
}

// Is `x` a number, or of another enumeration than `of`?
bool initializes_no_enumeration(const Node& x, const Declaration& of, SymbolTable& st, const Scope* scope) {
    const NodePtr type = infer_type(x, st, scope, st.instance_registry());
    const Node* t = type.get();
    while (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) t = t->children[0].get();
    t = t ? ast_helpers::peel_cv(t) : nullptr;
    if (!t || tree_has_dependent_name_ref(*t)) return false;
    if (semantics::int_kind_of(*t) || semantics::float_kind_of(*t, st.target_info())) return true;
    const Declaration* const d = class_decl_for_type(*t, st, scope, st.instance_registry());
    // (The body of a lambda has a copy: one enumeration, declared at one place.)
    return d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl
        && !(d->name == of.name && d->ast_node->start_loc.line == of.ast_node->start_loc.line
             && d->ast_node->start_loc.column == of.ast_node->start_loc.column);
}

void check_enumeration_lists(const Node& n, const Scope* scope, const Node* returned, SymbolTable& st, Diagnostics& diag) {
    // In an instance of a template these answer a question.
    if (n.kind == NodeKind::TemplateDecl || n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::DecltypeExpr) return;
    if (const Scope* const s = st.scope_for(&n)) scope = s;
    if (n.kind == NodeKind::FuncDef) returned = n.children.empty() ? nullptr : n.children[0].get();
    if (n.kind == NodeKind::LambdaExpr) returned = nullptr;
    const auto child = [&](std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; };
    const Node* type = nullptr;
    const Node* init = nullptr;
    switch (n.kind) {
    case NodeKind::VarDecl: type = child(0); init = child(2); break;
    case NodeKind::CallExpr: type = child(0); init = child(1); break;
    case NodeKind::NewExpr: type = child(n.is_pack ? 1 : 0); init = child(n.is_pack ? 2 : 1); break;
    case NodeKind::ReturnStmt: type = returned; init = child(0); break;
    default: break;
    }
    if (const Node* const x = sole_braced_element(init))
        if (const Declaration* const e = x->kind == NodeKind::InitList ? nullptr : enumeration_without_base(type, st, scope))
            if (initializes_no_enumeration(*x, *e, st, scope))
                diag.error(loc_of(*x), "a braced number does not initialize the enumeration '" + std::string(e->name)
                                           + "', whose underlying type is not fixed");
    for (const auto& c : n.children)
        if (c) check_enumeration_lists(*c, scope, returned, st, diag);
}

void check_integer_literals(const Node& n, const target::TargetInfo& ti,
                            Diagnostics& diag) {
    if (n.kind == NodeKind::IntegerLit && n.ud_suffix.empty()
        && !n.literal_magnitude_overflow
        && !semantics::integer_literal_kind_of(n, ti)) {
        diag.error(loc_of(n), "integer literal is too large to be represented "
                              "in any of its allowed types ([lex.icon]/4: "
                              "cpplet has no extended integer type)");
    }
    for (const auto& c : n.children) {
        if (c) check_integer_literals(*c, ti, diag);
    }
}
}  // namespace

void validate_enumeration_lists(SymbolTable& st, Diagnostics& diag, const Node& root) {
    check_enumeration_lists(root, &st.root(), nullptr, st, diag);
}

void validate_integer_literals(SymbolTable& st, Diagnostics& diag,
                               const Node& root) {
    check_integer_literals(root, st.target_info(), diag);
}
