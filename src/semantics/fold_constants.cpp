#include "semantics/fold_constants.h"

#include "diagnostics/diagnostics.h"
#include "ir/ir.h"
#include "semantics/ast_helpers.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <cstdint>
#include <limits>
#include <exception>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>

namespace semantics {

namespace {

struct FoldedValue {
    enum Kind { None, Int, Bool };
    Kind kind = None;
    std::int64_t int_val = 0;
    bool bool_val = false;
};

// `depth` guards the #1186 constant-variable splice below against a
// resolution cycle (`constexpr int a = b; constexpr int b = a;`); every
// other leg passes it through untouched.
FoldedValue eval(const Node& expr, int depth = 0);

// Defined further down (next to the backend fold, which is its other
// caller): the initializer of the constant object a name denotes, or
// null when the name is anything else. ONE definition — the AST fold
// below and `lower_for_fold` must agree on what "a constant object" is.
const Node* constant_var_initializer(const Node& name);

FoldedValue eval_binary(const Node& expr, const FoldedValue& l,
                          const FoldedValue& r) {
    if (l.kind == FoldedValue::Int && r.kind == FoldedValue::Int) {
        const std::int64_t li = l.int_val;
        const std::int64_t ri = r.int_val;
        switch (expr.punct_id) {
            case PunctuatorId::Plus:
                return {FoldedValue::Int, li + ri, false};
            case PunctuatorId::Minus:
                return {FoldedValue::Int, li - ri, false};
            case PunctuatorId::Star:
                return {FoldedValue::Int, li * ri, false};
            case PunctuatorId::Slash:
                if (ri == 0) return {};
                return {FoldedValue::Int, li / ri, false};
            case PunctuatorId::Percent:
                if (ri == 0) return {};
                return {FoldedValue::Int, li % ri, false};
            case PunctuatorId::Less:
                return {FoldedValue::Bool, 0, li <  ri};
            case PunctuatorId::LessEqual:
                return {FoldedValue::Bool, 0, li <= ri};
            case PunctuatorId::Greater:
                return {FoldedValue::Bool, 0, li >  ri};
            case PunctuatorId::GreaterEqual:
                return {FoldedValue::Bool, 0, li >= ri};
            case PunctuatorId::Equal:
                return {FoldedValue::Bool, 0, li == ri};
            case PunctuatorId::NotEqual:
                return {FoldedValue::Bool, 0, li != ri};
            case PunctuatorId::Amp:
                return {FoldedValue::Int, li & ri, false};
            case PunctuatorId::Pipe:
                return {FoldedValue::Int, li | ri, false};
            case PunctuatorId::Caret:
                return {FoldedValue::Int, li ^ ri, false};
            case PunctuatorId::LeftShift:
                return {FoldedValue::Int, li << ri, false};
            case PunctuatorId::RightShift:
                return {FoldedValue::Int, li >> ri, false};
            default:
                return {};
        }
    }
    if (l.kind == FoldedValue::Bool && r.kind == FoldedValue::Bool) {
        switch (expr.punct_id) {
            case PunctuatorId::LogicalAnd:
                return {FoldedValue::Bool, 0, l.bool_val && r.bool_val};
            case PunctuatorId::LogicalOr:
                return {FoldedValue::Bool, 0, l.bool_val || r.bool_val};
            case PunctuatorId::Equal:
                return {FoldedValue::Bool, 0, l.bool_val == r.bool_val};
            case PunctuatorId::NotEqual:
                return {FoldedValue::Bool, 0, l.bool_val != r.bool_val};
            default:
                return {};
        }
    }
    return {};
}

FoldedValue eval_unary(const Node& expr, const FoldedValue& o) {
    if (o.kind == FoldedValue::Int) {
        switch (expr.punct_id) {
            case PunctuatorId::Minus:
                return {FoldedValue::Int, -o.int_val, false};
            case PunctuatorId::Tilde:
                return {FoldedValue::Int, ~o.int_val, false};
            case PunctuatorId::LogicalNot:
                return {FoldedValue::Bool, 0, o.int_val == 0};
            default:
                return {};
        }
    }
    if (o.kind == FoldedValue::Bool) {
        switch (expr.punct_id) {
            case PunctuatorId::LogicalNot:
                return {FoldedValue::Bool, 0, !o.bool_val};
            default:
                return {};
        }
    }
    return {};
}

FoldedValue eval(const Node& expr, int depth);

// C-4 rule (b), review note N1. The value of an enumerator IN THIS
// INSTANCE, folded through the ONE folder. An enumerator WITH an
// explicit initialiser folds that initialiser; one WITHOUT is its
// PREDECESSOR's value + 1 ([dcl.enum]/5), so the chase walks back to
// the nearest preceding explicit initialiser and adds the distance.
//
// `Declaration::enumerator_value` must NOT be the fallback, and this
// is the whole point of the note: that field is filled at scope-build
// time, BEFORE any substitution, and its documented gap is "non-literal
// initialisers fall back to 0". For `enum : int { k = sizeof(T) * 2, m
// };` it therefore reads `m == 1` in EVERY instance — so `Arr<m>` would
// be filed as the single plausible key `Arr<1>` (true values 9 and 3),
// a fabricated literal `materialize_one`'s refusal can never catch,
// which is strictly worse than the bare shared name the pre-C-4
// compiler filed. When any link of the chain cannot fold, this returns
// nothing and the loud refusal fires instead.
FoldedValue fold_enumerator(const Declaration& ed, int depth) {
    const Node* en = ed.ast_node;
    const Node* decl = ed.enum_decl_node;
    if (!en || en->kind != NodeKind::Enumerator || !decl) return {};
    // PER-INSTANCE enumerators only. A namespace-scope enum names one
    // value program-wide, so its name is already a stable key component
    // and folding it CHANGES an existing key spelling — a whole-program
    // hazard (#1040). Measured: folding `subrange_kind::sized` re-spells
    // `subrange<…, subrange_kind::sized>` as `subrange<…, 1>`, which
    // files a second decoy beside the first and gains two Placeholders
    // in `subrange::next` / `::prev`. Only an enum declared inside a
    // template has a different value per instance, which is the whole
    // reason [temp.type]/1 needs the value here.
    const Scope* home = ed.owning_scope;
    if (!home || !scope_pred::is_class(home)) return {};
    if (!scope_inside_template(home)
        && !(home->owning_decl && home->owning_decl->is_specialization)) {
        return {};
    }
    auto explicit_init = [](const Node& e) -> const Node* {
        return (e.children.size() >= 2 && e.children[1]) ? e.children[1].get()
                                                          : nullptr;
    };
    // The enumerators of this EnumDecl, in source order (the decl may
    // also carry a name and an underlying-type child).
    std::vector<const Node*> es;
    for (const auto& c : decl->children) {
        if (c && c->kind == NodeKind::Enumerator) es.push_back(c.get());
    }
    std::size_t idx = es.size();
    for (std::size_t i = 0; i < es.size(); ++i) {
        if (es[i] == en) { idx = i; break; }
    }
    if (idx == es.size()) {
        // The pin reaches an enumerator of a DIFFERENT copy of the enum
        // (a primary's, a C-2 residue): its `sizeof(T)` cannot fold
        // here and guessing would fabricate a value. Refuse.
        const Node* init = explicit_init(*en);
        if (!init) return {};
        const FoldedValue v = eval(*init, depth + 1);
        if (v.kind == FoldedValue::Int) return v;
        if (v.kind == FoldedValue::Bool) {
            return {FoldedValue::Int, v.bool_val ? 1 : 0, false};
        }
        return {};
    }
    std::size_t j = idx;
    const Node* init = nullptr;
    while (true) {
        init = explicit_init(*es[j]);
        if (init || j == 0) break;
        --j;
    }
    std::int64_t base = 0;
    if (init) {
        const FoldedValue v = eval(*init, depth + 1);
        if (v.kind == FoldedValue::Int)       base = v.int_val;
        else if (v.kind == FoldedValue::Bool) base = v.bool_val ? 1 : 0;
        else                                  return {};   // -> loud refusal
    }
    return {FoldedValue::Int,
            base + static_cast<std::int64_t>(idx - j), false};
}

// The Declaration behind a name that denotes an ENUMERATOR, or null.
// Mirrors `integral_object_type`'s two-step pin lookup: a NameRef
// carries the pin itself, a QualifiedName (`E::k`, `Box<int>::E::k`)
// carries it on its last component.
const Declaration* enumerator_decl(const Node& name) {
    const Declaration* d = name.resolved_decl;
    if (!d && !name.children.empty() && name.children.back()) {
        d = name.children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Enumerator) return nullptr;
    return d;
}

// The declared type of the VarDecl a constant name is pinned to, peeled
// through `const` / `volatile` wrappers — or null when the declaration
// is not a plain builtin object. A REFERENCE or POINTER NTTP argument
// names the OBJECT, not its value, so only a BuiltinType shape may be
// replaced by a literal (#1186).
const Node* integral_object_type(const Node& name) {
    const Declaration* d = name.resolved_decl;
    if (!d && !name.children.empty() && name.children.back()) {
        d = name.children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Variable) return nullptr;
    const Node* var = d->ast_node;
    if (!var || var->kind != NodeKind::VarDecl || var->children.empty()) {
        return nullptr;
    }
    const Node* t = var->children[0].get();
    while (t && t->kind == NodeKind::QualifiedType && !t->children.empty()) {
        t = t->children[0].get();
    }
    if (!t || t->kind != NodeKind::BuiltinType) return nullptr;
    switch (t->keyword_id) {
        case KeywordId::Bool:
        case KeywordId::Char:
        case KeywordId::Char8T:
        case KeywordId::Char16T:
        case KeywordId::Char32T:
        case KeywordId::WCharT:
        case KeywordId::Short:
        case KeywordId::Int:
        case KeywordId::Long:
            return t;
        default:
            return nullptr;   // float/double/void/auto: not an NTTP value
    }
}

// Narrow `v` to the width and signedness of a builtin integral type, so
// `static constexpr unsigned char k = 300;` folds to 44 and not to 300.
// Mirrors canonical_name.cpp's `nttp_narrow` — the two must agree,
// because this fold's literal is what that speller later keys on.
std::int64_t narrow_to_builtin(std::int64_t v, const Node& t) {
    if (t.keyword_id == KeywordId::Bool) return v != 0 ? 1 : 0;
    const std::int64_t width = sizeof_of_type_ast(t);
    if (width <= 0 || width >= 8) return v;
    bool is_signed = true;
    if ((t.type_modifiers & kTypeModUnsigned) != 0) {
        is_signed = false;
    } else {
        switch (t.keyword_id) {
            case KeywordId::Char8T:
            case KeywordId::Char16T:
            case KeywordId::Char32T:
                is_signed = false;
                break;
            default:
                break;
        }
    }
    const unsigned bits = static_cast<unsigned>(width) * 8;
    const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
    std::uint64_t raw = static_cast<std::uint64_t>(v) & mask;
    if (is_signed && (raw & (std::uint64_t{1} << (bits - 1))) != 0) {
        raw |= ~mask;
    }
    return static_cast<std::int64_t>(raw);
}

// Well-formed code never nests constant initializers this deep.
constexpr int kMaxNameFoldDepth = 32;

FoldedValue eval(const Node& expr, int depth) {
    switch (expr.kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // #1186 — [temp.type]/1: two template-ids name the same
            // entity iff their non-type arguments have IDENTICAL
            // VALUES, so the name of an integral constant object is a
            // stand-in for its value and must fold to it. Without this
            // leg `Box<int>` and `Box<char>`, whose member `Arr<n>`
            // names the per-instance `static constexpr int n =
            // sizeof(T);`, both file the key `Arr<n>` and the second
            // silently runs the first's body.
            if (depth >= kMaxNameFoldDepth) return {};
            // C-4 rule (b) — an ENUMERATOR of an enum declared in the
            // class is a per-instance constant object exactly like the
            // `static constexpr int n` #1186 fixed: `Arr<E::k>` must
            // spell k's value in THIS instance, not the bare name
            // every instance shares. scope_builder already computed
            // the value (`Declaration::enumerator_value`), so this leg
            // only has to read it. A scoped enum's enumerator is still
            // an integral constant expression once converted, and the
            // key needs the same number either way.
            if (const Declaration* ed = enumerator_decl(expr)) {
                // Prefer the enumerator's OWN initialiser over
                // scope-builder's `enumerator_value`: that field is
                // filled at scope-build time, which is before any
                // substitution, and its documented gap is "non-literal
                // initialisers fall back to 0" — exactly the
                // per-instance shape here (`enum : int { k = sizeof(T)
                // * 2 };` would fold to 0 for every instance and file
                // ONE `Arr<0>`, which is the collision, not the fix).
                // Only an enumerator with no explicit initialiser
                // (the implicit 0/previous+1 form) reads the field.
                return fold_enumerator(*ed, depth);
            }
            const Node* type = integral_object_type(expr);
            if (!type) return {};
            const Node* init = constant_var_initializer(expr);
            if (!init) return {};
            const FoldedValue v = eval(*init, depth + 1);
            if (type->keyword_id == KeywordId::Bool) {
                if (v.kind == FoldedValue::Bool) return v;
                if (v.kind == FoldedValue::Int) {
                    return {FoldedValue::Bool, 0, v.int_val != 0};
                }
                return {};
            }
            if (v.kind == FoldedValue::Int) {
                return {FoldedValue::Int,
                        narrow_to_builtin(v.int_val, *type), false};
            }
            if (v.kind == FoldedValue::Bool) {
                return {FoldedValue::Int, v.bool_val ? 1 : 0, false};
            }
            return {};
        }
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr: {
            // The post-substitution `sizeof(T)` → `sizeof(char)` form
            // an instance's `static constexpr int n = sizeof(T);`
            // carries. Same width table canonical_name.cpp's
            // `eval_const_nttp` uses, so the folded literal and the
            // key that speller would have produced agree by
            // construction; an operand whose size the AST cannot give
            // (a class, an unpeeled alias, a still-dependent name)
            // answers -1 and does not fold.
            if (expr.children.size() != 1 || !expr.children[0]) return {};
            const std::int64_t sz = sizeof_of_type_ast(*expr.children[0]);
            if (sz < 0) return {};
            return {FoldedValue::Int, sz, false};
        }
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            // C-4 rule (b) — a cast to an integral type around a
            // foldable operand. `static constexpr int n =
            // static_cast<int>(sizeof(T));` is the IDIOMATIC spelling
            // of #1186's shape (the review's q1), and without this leg
            // the initialiser does not fold, the argument keeps its
            // NAME, and `Arr<n>` is silently shared by every instance.
            // Only a cast whose TARGET is a builtin integral type
            // folds, and the value is narrowed to it exactly as the
            // named-object leg narrows — so the literal this produces
            // and the key canonical_name.cpp would spell agree.
            // `const_cast` / `reinterpret_cast` / `dynamic_cast` never
            // produce a value here.
            if (expr.kind == NodeKind::NamedCast
                && expr.keyword_id != KeywordId::StaticCast) {
                return {};
            }
            if (expr.children.size() != 2 || !expr.children[0]
                || !expr.children[1]) {
                return {};
            }
            const Node* t = expr.children[0].get();
            while (t && t->kind == NodeKind::QualifiedType
                   && !t->children.empty()) {
                t = t->children[0].get();
            }
            if (!t || t->kind != NodeKind::BuiltinType) return {};
            const FoldedValue v = eval(*expr.children[1], depth);
            std::int64_t raw = 0;
            if (v.kind == FoldedValue::Int)       raw = v.int_val;
            else if (v.kind == FoldedValue::Bool) raw = v.bool_val ? 1 : 0;
            else                                  return {};
            if (t->keyword_id == KeywordId::Bool) {
                return {FoldedValue::Bool, 0, raw != 0};
            }
            switch (t->keyword_id) {
                case KeywordId::Char:
                case KeywordId::Char8T:
                case KeywordId::Char16T:
                case KeywordId::Char32T:
                case KeywordId::WCharT:
                case KeywordId::Short:
                case KeywordId::Int:
                case KeywordId::Long:
                    break;
                default:
                    return {};   // float/double/void/auto: not an NTTP value
            }
            return {FoldedValue::Int, narrow_to_builtin(raw, *t), false};
        }
        case NodeKind::IntegerLit:
            return {FoldedValue::Int, expr.int_value, false};
        case NodeKind::BoolLit:
            return {FoldedValue::Bool, 0,
                    expr.keyword_id == KeywordId::True};
        case NodeKind::ParenExpr:
            return expr.children.empty() ? FoldedValue{}
                                          : eval(*expr.children[0], depth);
        case NodeKind::BinaryOp:
            if (expr.children.size() != 2) return {};
            return eval_binary(expr,
                               eval(*expr.children[0], depth),
                               eval(*expr.children[1], depth));
        case NodeKind::UnaryOp:
            if (expr.children.empty()) return {};
            return eval_unary(expr, eval(*expr.children[0], depth));
        case NodeKind::TernaryExpr: {
            // Only the SELECTED branch is evaluated, per [expr.const].
            // That is load-bearing rather than an optimisation: the
            // recursive-trait idiom `cond ? I : Next<I+1, …>::value`
            // terminates precisely because the unfoldable arm is the
            // one not taken.
            if (expr.children.size() != 3) return {};
            const FoldedValue c = eval(*expr.children[0], depth);
            bool taken = false;
            if (c.kind == FoldedValue::Bool)      taken = c.bool_val;
            else if (c.kind == FoldedValue::Int)  taken = c.int_val != 0;
            else                                  return {};
            return eval(*expr.children[taken ? 1 : 2], depth);
        }
        default:
            return {};
    }
}

NodePtr make_int_lit(std::int64_t v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::IntegerLit;
    n->int_value = v;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_bool_lit(bool v, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BoolLit;
    n->keyword_id = v ? KeywordId::True : KeywordId::False;
    n->int_value = v ? 1 : 0;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

bool is_literal(const Node& n) {
    return n.kind == NodeKind::IntegerLit
        || n.kind == NodeKind::BoolLit;
}

}  // namespace

std::int64_t sizeof_of_type_ast(const Node& t) {
    switch (t.kind) {
        case NodeKind::QualifiedType:
            return t.children.empty() ? -1
                                       : sizeof_of_type_ast(*t.children[0]);
        case NodeKind::ReferenceType:
            // [expr.sizeof]/2 — `sizeof` of a reference is the size of
            // the REFERENCED type, not the pointer slot a reference
            // occupies in a class layout (#586). Mirrors the peel in
            // the IR's `Lowerer::sizeof_of_type`; the two must agree.
            return t.children.empty() ? -1
                                      : sizeof_of_type_ast(*t.children[0]);
        case NodeKind::PointerType:
            return 8;
        case NodeKind::BuiltinType:
            break;
        default:
            return -1;
    }
    const bool is_short = (t.type_modifiers & kTypeModShort) != 0;
    const bool is_long = (t.type_modifiers
                          & (kTypeModLong | kTypeModLongLong)) != 0;
    switch (t.keyword_id) {
        case KeywordId::Bool:     return 1;
        case KeywordId::Char:     return 1;
        case KeywordId::Char8T:   return 1;
        case KeywordId::Char16T:  return 2;
        case KeywordId::Char32T:  return 4;
        case KeywordId::WCharT:   return 4;
        case KeywordId::Short:    return 2;
        case KeywordId::Int:      return is_short ? 2 : (is_long ? 8 : 4);
        case KeywordId::Long:     return 8;
        case KeywordId::Float:    return is_long ? 16 : 4;
        case KeywordId::Double:   return is_long ? 16 : 8;
        case KeywordId::Float16:  return 2;
        case KeywordId::BFloat16: return 2;
        case KeywordId::Float32:  return 4;
        case KeywordId::Float64:  return 8;
        case KeywordId::Float128: return 16;
        default:                  return -1;
    }
}

NodePtr try_fold_constant(const Node& expr) {
    const FoldedValue v = eval(expr);
    if (v.kind == FoldedValue::Int)  return make_int_lit(v.int_val, expr);
    if (v.kind == FoldedValue::Bool) return make_bool_lit(v.bool_val, expr);
    return nullptr;
}

const Node* enum_underlying_type(const Node& ed, NodePtr& storage) {
    if (ed.kind != NodeKind::EnumDecl) return nullptr;
    const ast_helpers::EnumDeclParts parts = ast_helpers::enum_decl_parts(ed);
    if (parts.base) return parts.base;   // [dcl.enum]/5: the fixed type
    auto builtin = [&](bool is_unsigned, std::uint8_t width_mod) {
        auto t = std::make_unique<Node>();
        t->kind = NodeKind::BuiltinType;
        t->keyword_id = KeywordId::Int;
        t->start_loc = ed.start_loc;
        t->end_loc = ed.end_loc;
        t->type_modifiers = static_cast<std::uint8_t>(
            width_mod | (is_unsigned ? kTypeModUnsigned : 0));
        storage = std::move(t);
        return storage.get();
    };
    // [dcl.enum]/5: a SCOPED enum with no enum-base has the fixed
    // underlying type `int`.
    if (ed.keyword_id == KeywordId::Class
        || ed.keyword_id == KeywordId::Struct) {
        return builtin(false, 0);
    }
    // No fixed type: [dcl.enum]/7 leaves the type implementation-
    // defined but it must represent every enumerator value, and
    // [conv.prom]/3 promotes to the FIRST of int, unsigned int, long,
    // unsigned long, long long, unsigned long long that represents all
    // the values of the enumeration — the choice clang also makes for
    // the storage, so one answer serves both. Testing the enumerator
    // min / max against each type's range is the same test as the
    // [dcl.enum]/8 value range: every candidate's range is a full
    // bit-width range. A value that does not fold is NOT guessed.
    std::int64_t lo = 0, hi = 0;
    bool any = false;
    std::int64_t running = 0;
    // `running` is the implicit value of the NEXT enumerator (the previous
    // one + 1, [dcl.enum]/2). When the previous value is INT64_MAX that
    // successor is not representable here — an implicit follower is then
    // refused (no guess) instead of overflowing the compiler's own
    // arithmetic (review note of the 2026-09-24 landing).
    bool next_unrepresentable = false;
    for (std::size_t k = parts.first_enumerator; k < ed.children.size();
         ++k) {
        const Node* e = ed.children[k].get();
        if (!e || e->kind != NodeKind::Enumerator) continue;
        std::int64_t v = running;
        if (!(e->children.size() >= 2 && e->children[1])
            && next_unrepresentable) {
            return nullptr;
        }
        if (e->children.size() >= 2 && e->children[1]) {
            // A literal above INT64_MAX (`0xFFFFFFFFFFFFFFFF`) is stored
            // wrapped negative (ast.cpp): its value is not representable
            // here, so refuse rather than read it as -1.
            if (e->children[1]->kind == NodeKind::IntegerLit
                && e->children[1]->int_value < 0) {
                return nullptr;
            }
            const FoldedValue f = eval(*e->children[1]);
            if (f.kind == FoldedValue::Int)       v = f.int_val;
            else if (f.kind == FoldedValue::Bool) v = f.bool_val ? 1 : 0;
            else return nullptr;
        }
        next_unrepresentable = (v == std::numeric_limits<std::int64_t>::max());
        if (!next_unrepresentable) running = v + 1;
        if (!any || v < lo) lo = v;
        if (!any || v > hi) hi = v;
        any = true;
    }
    // An empty enumerator list: [dcl.enum]/8 — values as if a single
    // enumerator 0; `int` holds it.
    constexpr std::int64_t kI32Min = -2147483647LL - 1;
    constexpr std::int64_t kI32Max = 2147483647LL;
    constexpr std::int64_t kU32Max = 4294967295LL;
    if (lo >= kI32Min && hi <= kI32Max) return builtin(false, 0);
    if (lo >= 0 && hi <= kU32Max) return builtin(true, 0);
    // `long` is 64-bit here (sizeof_of_type): every int64 value fits.
    return builtin(false, kTypeModLong);
}

bool explicit_condition_is_false(const Node& arg) {
    // The parser parks the C++20 `explicit(cond)` condition right
    // after the keyword, either lifted to a ParenExpr or still raw as
    // a single-child ParenGroup (decl_modifier.cpp).
    const Node* inner = nullptr;
    if (arg.kind == NodeKind::ParenExpr && !arg.children.empty()) {
        inner = arg.children[0].get();
    } else if (arg.kind == NodeKind::ParenGroup && arg.children.size() == 1) {
        inner = arg.children[0].get();
    }
    if (!inner) return false;
    if (inner->kind == NodeKind::BoolLit) {
        return inner->keyword_id == KeywordId::False;
    }
    // Non-literal: try the AST folder (literal arithmetic /
    // comparisons). A condition that doesn't fold — e.g. one over a
    // template parameter that is still dependent, or a function call
    // needing the backend — stays conservatively explicit.
    if (auto folded = try_fold_constant(*inner)) {
        if (folded->kind == NodeKind::BoolLit) {
            return folded->keyword_id == KeywordId::False;
        }
        if (folded->kind == NodeKind::IntegerLit) {
            return folded->int_value == 0;
        }
    }
    return false;
}

namespace {

// --- noexcept(expr): the throw-freedom index -------------------------
//
// The fold runs before build_scopes, so there is no symbol table to
// ask "is this callee noexcept?". What we do have is the whole TU, so
// we index every function-ish declaration BY NAME and remember whether
// EVERY declaration spelled that way carries a non-throwing exception
// specification. A name whose declarations disagree — or that we never
// saw at all (builtins, `std::` entities behind stubs, callees through
// pointers) — stays "unknown", and unknown keeps the historical
// answer `true`. So the pass only ever moves an answer from `true` to
// `false` when it has a declaration in hand that says "this can throw".
class NoexceptIndex {
public:
    explicit NoexceptIndex(const Node& root) { scan(root); }

    // true  — every declaration of `name` is noexcept
    // false — at least one can throw
    // (absent) — name unknown; caller keeps the conservative `true`
    const bool* lookup(std::string_view name) const {
        auto it = by_name_.find(std::string(name));
        return it == by_name_.end() ? nullptr : &it->second;
    }

private:
    static bool is_function_decl(NodeKind k) {
        switch (k) {
            case NodeKind::FuncDecl:
            case NodeKind::FuncDef:
            case NodeKind::CtorDecl:
            case NodeKind::CtorDef:
                // Dtor nodes are deliberately NOT indexed: a dtor is
                // implicitly non-throwing ([except.spec]/8) but its
                // AST node carries `is_noexcept` only when spelled,
                // and it shares its NameRef with the class — indexing
                // it would poison the class-name key every ctor of
                // that class keys under.
                return true;
            default:
                return false;
        }
    }

    // The declared name of a function node: its first NameRef-shaped
    // child, or the trailing NameRef of a qualified out-of-line head.
    // For FuncDecl/FuncDef the FIRST child is the RETURN TYPE — for a
    // user type itself a NameRef — so the scan starts at the name
    // slot, or `S make();` would poison key "S" with make's
    // exception spec.
    static std::string_view declared_name(const Node& fn) {
        const std::size_t start =
            (fn.kind == NodeKind::FuncDecl || fn.kind == NodeKind::FuncDef)
                ? 1 : 0;
        for (std::size_t ci = start; ci < fn.children.size(); ++ci) {
            const auto& c = fn.children[ci];
            if (!c) continue;
            if (c->kind == NodeKind::NameRef) return c->text;
            if (c->kind == NodeKind::QualifiedName) {
                for (std::size_t i = c->children.size(); i-- > 0;) {
                    const Node* part = c->children[i].get();
                    if (part && part->kind == NodeKind::NameRef) {
                        return part->text;
                    }
                }
            }
            if (c->kind == NodeKind::TemplateId && !c->children.empty()
                && c->children[0] && c->children[0]->kind == NodeKind::NameRef) {
                return c->children[0]->text;
            }
        }
        return {};
    }

    void scan(const Node& n) {
        if (is_function_decl(n.kind)) {
            std::string_view name = declared_name(n);
            if (!name.empty()) {
                auto [it, fresh] =
                    by_name_.emplace(std::string(name), n.is_noexcept);
                if (!fresh) it->second = it->second && n.is_noexcept;
            }
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    }

    std::unordered_map<std::string, bool> by_name_;
};

// The callee name of a CallExpr, for the shapes we can name without a
// symbol table: `f(...)`, `N::f(...)`, `x.f(...)`, `f<T>(...)`.
std::string_view callee_name(const Node& callee) {
    switch (callee.kind) {
        case NodeKind::NameRef:
            return callee.text;
        case NodeKind::ParenExpr:
            return callee.children.empty() || !callee.children[0]
                       ? std::string_view{}
                       : callee_name(*callee.children[0]);
        case NodeKind::QualifiedName:
        case NodeKind::MemberAccess:
            for (std::size_t i = callee.children.size(); i-- > 0;) {
                const Node* part = callee.children[i].get();
                if (part && part->kind == NodeKind::NameRef) return part->text;
            }
            return {};
        case NodeKind::TemplateId:
            return callee.children.empty() || !callee.children[0]
                       ? std::string_view{}
                       : callee_name(*callee.children[0]);
        default:
            return {};
    }
}

// Does evaluating `n` have a potentially-throwing step we can prove?
// One-sided by construction: only evidence flips it to true.
bool operand_may_throw(const Node& n, const NoexceptIndex& index) {
    switch (n.kind) {
        case NodeKind::ThrowExpr:
            // `noexcept(throw 1)` is false even though the throw is
            // never evaluated — the operand is unevaluated, but the
            // exception specification still counts it.
            return true;
        case NodeKind::LambdaExpr:
            // Building a closure doesn't run its body.
        case NodeKind::NoexceptExpr:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
            // Unevaluated operands contribute nothing.
            return false;
        case NodeKind::CallExpr:
            if (!n.children.empty() && n.children[0]) {
                std::string_view name = callee_name(*n.children[0]);
                if (!name.empty()) {
                    if (const bool* all_noexcept = index.lookup(name)) {
                        if (!*all_noexcept) return true;
                    }
                }
            }
            break;
        default:
            break;
    }
    for (const auto& c : n.children) {
        if (c && operand_may_throw(*c, index)) return true;
    }
    return false;
}

void fold_noexcept_operator_rec(Node& n, const NoexceptIndex& index) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        auto& slot = n.children[i];
        if (!slot) continue;
        if (slot->kind == NodeKind::NoexceptExpr) {
            const bool value =
                slot->children.empty() || !slot->children[0]
                || !operand_may_throw(*slot->children[0], index);
            auto b = std::make_unique<Node>();
            b->kind = NodeKind::BoolLit;
            b->keyword_id = value ? KeywordId::True : KeywordId::False;
            b->int_value = value ? 1 : 0;
            b->start_loc = slot->start_loc;
            b->end_loc = slot->end_loc;
            slot = std::move(b);
        }
    }
    for (auto& c : n.children) {
        if (c) fold_noexcept_operator_rec(*c, index);
    }
}

}  // namespace

void fold_noexcept_operator(Node& n) {
    // Replace each NoexceptExpr child in place with a BoolLit. The
    // answer is `true` unless the operand demonstrably contains a
    // throwing step — a `throw`, or a call to a function this TU
    // declares WITHOUT a non-throwing exception specification.
    const NoexceptIndex index(n);
    fold_noexcept_operator_rec(n, index);
}

void fold_template_arg_constants(Node& n) {
    if (n.kind == NodeKind::TemplateArgList) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node& arg = *n.children[i];
            if (is_literal(arg)) continue;
            if (auto folded = try_fold_constant(arg)) {
                n.children[i] = std::move(folded);
            }
        }
    }
    for (auto& c : n.children) {
        if (c) fold_template_arg_constants(*c);
    }
}

namespace {

NodePtr make_empty_block(const Node& src) {
    auto b = std::make_unique<Node>();
    b->kind = NodeKind::Block;
    b->start_loc = src.start_loc;
    b->end_loc = src.end_loc;
    return b;
}

// #876 — `if constexpr (C<T>)`, where the condition is a CONCEPT-ID
// rather than an integral constant expression. `try_fold_constant`
// only knows literals and arithmetic, so such a condition never
// folded and BOTH arms survived into resolution and lowering; every
// name that only makes sense on the taken arm became a Placeholder
// in the discarded one (the two `allocator_traits` dispatch sites in
// `std/memory` alone accounted for 238 of the merged program's 1714).
//
// The verdict comes from `evaluate_concept_id_to_bool` — the same
// helper the IR lowerer's TemplateId case calls to turn a concept-id
// into a `BoolConst`. That is deliberate: folding DELETES a branch,
// so the only way to be sure we delete the one the program would not
// have run is to ask the exact evaluator that decides it today. A
// second satisfaction engine that disagreed would be a silent-
// miscompile generator.
//
// Returns false — leaving `taken` untouched — for every shape whose
// answer is not definitively computable here, which keeps the IfStmt
// intact (today's behaviour). In particular:
//   * a still-dependent concept-id (the uninstantiated pattern in the
//     root tree, `has_f<T>`) is refused by `tree_has_dependent_name_ref`
//     — folding a pattern would destroy the template for EVERY
//     instantiation;
//   * a TemplateId whose head names no reachable concept (a class or
//     variable template) is refused by `evaluate_concept_id_to_bool`;
//   * a bare `requires { … }` in condition position is deliberately
//     NOT handled: its dependent-ness is carried by the TYPES of the
//     names in its body, which `tree_has_dependent_name_ref` cannot
//     see, so a pattern could not be told from an instance.
bool constraint_condition_verdict(const Node& n, SymbolTable& st,
                                   const Scope* scope, bool& taken) {
    switch (n.kind) {
        case NodeKind::ParenExpr:
            if (n.children.size() != 1 || !n.children[0]) return false;
            return constraint_condition_verdict(*n.children[0], st, scope,
                                                 taken);
        case NodeKind::BoolLit:
            taken = (n.keyword_id == KeywordId::True);
            return true;
        case NodeKind::UnaryOp: {
            if (n.punct_id != PunctuatorId::LogicalNot) return false;
            if (n.children.size() != 1 || !n.children[0]) return false;
            bool inner = false;
            if (!constraint_condition_verdict(*n.children[0], st, scope,
                                               inner)) {
                return false;
            }
            taken = !inner;
            return true;
        }
        case NodeKind::BinaryOp: {
            const bool is_and = n.punct_id == PunctuatorId::LogicalAnd;
            const bool is_or  = n.punct_id == PunctuatorId::LogicalOr;
            if (!is_and && !is_or) return false;
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]) {
                return false;
            }
            // Short-circuit exactly like `evaluate_constraint` does, so
            // a decidable half can answer for an undecidable one.
            bool lhs = false;
            const bool lhs_ok = constraint_condition_verdict(
                *n.children[0], st, scope, lhs);
            if (lhs_ok && is_and && !lhs) { taken = false; return true; }
            if (lhs_ok && is_or && lhs)   { taken = true;  return true; }
            bool rhs = false;
            if (!constraint_condition_verdict(*n.children[1], st, scope,
                                               rhs)) {
                return false;
            }
            if (!lhs_ok) {
                // `X && false` is false and `X || true` is true even
                // when X is undecidable; anything else needs both.
                if (is_and && !rhs) { taken = false; return true; }
                if (is_or  &&  rhs) { taken = true;  return true; }
                return false;
            }
            taken = is_and ? (lhs && rhs) : (lhs || rhs);
            return true;
        }
        case NodeKind::TemplateId:
            if (tree_has_dependent_name_ref(n)) return false;
            return evaluate_concept_id_to_bool(n, st, scope, taken);
        default:
            return false;
    }
}

void unbind_scopes_rec(Node& n, SymbolTable& st) {
    st.unbind_node_scope(&n);
    for (auto& c : n.children) {
        if (c) unbind_scopes_rec(*c, st);
    }
}

// If `slot` is an `if constexpr` whose cond folds to a literal,
// replace it with the chosen branch (or an empty Block when the
// false branch has no `else`). Unfoldable conds leave the IfStmt
// intact for downstream runtime-if lowering.
//
// Returns true iff it replaced the slot, so the caller can re-test the
// replacement: `else if constexpr (…)` parses as an IfStmt directly in
// the else slot, so one fold can expose another at the SAME slot, and
// the walk below only ever descends into a replacement's children. One
// pass used to stop after a single level. That was harmless while every
// tree got several fold passes, but a CHAIN-materialised instance now
// gets exactly one (`evaluate_if_constexpr#final`) — and `std/numeric`
// dispatches through an `else if constexpr` chain.
bool rewrite_if_constexpr_child(NodePtr& slot, SymbolTable* st,
                                 const Scope* scope) {
    Node& c = *slot;
    if (c.kind != NodeKind::IfStmt
        || c.keyword_id != KeywordId::Constexpr) return false;
    if (c.children.size() < 2) return false;
    bool taken = false;
    if (NodePtr folded = try_fold_constant(*c.children[0])) {
        if (folded->kind == NodeKind::BoolLit) {
            taken = (folded->keyword_id == KeywordId::True);
        } else if (folded->kind == NodeKind::IntegerLit) {
            taken = (folded->int_value != 0);
        }
    } else if (!st) {
        return false;
    } else {
        // The condition scope is the IfStmt's own when it opened one
        // (`if constexpr (init; cond)` — scope_builder binds it).
        const Scope* cond_scope = scope;
        if (Scope* s = st->scope_for(&c)) cond_scope = s;
        if (!constraint_condition_verdict(*c.children[0], *st, cond_scope,
                                           taken)) {
            return false;
        }
    }
    NodePtr kept;
    if (taken) {
        kept = std::move(c.children[1]);
    } else if (c.children.size() >= 3) {
        kept = std::move(c.children[2]);
    } else {
        kept = make_empty_block(c);
    }
    // Everything still hanging off the IfStmt (the condition, the
    // discarded arm, and the IfStmt itself) dies with the assignment
    // below. Drop their `scope_for` bindings first — CB-215: a freed
    // Node's address gets recycled, and a stale binding would then
    // hand a later `scope_for` the wrong Scope. This pass reads
    // `scope_for` to place its own constraint evaluations, so a stale
    // entry could flip an `if constexpr` verdict.
    if (st) unbind_scopes_rec(c, *st);
    slot = std::move(kept);
    return true;
}

void evaluate_if_constexpr_rec(Node& n, SymbolTable* st,
                                const Scope* scope) {
    const Scope* here = scope;
    if (st) {
        if (Scope* s = st->scope_for(&n)) here = s;
    }
    // Rewrite this level's children first — the replacement may
    // itself contain nested constexpr-ifs to recurse into. Loop on the
    // same slot while it keeps folding: an `else if constexpr` chain
    // puts the next IfStmt directly in the slot the last fold filled.
    // Monotone — every fold replaces a node with one of its own
    // children — so the loop always terminates.
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        while (n.children[i]
               && rewrite_if_constexpr_child(n.children[i], st, here)) {
        }
    }
    for (auto& c : n.children) {
        if (c) evaluate_if_constexpr_rec(*c, st, here);
    }
}

}  // namespace

void evaluate_if_constexpr(Node& n, SymbolTable* st) {
    // Root tree: start at the global scope. This mirrors the lowerer,
    // which for a root-tree FuncDef gets a real `scope_for(&fn_ast)`
    // and refines from there; the walk below refines the same way at
    // every node that carries a binding.
    const Scope* start = nullptr;
    if (st) start = &st->root();
    evaluate_if_constexpr_rec(n, st, start);
}

void evaluate_if_constexpr_with_instances(Node& root,
                                          InstanceRegistry& registry,
                                          SymbolTable* st) {
    evaluate_if_constexpr(root, st);
    for (const auto& inst : registry.entries()) {
        // Pruned instances are ill-formed by construction and are kept
        // only so dumps can show their shape — leave them untouched.
        if (!inst || inst->pruned || !inst->tree) continue;
        // NULL start scope, deliberately, and NOT `&st->root()` like
        // the root tree above. An instance tree is a `substitute()`
        // deep copy with fresh Node addresses that nothing ever passes
        // to `bind_node_scope`, so `scope_for` never fires anywhere
        // inside it and the whole body is folded at whatever this
        // start scope is. The lowerer evaluates the very same
        // concept-ids at `st_.scope_for(&fn_ast)`, which for an
        // instance FuncDef is null (lower_bodies.cpp) — so null is
        // what makes the fold's verdict identical to the lowering's
        // BY CONSTRUCTION rather than by observation. Root scope was
        // also strictly worse in two ways: rung 4's parent walk could
        // reach a name the lowerer cannot see, and
        // `synthesise_req_param_scope` linked a fresh Scope under the
        // GLOBAL scope on every evaluation of a parameterised
        // `requires(...)` — unbounded growth on the hottest scope,
        // which `Scope::find_direct`'s inline-namespace fallback walks
        // on a miss. Nothing is lost: every concept-id that matters
        // here reaches its Declaration through the head pin or the
        // spelled-path `lookup()`, neither of which needs a scope.
        evaluate_if_constexpr_rec(*inst->tree, st, nullptr);
    }
}

// =============================================================================
// Phase N v2.5 — backend-aware NTTP folding.
//
// Lowers AST expressions to a small standalone ir::IrNode (no locals,
// no this-pointer) referencing functions already collected in the
// existing Module, then asks Backend.evaluate_expr for the value.
// Only handles the shapes that actually appear in NTTP cond context:
// literals, arithmetic, comparisons, logical, unary, and direct calls
// to free functions whose ir::Function is in `module`.
// =============================================================================

namespace {

// Guards the `constexpr` variable splice below against a resolution
// cycle (`resolved_decl` pointing back into the initializer we came
// from). Well-formed code never nests this deep.
constexpr int kMaxFoldDepth = 32;

ir::IrNodePtr lower_for_fold(const Node& expr, ir::Module& m, int depth = 0);

ir::Function* find_function_by_ast(ir::Module& m, const Node* fn_ast) {
    if (!fn_ast) return nullptr;
    for (const auto& f : m.functions) {
        if (f && f->ast_back == fn_ast) return f.get();
    }
    return nullptr;
}

bool map_bin_op(PunctuatorId p, ir::BinOp& out) {
    switch (p) {
        case PunctuatorId::Plus:          out = ir::BinOp::Add; return true;
        case PunctuatorId::Minus:         out = ir::BinOp::Sub; return true;
        case PunctuatorId::Star:          out = ir::BinOp::Mul; return true;
        case PunctuatorId::Slash:         out = ir::BinOp::Div; return true;
        case PunctuatorId::Percent:       out = ir::BinOp::Mod; return true;
        case PunctuatorId::Less:          out = ir::BinOp::Lt;  return true;
        case PunctuatorId::LessEqual:     out = ir::BinOp::Le;  return true;
        case PunctuatorId::Greater:       out = ir::BinOp::Gt;  return true;
        case PunctuatorId::GreaterEqual:  out = ir::BinOp::Ge;  return true;
        case PunctuatorId::Equal:         out = ir::BinOp::Eq;  return true;
        case PunctuatorId::NotEqual:      out = ir::BinOp::Ne;  return true;
        case PunctuatorId::LogicalAnd:    out = ir::BinOp::LogicalAnd; return true;
        case PunctuatorId::LogicalOr:     out = ir::BinOp::LogicalOr;  return true;
        case PunctuatorId::Amp:           out = ir::BinOp::BitAnd; return true;
        case PunctuatorId::Pipe:          out = ir::BinOp::BitOr;  return true;
        case PunctuatorId::Caret:         out = ir::BinOp::BitXor; return true;
        case PunctuatorId::LeftShift:     out = ir::BinOp::BitShl; return true;
        case PunctuatorId::RightShift:    out = ir::BinOp::BitShr; return true;
        default: return false;
    }
}

bool map_un_op(PunctuatorId p, bool postfix, ir::UnOp& out) {
    if (postfix) return false;       // Post-inc/dec not constexpr-foldable
    switch (p) {
        case PunctuatorId::Minus:      out = ir::UnOp::Neg;         return true;
        case PunctuatorId::Tilde:      out = ir::UnOp::BitNot;      return true;
        case PunctuatorId::LogicalNot: out = ir::UnOp::LogicalNot;  return true;
        default: return false;
    }
}

// The initializer of the constant variable a name refers to, or null
// when the name is anything else (a mutable variable, a parameter, a
// type, an unresolved name). Qualified spellings (`S::m`) may pin the
// declaration on the QualifiedName itself or on its trailing NameRef.
// Accepts both `constexpr` and a plain `const` OBJECT — [expr.const]
// makes `const int c = 10;` a usable constant expression too, and the
// top-level-QualifiedType test keeps pointers and references out.
const Node* constant_var_initializer(const Node& name) {
    const Declaration* d = name.resolved_decl;
    if (!d && !name.children.empty() && name.children.back()) {
        d = name.children.back()->resolved_decl;
    }
    if (!d || d->kind != DeclKind::Variable) return nullptr;
    const Node* var = d->ast_node;
    if (!var || var->kind != NodeKind::VarDecl || var->children.size() < 3) {
        return nullptr;
    }
    const Node* type = var->children[0].get();
    const bool const_object = type && type->kind == NodeKind::QualifiedType
                              && value_category::is_const_qualified_type(type);
    if (!d->is_constexpr && !const_object) return nullptr;
    return var->children[2].get();
}

ir::IrNodePtr lower_for_fold(const Node& expr, ir::Module& m, int depth) {
    switch (expr.kind) {
        case NodeKind::IntegerLit: {
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::IntConst;
            n->int_value = expr.int_value;
            n->type = m.types.int_t(32, true);
            n->start_loc = expr.start_loc;
            return n;
        }
        case NodeKind::BoolLit: {
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::BoolConst;
            n->bool_value = (expr.keyword_id == KeywordId::True);
            n->type = m.types.bool_t();
            n->start_loc = expr.start_loc;
            return n;
        }
        case NodeKind::ParenExpr:
            return expr.children.empty()
                       ? nullptr
                       : lower_for_fold(*expr.children[0], m, depth);
        case NodeKind::NameRef:
        case NodeKind::QualifiedName: {
            // A `constexpr` variable named *inside* a larger NTTP
            // expression (`Buf<twice(k)>`, `Buf<k * 2>`). The fold module
            // is evaluated with no frame and no globals, so there is
            // nothing to read the variable out of — splice in its
            // initializer, recursively folded, instead. Restricted to
            // constant objects: a mutable variable's initializer is not
            // its value at the point of use.
            if (depth >= kMaxFoldDepth) return nullptr;
            const Node* init = constant_var_initializer(expr);
            if (!init) return nullptr;
            return lower_for_fold(*init, m, depth + 1);
        }
        case NodeKind::BinaryOp: {
            if (expr.children.size() != 2) return nullptr;
            ir::BinOp op;
            if (!map_bin_op(expr.punct_id, op)) return nullptr;
            auto l = lower_for_fold(*expr.children[0], m, depth);
            auto r = lower_for_fold(*expr.children[1], m, depth);
            if (!l || !r) return nullptr;
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::BinaryOp;
            n->bin_op = op;
            n->start_loc = expr.start_loc;
            switch (op) {
                case ir::BinOp::Lt: case ir::BinOp::Le:
                case ir::BinOp::Gt: case ir::BinOp::Ge:
                case ir::BinOp::Eq: case ir::BinOp::Ne:
                case ir::BinOp::LogicalAnd: case ir::BinOp::LogicalOr:
                    n->type = m.types.bool_t(); break;
                default:
                    n->type = l->type; break;
            }
            n->children.push_back(std::move(l));
            n->children.push_back(std::move(r));
            return n;
        }
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp: {
            if (expr.children.empty()) return nullptr;
            ir::UnOp op;
            if (!map_un_op(expr.punct_id,
                            expr.kind == NodeKind::PostfixUnaryOp, op)) {
                return nullptr;
            }
            auto operand = lower_for_fold(*expr.children[0], m, depth);
            if (!operand) return nullptr;
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::UnaryOp;
            n->un_op = op;
            n->start_loc = expr.start_loc;
            n->type = (op == ir::UnOp::LogicalNot) ? m.types.bool_t()
                                                    : operand->type;
            n->children.push_back(std::move(operand));
            return n;
        }
        case NodeKind::CallExpr: {
            if (expr.children.size() < 2) return nullptr;
            const Node& callee = *expr.children[0];
            if (callee.kind != NodeKind::NameRef
                || !callee.resolved_decl
                || !callee.resolved_decl->ast_node) return nullptr;
            ir::Function* target =
                find_function_by_ast(m, callee.resolved_decl->ast_node);
            if (!target) return nullptr;
            // #708 — inside a SPLICED initializer (`depth > 0`, which the
            // NameRef case below is the only producer of) a call is only
            // a constant expression when the callee is constexpr/consteval.
            // Without this, `int f(); const int c = f(); Buf<c> b;` folds:
            // the fold interpreter re-runs an ordinary runtime function at
            // compile time and pretends its result is `c`'s value.
            // The `depth == 0` case — a call written directly as the
            // argument, `Buf<f()>` — is a separate accepts-invalid that
            // the nttp_function_call golden currently blesses on purpose;
            // tightening it is out of scope here.
            if (depth > 0 && !target->is_constexpr && !target->is_consteval) {
                return nullptr;
            }
            auto n = std::make_unique<ir::IrNode>();
            n->kind = ir::IrKind::Call;
            n->callee = target;
            n->type = target->return_type;
            n->start_loc = expr.start_loc;
            const Node& args = *expr.children[1];
            if (args.kind != NodeKind::ArgList) return nullptr;
            for (const auto& a : args.children) {
                if (!a) continue;
                auto arg_ir = lower_for_fold(*a, m, depth);
                if (!arg_ir) return nullptr;
                n->children.push_back(std::move(arg_ir));
            }
            return n;
        }
        default:
            return nullptr;
    }
}

NodePtr value_to_literal(const ir::Value& v, const Node& src) {
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) {
        return make_int_lit(*i, src);
    }
    if (auto* b = std::get_if<bool>(&v.payload)) {
        return make_bool_lit(*b, src);
    }
    return nullptr;
}

bool is_consteval_callee(const Node& call_expr, ir::Module& m) {
    if (call_expr.children.empty()) return false;
    const Node& callee = *call_expr.children[0];
    if (callee.kind != NodeKind::NameRef) return false;
    if (!callee.resolved_decl || !callee.resolved_decl->ast_node) return false;
    ir::Function* fn =
        find_function_by_ast(m, callee.resolved_decl->ast_node);
    return fn && fn->is_consteval;
}

DiagnosticLocation loc_of_node(const Node& n) {
    DiagnosticLocation loc;
    loc.line   = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// #708 — the one-sided half of the fold restriction above: when a value
// template argument failed to fold, say WHY if the reason is provable.
// The only shape claimed is a call, reached THROUGH the initializer of
// the constant object the argument names (`depth > 0`, matching the
// restriction in `lower_for_fold`), to a function that exists as a
// concrete `ir::Function` and is neither constexpr nor consteval.
// Everything else — dependent args, unresolved callees, function
// templates with no lowered instance, a call written directly as the
// argument — stays silent, per the house rule that a validator fires
// only on provably-pinned shapes.
const Node* non_constant_call_in(const Node& expr, ir::Module& m, int depth) {
    if (depth >= kMaxFoldDepth) return nullptr;
    if (depth > 0 && expr.kind == NodeKind::CallExpr && !expr.children.empty()) {
        const Node& callee = *expr.children[0];
        if ((callee.kind == NodeKind::NameRef
             || callee.kind == NodeKind::QualifiedName)
            && callee.resolved_decl && callee.resolved_decl->ast_node) {
            ir::Function* target =
                find_function_by_ast(m, callee.resolved_decl->ast_node);
            if (target && !target->is_constexpr && !target->is_consteval) {
                return &expr;
            }
        }
    }
    if (expr.kind == NodeKind::NameRef || expr.kind == NodeKind::QualifiedName) {
        const Node* init = constant_var_initializer(expr);
        return init ? non_constant_call_in(*init, m, depth + 1) : nullptr;
    }
    for (const auto& c : expr.children) {
        if (!c) continue;
        if (const Node* bad = non_constant_call_in(*c, m, depth)) return bad;
    }
    return nullptr;
}

NodePtr try_fold_via_backend(const Node& expr, ir::Module& m,
                               ir::Backend& backend, Diagnostics& /*diag*/) {
    auto ir_expr = lower_for_fold(expr, m);
    if (!ir_expr) return nullptr;
    try {
        ir::Value v = backend.evaluate_expr(*ir_expr);
        return value_to_literal(v, expr);
    } catch (const std::exception&) {
        // Evaluation hit a Placeholder, undefined function, etc.
        // Leave the arg unfolded — caller falls back to the original
        // (broken) instance path which surfaces the eventual error.
        return nullptr;
    }
}

}  // namespace

bool fold_template_arg_constants_with_backend(Node& n,
                                                ir::Module& module,
                                                ir::Backend& backend,
                                                Diagnostics& diag) {
    bool changed = false;
    if (n.kind == NodeKind::TemplateArgList) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node& arg = *n.children[i];
            if (is_literal(arg)) continue;
            // Cheap path first — pure-literal arithmetic.
            if (auto folded = try_fold_constant(arg)) {
                n.children[i] = std::move(folded);
                changed = true;
                continue;
            }
            // Backend path — lower the expression and execute.
            if (auto folded = try_fold_via_backend(arg, module, backend, diag)) {
                n.children[i] = std::move(folded);
                changed = true;
                continue;
            }
            // #708 — the fold failed; report it when the reason is a
            // manifestly non-constant call in a spliced initializer.
            if (non_constant_call_in(arg, module, 0)) {
                diag.error(loc_of_node(arg),
                    "template argument is not a constant expression: it names"
                    " a constant object initialized by a call to a function"
                    " that is not 'constexpr'");
            }
        }
    }
    for (auto& c : n.children) {
        if (c) {
            if (fold_template_arg_constants_with_backend(
                    *c, module, backend, diag)) {
                changed = true;
            }
        }
    }
    return changed;
}

namespace {

bool fold_instance_args_rec(Node& n, ir::Module& module,
                                 ir::Backend& backend,
                                 InstanceRegistry& registry) {
    bool changed = false;
    if (n.kind == NodeKind::TemplateArgList) {
        for (auto& slot : n.children) {
            if (!slot || is_literal(*slot)) {
                continue;
            }
            Diagnostics unused;
            if (NodePtr folded =
                    try_fold_via_backend(*slot, module, backend, unused)) {
                registry.retire(std::move(slot));
                slot = std::move(folded);
                changed = true;
            }
        }
    }
    for (auto& c : n.children) {
        if (c && fold_instance_args_rec(*c, module, backend, registry)) {
            changed = true;
        }
    }
    return changed;
}

}  // namespace

bool fold_instance_template_args_with_backend(InstanceRegistry& registry,
                                                   ir::Module& module,
                                                   ir::Backend& backend) {
    bool any = false;
    for (const auto& inst : registry.entries()) {
        if (!inst || inst->pruned || !inst->tree) continue;
        if (fold_instance_args_rec(*inst->tree, module, backend,
                                        registry)) {
            inst->scan_done = false;
            any = true;
        }
    }
    return any;
}

namespace {

// Recursive consteval calls inside a consteval function's body are
// legitimate — the recursion bottoms out when the outer call gets
// folded with a concrete argument. Skip walking into the bodies of
// `consteval`-modified functions so we don't flag those inner calls
// as "couldn't be evaluated".
bool is_consteval_wrapper(const Node& n) {
    if (n.kind != NodeKind::DeclModifierList) return false;
    for (const auto& c : n.children) {
        if (c && c->kind == NodeKind::TokenKw
            && c->keyword_id == KeywordId::Consteval) return true;
    }
    return false;
}

}  // namespace

bool enforce_consteval_calls(Node& n,
                              ir::Module& module,
                              ir::Backend& backend,
                              Diagnostics& diag) {
    if (is_consteval_wrapper(n)) return false;
    bool changed = false;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        auto& slot = n.children[i];
        if (!slot) continue;
        // Try the consteval rewrite at this slot first. A successful
        // fold replaces the CallExpr with a literal — recursion below
        // then walks the literal harmlessly. Failed fold emits a
        // diagnostic and leaves the call so downstream surfaces
        // whatever it can.
        if (slot->kind == NodeKind::CallExpr
            && is_consteval_callee(*slot, module)) {
            if (auto folded =
                    try_fold_via_backend(*slot, module, backend, diag)) {
                slot = std::move(folded);
                changed = true;
                continue;
            }
            diag.error(loc_of_node(*slot),
                "consteval function call could not be evaluated at"
                " compile time");
        }
        if (enforce_consteval_calls(*slot, module, backend, diag)) {
            changed = true;
        }
    }
    return changed;
}

}  // namespace semantics
